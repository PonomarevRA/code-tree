"""Black-box regressions for the native CLI. No compiler SDK or third-party packages."""
from pathlib import Path
import json
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(sys.argv.pop(1)).resolve()


def cli(*args, fails=False):
    """Require explicit success with JSON, or an ordinary error exit (never a crash)."""
    result = subprocess.run([BINARY, *args], capture_output=True, timeout=15)
    if result.returncode != int(fails):
        raise AssertionError((args, result.returncode, result.stderr[:500]))
    if not fails:
        return json.loads(result.stdout)


class Native(unittest.TestCase):
    """Use a fresh input tree and a snapshot outside it for each assertion group."""

    def setUp(self):
        """Use a path with spaces and special characters for every snapshot."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name) / 'input'
        self.root.mkdir()
        self.folder = self.root.parent / 'проект #1?'

    def build(self, files, *options):
        """Capture exactly these sources and exercise full validation before export."""
        for name, text in files.items():
            file = self.root / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(text.encode())
        cli('build', self.root, self.folder, *options)
        self.assertEqual(cli('verify', self.folder), {'verified': True})
        return cli('export', self.folder)

    def test_labels(self):
        """Run all three committed datasets without invoking any reference implementation."""
        for name in ('bench/dev.json', 'bench/holdout.json', 'qa/blind.json'):
            for case in json.loads((ROOT / name).read_bytes()):
                with self.subTest(case=case['id']), tempfile.TemporaryDirectory() as tmp:
                    self.root = Path(tmp) / 'input'
                    self.folder = Path(tmp) / 'snapshot'
                    data = self.build(case['files'])
                    loc = {n['id']: (n['file'], n['line']) for n in data['nodes']}
                    # Legacy C# labels record static calls. Slot and type
                    # relationships have independent assertions in csharp_dispatch.py.
                    actual = {loc[e['source']] + loc[e['target']] for e in data['links']
                              if not loc[e['source']][0].endswith('.cs') or e['relation']=='calls'}
                    self.assertEqual(actual, set(map(tuple, case['expected'])))

    def test_mixed(self):
        """Check the original CLI workflow, including paths and repeated aliases."""
        folder = self.folder
        meta = cli('build', ROOT / 'examples', folder)
        self.assertEqual(meta, cli('stats', folder))
        self.assertEqual((meta['nodes'], meta['edges'], meta['unresolved']), (7, 4, 1))
        start, end = 'Calls.cs:7:23', 'Calls.cs:5:23'
        for term, expected in [('Calls.Run', start), ('put(STRING)', end)]:
            self.assertEqual(cli('search', folder, term)['rows'], [cli('node', folder, expected)])
        self.assertEqual(len(cli('path', folder, start, end)['path']), 2)
        limited = cli('path', folder, start, end, '--budget', '1')
        self.assertEqual(limited['status'], 'budget-exhausted')
        self.assertEqual(cli('path', folder, end, start)['status'], 'no-path')
        self.assertEqual(cli('path', folder, end, end)['path'], [])
        incoming = cli('callers', folder, 'service.py:1:5')['rows']
        self.assertEqual(incoming, cli('callees', folder, 'entry.py:4:5')['rows'])
        self.assertEqual([e['column'] for e in incoming], [12, 29])
        self.assertTrue(cli('callers', folder, 'service.py:1:5', '--limit', '1')['truncated'])
        cli('search', folder, 'Put', '--limit', '0', fails=True)
        cli('node', folder, 'missing:1:1', fails=True)
        cli('build', ROOT / 'examples', folder, fails=True)
        self.assertEqual(meta, cli('stats', folder))

    def test_shortest_path(self):
        """
        Check stable ties, original call sites and mixed traversal on a diamond.
        """
        graph = self.build({'route.py': (
            'def start(): external(); left(); left(); right()\n'
            'def left(): goal()\n'
            'def right(): goal()\n'
            'def goal(): pass\n'
            'def side(): goal()\n'
        )}, '--incremental', '--segmented')
        ids = {node['name']: node['id'] for node in graph['nodes']}
        start, left, goal, side = (ids[name] for name in ('start', 'left', 'goal', 'side'))
        path = ('path', self.folder)
        first, parallel, _, finish, _, last = graph['links']
        self.assertLess(first['column'], parallel['column'])
        hit = cli(*path, start, goal, '--depth', '2', '--budget', '4')
        self.assertEqual(hit, {'status': 'found', 'examined': 4, 'path': [first, finish]})
        self.assertEqual(cli(*path, start, goal, '--direction', 'forward'), hit)
        self.assertEqual(cli(*path, start, left, '--budget', '1')['path'], [first])
        self.assertEqual(cli(*path, start, goal, '--budget', '3'),
                         {'status': 'budget-exhausted', 'examined': 3, 'path': None})
        self.assertEqual(cli(*path, start, goal, '--depth', '1')['status'], 'depth-exhausted')
        self.assertEqual(cli(*path, goal, start, '--direction', 'reverse', '--depth', '2')['path'],
                         [finish, first])
        self.assertEqual(cli(*path, start, side)['status'], 'no-path')
        self.assertEqual(cli(*path, start, side, '--direction', 'reverse')['status'], 'no-path')
        self.assertEqual(cli(*path, start, side, '--direction', 'both', '--depth', '3')['path'],
                         [first, finish, last])

    def test_path_limits(self):
        """
        Distinguish cutoffs from exhausting a component at exactly the limit.
        """
        self.build({'cycle.py': 'def a(): b()\ndef b(): a()\ndef leaf(): missing()\n'})
        first, second, leaf = ('cycle.py:1:5', 'cycle.py:2:5', 'cycle.py:3:5')
        path = ('path', self.folder)
        self.assertEqual(cli(*path, first, first, '--depth', '0'),
                         {'status': 'found', 'examined': 0, 'path': []})
        self.assertEqual(cli(*path, first, second, '--depth', '0')['status'], 'depth-exhausted')
        self.assertEqual(cli(*path, first, leaf, '--depth', '1', '--budget', '2'),
                         {'status': 'no-path', 'examined': 2, 'path': None})
        self.assertEqual(cli(*path, leaf, first, '--depth', '0')['status'], 'no-path')
        self.assertEqual(cli(*path, first, second, '--direction', 'both')['path'][0]['source'], first)
        for options in [('--depth', '-1'), ('--depth', '2x'), ('--depth', '10001'),
                        ('--depth', '0', '--depth', '1'), ('--direction', 'backward'),
                        ('--direction', 'both', '--direction', 'both'), ('--depth',),
                        ('--budget', '0'), ('--budget', '1', '--budget', '2'), ('--limit', '1')]:
            with self.subTest(options=options):
                cli(*path, first, second, *options, fails=True)
        cli(*path, first, 'absent:1:1', '--depth', '0', fails=True)

    def test_old_snapshot(self):
        """Reject a valid pre-release flat graph and never publish a conversion."""
        def checksum(data):
            """Use the CTG revision 2 FNV-1a checksum over original bytes."""
            value = 2166136261
            for b in data:
                value = ((value ^ b)*16777619) & 0xffffffff
            return value

        meta = b'{"nodes":1,"edges":1}'
        pool = bytearray()

        def field(value):
            """Return an offset into the raw, length-prefixed string table."""
            index = len(pool)
            pool.extend(struct.pack('<I', len(value)) + value)
            return index

        name = field(b'selfcall')
        vertex = struct.pack('<11I', field(b'a.py'), 1, 5, name, field(b'function'),
                             field(b'selfcall()'), field(b'native-python'), 0, 1, 0, 1)
        call = struct.pack('<6I', 0, 0, 1, 17, name, field(b'bound'))
        offset = field(meta)
        body = vertex + call + struct.pack('<2I', 0, 0) + pool
        raw = struct.pack('<9I', 0x31475443, 2, offset, 1, 1, 1, len(pool),
                          checksum(meta), checksum(body)) + body
        source = self.root / 'graph.ctg'
        source.write_bytes(raw)
        for cmd in ('stats', 'verify', 'export'):
            cli(cmd, self.root, fails=True)
        cli('compress', self.root, self.folder, fails=True)
        self.assertFalse(self.folder.exists())
        self.assertEqual(source.read_bytes(), raw)

    def test_compressed_boundaries(self):
        """Exercise page directories, multibyte names, random lookups and invalid offsets."""
        source = ''.join(f'def имя{i}(): имя{(i+1)%901}()\n' for i in range(901))
        graph = self.build({'x.py': source})
        self.assertEqual(len(graph['links']), 901)
        for i in (1, 2, 256, 257, 512, 513, 901):
            key = f'x.py:{i}:5'
            self.assertEqual(cli('node', self.folder, key)['name'], f'имя{i-1}')
            self.assertEqual(cli('callees', self.folder, key)['rows'][0]['target'], f'x.py:{i%901+1}:5')
        file = self.folder/'graph.ctg'
        data = bytearray(file.read_bytes())
        self.assertEqual(struct.unpack_from('<I', data, 4)[0], 7)
        struct.pack_into('<Q', data, 36+8, 2**64-1)
        file.write_bytes(data)
        cli('node', self.folder, 'x.py:1:5', fails=True)
        cli('verify', self.folder, fails=True)

    def test_integrity(self):
        """Reject metadata corruption on open and payload corruption during full verification."""
        self.build({'a.py': 'def f(): f()'})
        file = self.folder / 'graph.ctg'
        data = file.read_bytes()
        file.write_bytes(data.replace(b'{"format"', b'!"format"', 1))
        for cmd in ('stats', 'verify', 'export'):
            cli(cmd, self.folder, fails=True)
        altered = bytearray(data)
        altered[altered.index(b'a.py')] = ord('z')
        file.write_bytes(altered)
        cli('verify', self.folder, fails=True)
        for size in (0, 8, 35, len(data)-1):
            file.write_bytes(data[:size])
            cli('verify', self.folder, fails=True)

    def test_defines(self):
        """Honor C# conditionals and refuse unsupported flags without output."""
        source = 'class A { void X(){} void Y(){} void R(){\n#if V\nX();\n#else\nY();\n#endif\n}}'
        data = self.build({'a.cs': source}, '--define', 'V')
        self.assertEqual([e['name'] for e in data['links']], ['X'])
        self.assertEqual(data['metadata']['defines'], ['V'])
        for opt in [('--define', 'A B'), ('--define', '1A'), ('--mode', 'roslyn'),
                    ('--sdk-roslyn-references',)]:
            dest = self.root.parent / 'invalid'
            cli('build', self.root, dest, *opt, fails=True)
            self.assertFalse(dest.exists())

    def test_capture(self):
        """Exclude linked/generated files, preserve BOM and count UTF-16 columns."""
        (self.root / 'alias.py').symlink_to(self.root / 'α.py')
        data = self.build({'α.py': '\ufeffraise Exception()\r\ndef  α(): pass\r\nasync def go(): "😀"; α()',
                           'obj/c.cs': 'class A {}', '.cache/b.py': 'def skip(): pass'})
        self.assertEqual(len(data['nodes']), 2)
        self.assertEqual(data['links'][0]['column'], 23)
        self.assertEqual(data['links'][0]['target'], 'α.py:2:6')
        self.assertEqual(len(cli('search', self.folder, 'Α')['rows']), 1)

    def test_bad_sources(self):
        """Do not silently drop undecodable, binary or oversized inputs."""
        cli('build', self.root, self.folder, fails=True)
        for raw in (b'\xc0\x80', b'\xed\xa0\x80', b'\x00', b'a'*(2**24+1)):
            (self.root / 'x.py').write_bytes(raw)
            cli('build', self.root, self.folder, fails=True)
            self.assertFalse(self.folder.exists())

    def test_self_loop(self):
        """Return the original self-edge from both indexes and keep BFS bounded."""
        data = self.build({'a:b.py': 'def f(): f()\ndef g(): pass'})
        key = 'a:b.py:1:5'
        self.assertEqual(len(data['links']), 1)
        for cmd in ('callers', 'callees'):
            self.assertEqual(cli(cmd, self.folder, key)['rows'], data['links'])
        self.assertEqual(cli('path', self.folder, key, 'a:b.py:2:5')['status'], 'no-path')

    def test_lexical_gaps(self):
        """Keep switch arms, object initializers and f-string calls, filtering patterns."""
        source = """
class C {
  int Leaf() => 1;
  int Go(int x) => x switch { 1 => Leaf(), _ => Leaf() };
  bool Accept(string s) => s is not ("a" or "b");
  object Build() => new Package { X = 1 };
}
"""
        py = 'def leaf(): pass\ndef go(): return f"{leaf()}"'
        data = self.build({'a.cs': source, 'b.py': py})
        self.assertEqual(sorted(e['name'] for e in data['links']), ['Leaf', 'Leaf', 'leaf'])
        self.assertEqual([s['name'] for n in data['nodes'] for s in n.get('unresolved', [])],
                         ['Package'])

    def test_invalid_receivers(self):
        """A matching method name must not override accessibility or receiver kind."""
        source = """
class A {
  public void F() {}
  public static void G() {}
  private void H() {}
}
class B {
  void Run(A obj) { A.F(); obj.G(); obj.H(); }
}
"""
        data = self.build({'a.cs': source})
        self.assertEqual(data['links'], [])
        self.assertEqual(data['metadata']['unresolved'], 3)

    def test_reproducible(self):
        """File traversal and transient string hashing must not affect on-disk bytes."""
        self.build({'b.py': 'from a import x\ndef go(): x()', 'a.py': 'def x(): pass'})
        dest = self.root.parent / 'again'
        cli('build', self.root, dest)
        self.assertEqual((self.folder/'graph.ctg').read_bytes(), (dest/'graph.ctg').read_bytes())

    def test_abstain(self):
        """Require one unresolved site, rather than dropping the call or guessing a target."""
        cases = [
            {'a.cs': 'using System; class A { void Run(){} void Test(){Action Run=()=>{}; Run();}}'},
            {'a.py': 'def run():\n local()\n def local(): pass'},
            {'a.py': 'class C:\n def save(self): pass\n def go(self): self = other; self.save()'},
            {'a.py': 'from pkg.sub import run\ndef f(): run()', 'pkg.sub.py': 'def run(): pass'},
            {'a.py': 'def slow(): pass\ndef fast(): pass\ndef invoke():\n def h(x=(slow := fast)): pass\n slow()'},
        ]
        for files in cases:
            with self.subTest(files=files), tempfile.TemporaryDirectory() as tmp:
                self.root = Path(tmp) / 'source'
                self.folder = Path(tmp) / 'snapshot'
                meta = self.build(files)['metadata']
                self.assertEqual((meta['edges'], meta['unresolved']), (0, 1))


if __name__ == '__main__':
    unittest.main()
