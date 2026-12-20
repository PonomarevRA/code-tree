"""Compare serial native update streams in one process, with and without cached spans."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from edit_bench import cases, wait
from stream import frames


def run(binary, folder, mode, sources, base=None):
    """Record process RSS separately from the native per-update wall times."""
    with tempfile.TemporaryFile() as out:
        initial = [] if base is None else ["--base", base]
        with subprocess.Popen([binary, folder, mode, *initial, *sources], stdout=out) as proc:
            peak = wait(proc)
        out.seek(0)
        results = [json.loads(line) for line in out]
    if len(results) != len(sources):
        raise AssertionError((mode, len(results)))
    return {'peakBytes': peak, 'samples': results}


def snapshots(binary, path, versions, reverse=False):
    """Require identical graph bytes to a rebuild and identical snapshots to normal updates."""
    with tempfile.TemporaryDirectory() as base:
        root = Path(base)
        sources = []
        for i, text in enumerate(versions):
            source = root / f'{i}.frames'
            source.write_bytes(b''.join(frames({path: text})))
            sources.append(source)
        modes = ['plain', 'cache']
        if reverse:
            modes.reverse()
        data = {mode: run(binary, root/mode, mode, sources) for mode in modes}
        run(binary, root/'cold', 'cold', sources)
        for i, sample in enumerate(data['cache']['samples']):
            row = str(i)
            regular = root/'plain'/row
            cached = root/'cache'/row
            reference = root/'cold'/row/'graph.ctg'
            if (cached/'graph.ctg').read_bytes() != reference.read_bytes():
                raise AssertionError((path, i, 'cold graph mismatch'))
            if sorted(p.name for p in regular.iterdir()) != sorted(p.name for p in cached.iterdir()):
                raise AssertionError((path, i, 'file list mismatch'))
            for target in cached.iterdir():
                if target.read_bytes() != (regular/target.name).read_bytes():
                    raise AssertionError((path, i, target.name))
            sample['graphBytes'] = reference.stat().st_size
        return data


class TokenRanges(unittest.TestCase):
    def test_braces_and_comments(self):
        """Cover nested delimiters, UTF-16, line shifts, shrinking and an invalid suffix."""
        for path in ('M.java', 'M.cs', 'm.ts', 'm.js', 'm.cpp', 'm.c'):
            with self.subTest(path=path):
                first = 'int left(){return 1;} int test(){'
                last = '} int after(){return test();}'
                if path.endswith(('.java', '.cs')):
                    first = 'class M {' + first
                    last += '}'
                if path.endswith(('.ts', '.js')):
                    first = first.replace('int ', 'function ')
                    last = last.replace('int ', 'function ')
                bodies = ['return 1;', '/* } 😀 */\r\n return left();', 'return 2;',
                          'return 2;} // ', 'return 3;', 'return 4;']
                versions = [first + body + last for body in bodies]
                rows = snapshots(BINARY, path, versions)['cache']['samples']
                for i in (1, 2, 5):
                    self.assertGreater(rows[i]['tokensReused'], 0)
                self.assertEqual(rows[3]['tokensReused'], 0)

    def test_literals(self):
        """Do not swallow later declarations when a template, regex or quote changes."""
        bodies = ['return 0;', 'return "}";', 'return /[}]/.test("}");',
                  'return `a ${other()}`;', 'return "unfinished;', 'return 2;', 'return 3;']
        versions = ['function f(){' + body + '} function other(){return 1;}' for body in bodies]
        rows = snapshots(BINARY, 'm.ts', versions)['cache']['samples']
        self.assertEqual(rows[4]['tokensReused'], 0)
        self.assertEqual(rows[5]['tokensReused'], 0)
        self.assertGreater(rows[6]['tokensReused'], 0)

    def test_incomplete_prefix(self):
        """An unfinished C# prefix must not move the following declaration to the wrong column."""
        versions = ['class M { int F(){return ' + part + '} int G(){return 2;} }'
                    for part in ('1;', '1;@', '1;$', '2;', '3;')]
        samples = snapshots(BINARY, 'M.cs', versions)['cache']['samples']
        self.assertFalse(any(s['tokensReused'] for s in samples[1:4]))
        self.assertGreater(samples[4]['tokensReused'], 0)

    def test_directives(self):
        """Changing or removing a directive can activate declarations beyond the edit."""
        versions = ['class A { int f(){\n' + directive + '\nreturn 1;}\n#if F\nint g(){}\n#endif\n}'
                    for directive in ('', '#define F', '')]
        samples = snapshots(BINARY, 'A.cs', versions)['cache']['samples']
        self.assertFalse(any(s['tokensReused'] for s in samples))


def exercise(binary, root):
    """Replay the four pinned method edits plus a line shift and restoration."""
    data = {}
    for key, (path, before, after) in cases.items():
        name = 'dotnet-runtime' if key == 'runtime' else key
        raw = (root/name/path).read_bytes()
        original = raw.decode()
        if original.count(before) != 1:
            raise AssertionError((name, path))
        versions = [original, original.replace(before, after),
                    original.replace(before, '\n' + after), original]
        pairs = []
        for i in range(5):
            pair = snapshots(binary, path, versions, bool(i%2))
            if not all(s['tokensReused'] for s in pair['cache']['samples'][1:]):
                raise AssertionError((name, pair['cache']))
            pairs.append(pair)
        data[name] = dict(path=path, sha256=hashlib.sha256(raw).hexdigest(),
                          cases=['initial', 'body', 'shift', 'restore'], pairs=pairs)
    return data


if __name__ == '__main__':
    BINARY = Path(sys.argv[1])
    if len(sys.argv) == 3:
        print(json.dumps(exercise(BINARY, Path(sys.argv[2])), indent=2))
    else:
        unittest.main(argv=sys.argv[:1])
