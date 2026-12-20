"""Check segmented, position-independent facts and reverse dependency filtering."""
from pathlib import Path
import sys
import tempfile
import unittest

from cache_check import rows
from stream import frames, invoke


class Relative(unittest.TestCase):
    def setUp(self):
        """Use enough declarations to span multiple pages and trigger name indirection."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.files = {f'M{i:04}.cs':f'class M{i} {{ public int N{i}() {{ return {i}; }} }}'
                      for i in range(300)}
        self.files['one.cs'] = 'partial class A { public static int Get() { return 0; } }'
        self.files['two.cs'] = 'partial class A { public static int Use() { return Get(); } }'
        self.files['three.cs'] = 'partial class A { int F() { return Use(); } }'
        self.current = self.root/'base'
        self.serial = 0
        self.build(self.current)

    def build(self, folder):
        """Generate a reference without an earlier graph."""
        invoke(CLI, 'stream', folder, '--semantic', '--incremental', '--segmented',
               data=b''.join(frames(self.files)))

    def edit(self, batch):
        """Check the graph and canonical cache against the independent oracle after every delta."""
        self.serial += 1
        dest = self.root/f'next{self.serial}'
        cold = self.root/f'cold{self.serial}'
        result = invoke(CLI,'update',self.current,dest,data=b''.join(frames(batch)))
        for path, body in batch.items():
            if body is None:
                del self.files[path]
            else:
                self.files[path] = body
        self.build(cold)
        for name in ('graph.ctg','facts.cti','bindings.ctb'):
            self.assertEqual((cold/name).read_bytes(),(dest/name).read_bytes(),name)
        self.current = dest
        return result

    def test_shift(self):
        """An unrelated insertion preserves all records despite a changed base."""
        original = list(rows(self.current))
        result = self.edit({'000.cs':'class NewType { int Fresh() { return 42; } }'})
        self.assertEqual(result['reusedRecords'],len(original))
        self.assertLess(result['decodedFiles'],10)
        self.assertEqual(list(rows(self.current))[1:],original)
        self.edit({'M0299.cs':self.files['M0299.cs'].replace('299;', '72;')})
        self.edit({'000.cs':None})

    def test_direct(self):
        """Deleting and restoring the callee affects direct consumers, not their callers."""
        name = 'one.cs'
        body = self.files[name]
        for value in (None,body):
            result = self.edit({name:value})
            self.assertLess(result['decodedFiles'],10)
            self.assertEqual(result['rebound'],1 if value is None else 2)

    def test_variadic(self):
        """A new type can change the weak conversion of params elements across two files."""
        self.edit({'two.cs': 'class B { public static void N(params External[] x) { A.Get(); } }',
                   'three.cs':'class C { void F(Other o) { B.N(o); } }'})
        self.edit({'one.cs': 'class External {} class A { public static void Get() {} }'})
        self.edit({'one.cs':None})

    def test_project(self):
        """A missing Compile target can appear or disappear, unlike unrelated project files."""
        self.edit({'P.csproj':'<Project><ItemGroup><Compile Include="Added.cs" /></ItemGroup></Project>'})
        self.edit({'Added.cs':'class Added {}'})
        self.edit({'Added.cs':None})
        self.edit({'Unrelated.cs':'class Unrelated {}'})

    def test_wide(self):
        """A broad change must fall back to complete key traversal."""
        methods = ''.join(f'int New{i}(){{return 1;}}' for i in range(275))
        self.edit({'one.cs':'class A {'+methods+'}'})


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
