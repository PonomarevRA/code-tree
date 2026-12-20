"""Contract tests for CTSTREAM1, source-free indexing and immutable deltas."""
import itertools
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from cache_check import rows

MAGIC = b'CTSTREAM1\n'


def frames(files):
    """Encode path/body byte lengths. None denotes removal and an empty body is a file."""
    yield MAGIC
    for path, text in files.items():
        name = path.encode()
        data = b'' if text is None else text.encode()
        op = 'DEL' if text is None else 'PUT'
        yield f'{op} {len(name)} {len(data)}\n'.encode()
        yield name
        yield data
    yield b'END\n'


def invoke(binary, *args, data=b'', fail=False):
    """Require ordinary nonzero exits on negative cases, never signals or partial JSON."""
    child = subprocess.run([binary,*args], input=data, capture_output=True, timeout=40)
    if child.returncode != int(fail):
        raise AssertionError((args, child.returncode, child.stderr[:500]))
    if not fail:
        return json.loads(child.stdout)


class Streaming(unittest.TestCase):
    """Reconstruct a complete independent build after every successful delta."""

    def setUp(self):
        """Start with no active base or retained sources."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.serial = itertools.count()
        self.files = {}
        self.snapshot = None
        self.flags = []

    def step(self, changes):
        """Check both graph bytes and the entire dependency cache, including ordinal remapping."""
        folder = self.root/str(next(self.serial))
        if self.snapshot is None:
            args = ['stream', folder, '--index', *self.flags]
        else:
            args = ['update', self.snapshot, folder]
        result = invoke(BINARY, *args, data=b''.join(frames(changes)))
        self.snapshot = folder
        for path, text in changes.items():
            if text is None:
                del self.files[path]
            else:
                self.files[path] = text
        self.assertTrue(invoke(BINARY, 'verify', folder)['verified'])
        if self.files:
            fresh = self.root/str(next(self.serial))
            other = dict(reversed(list(self.files.items())))
            invoke(BINARY, 'stream', fresh, '--index', *self.flags, data=b''.join(frames(other)))
            for name in ('graph.ctg', 'facts.cti'):
                self.assertEqual((folder/name).read_bytes(), (fresh/name).read_bytes(), name)
        return result

    def test_add_delete_reorder(self):
        """Later imports, deletion, renamed targets and insertions before old IDs."""
        self.step({'main.py': 'from lib import f\ndef go(): f(); f()', 'z.py': 'def z(): z()'})
        delta = self.step({'lib.py': 'def f(): pass'})
        self.assertEqual((delta['parsed'],delta['rebound'],delta['reused']), (1,2,1))
        self.assertEqual(delta['snapshot']['edges'],3)
        delta = self.step({'a.py': 'def a(): a()'})
        self.assertEqual(delta['reused'],3)
        self.step({'lib.py': 'def g(): pass'})
        self.step({'lib.py': None})
        self.step({'z.py': None, 'a.py': None, 'main.py': None})
        self.assertEqual(invoke(BINARY, 'stats',self.snapshot)['nodes'],0)
        self.step({'b.py': 'def f(): f()'})

    def test_body_only(self):
        """An unchanged export surface permits reusing bindings in importing files."""
        self.step({'lib.py':'def f(): pass', 'm.py':'from lib import f\ndef run(): f()'})
        stats = self.step({'lib.py':'\ndef f(): return f()'})
        self.assertEqual((stats['parsed'],stats['rebound'],stats['reused']), (1,1,1))
        stats = self.step({'lib.py':'\ndef f(): return f()'})
        self.assertEqual((stats['parsed'],stats['rebound'],stats['reused']), (0,0,2))

    def test_conditional_overload(self):
        """Cross-file C# targets appear and disappear, preserving inherited defines."""
        self.flags = ['--define','FAST']
        self.step({'x.cs':'class X { int Go(){\n#if FAST\nreturn L.Run(1);\n#else\nreturn 0;\n#endif\n} }'})
        delta = self.step({'l.cs':'static class L { public static int Run(int n)=>n; }'})
        self.assertEqual(delta['snapshot']['edges'],1)
        self.step({'l.cs':'static class L { public static int Run(string n)=>0; }'})
        self.step({'l.cs':None})

    def test_modules(self):
        """Carry unresolved ES imports and Go same-package lookups across revisions."""
        self.step({'z/app.js':"import { x } from './lib.js'; function a(){x();}",
                   'app.go':'package p\nfunc A(){B()}'})
        delta = self.step({'z/lib.js':'export function x(){}', 'b.go':'package p\nfunc B(){}'})
        self.assertEqual(delta['snapshot']['edges'],2)
        self.step({'z/lib.js':None, 'b.go':None})

    def test_no_sources(self):
        """Keep the marker in comments/literals only. Resolve a caller before its callee."""
        marker = 'SENSITIVE_MARKER_43136'
        self.step({'путь с пробелом.py':f'\ufeffdef a(): return "{marker}"\n# END\n',
                   's.cs':f'class A {{ string S(string x="{marker}")=>x; }}',
                   'z.go':f'package z\n// {marker}\nfunc A(){{}}',
                   'a.js':f'function main(){{return "{marker}"}}'})
        for row in rows(self.snapshot):
            self.assertNotIn(marker.encode(), row)
        for file in self.snapshot.iterdir():
            self.assertNotIn(marker.encode(),file.read_bytes())
        self.assertNotIn(marker,json.dumps(invoke(BINARY,'export',self.snapshot)))
        dest = self.root/'no-cache'
        invoke(BINARY,'stream',dest,data=b''.join(frames(self.files)))
        self.assertEqual([p.name for p in dest.iterdir()], ['graph.ctg'])
        self.assertEqual((dest/'graph.ctg').read_bytes(),(self.snapshot/'graph.ctg').read_bytes())

    def test_broken(self):
        """A missing terminator, duplicated path or malformed record publishes nothing."""
        good = b''.join(frames({'a.py':'def a(): pass'}))
        for bad in [b'',good[:-1],good+b'X',good[:-4]+good[len(MAGIC):],MAGIC+b'PUT 4 10\na.pyshort',
                    MAGIC+b'PUT 4 16777217\na.py',MAGIC+b'DEL 4 0\na.pyEND\n',
                    b''.join(frames({'../x.py':''})),b''.join(frames({'x.py':'\0'}))]:
            dest = self.root/'bad'
            invoke(BINARY,'stream',dest,data=bad,fail=True)
            self.assertFalse(dest.exists())

    def test_paths(self):
        """Require a real update base and handle new output directories ending in slash."""
        dest = self.root/'snapshot'
        data = b''.join(frames({'a.py':'def f(): f()'}))
        invoke(BINARY,'update','',dest,data=data,fail=True)
        self.assertFalse(dest.exists())
        invoke(BINARY,'stream',str(dest)+'/',data=data)
        invoke(BINARY,'update',dest,self.root/'next',data=data,fail=True)
        self.assertFalse((self.root/'next').exists())
        self.assertTrue(invoke(BINARY,'verify',dest)['verified'])

    def test_cache_mismatch(self):
        """Neither corruption nor pairing an unrelated snapshot can be silently accepted."""
        self.step({'a.py':'def a(): a()'})
        old = self.snapshot
        self.step({'b.py':'def b(): pass'})
        cache = old/'facts.cti'
        source = cache.read_bytes()
        for payload in [source[:-2], source[:-1]+bytes([source[-1]^1]), (self.snapshot/'facts.cti').read_bytes()]:
            cache.write_bytes(payload)
            dest = self.root/'bad'
            invoke(BINARY,'update',old,dest,data=b''.join(frames({})),fail=True)
            self.assertFalse(dest.exists())


if __name__ == '__main__':
    BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
