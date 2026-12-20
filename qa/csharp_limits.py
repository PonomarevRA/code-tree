"""Check that repeated C# type names cannot retain arbitrarily many copies."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from cache_check import rows

BINARY = Path(sys.argv.pop(1)).resolve()
LONG = 'T' * 3072


class CSharpLimits(unittest.TestCase):
    """Each overflow discards exactly one file, leaving other stream records intact."""

    def check(self, body):
        """Reject over-budget facts before publication and preserve an unrelated self-call."""
        frames = [b'CTSTREAM1\n']
        for path, text in [('a.cs', body), ('b.cs', 'class B { void F(){ F(); } }')]:
            frames.append(f'PUT {len(path)} {len(text)}\n{path}{text}'.encode('ascii'))
        frames.append(b'END\n')
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)/'snapshot'
            output = subprocess.check_output([BINARY, 'stream', folder, '--index'],
                                             input=b''.join(frames), timeout=20)
            stats = json.loads(output)
            self.assertEqual(stats['providers']['native-csharp'], {'files': 2, 'errors': 1})
            self.assertEqual((stats['nodes'], stats['edges']), (2, 1))
            for row in rows(folder):
                self.assertNotIn(LONG.encode(), row)
            subprocess.check_call([BINARY, 'verify', folder], stdout=subprocess.DEVNULL, timeout=15)

    def test_declarations(self):
        """Many short method names share one long owner."""
        methods = ''.join(f'void M{i}(){{}}' for i in range(12000))
        self.check(f'class {LONG} {{ {methods} }}')

    def test_local_types(self):
        """Short var aliases inherit one long formal type."""
        aliases = ''.join(f'var a{i}=v;' for i in range(12000))
        self.check(f'class A {{ void M({LONG} v) {{ {aliases} }} }}')

    def test_call_arguments(self):
        """One call would materialize over 700 MiB of duplicated type names."""
        args = ','.join(['v']*250000)
        self.check(f'class A {{ void M({LONG} v) {{ F({args}); }} }}')


if __name__ == '__main__':
    unittest.main()
