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

    def test_method_shift(self):
        """Rebase untouched pages, then seek into them and replace one path at equal file count."""
        first, last = 'M0000.cs', 'M0299.cs'
        original = self.files[first]
        added = original[:-1] + 'public int Fresh(M299 a) => a.N299(); }'
        stats = self.edit({first:added})
        self.assertEqual(stats['rebound'], 1)
        self.assertGreater(stats['bindingLookups'], 0)
        self.edit({last:self.files[last].replace('299;', '27;')})
        self.edit({first:original})
        self.edit({'M0063.cs':None, 'M0063a.cs':self.files['M0063.cs']})
        self.edit({first:added})

    def test_consumer_pages(self):
        """Find unresolved callers across old page boundaries after paths and bodies move."""
        api = 'class Api { public static int Old() => 41; }'
        paths = ['M0063.cs', 'M0064.cs', 'M0299.cs']
        bodies = {path: f'class C{i} {{ int Use() => Api.Old(); }}'
                  for i, path in enumerate(paths)}
        self.edit({'Api.cs': api, **bodies})
        self.edit({path: body.replace('Old', 'Pending') for path, body in bodies.items()})
        before = self.edit({'000.cs': 'class Extra {}', 'M0120.cs': None})
        result = self.edit({'Api.cs': api.replace('Old', 'Pending')})
        self.assertGreaterEqual(result['consumerLookups'], 2)
        self.assertEqual(result['consumerCandidates'], len(paths))
        self.assertEqual(result['rebound'], len(paths) + 1)
        self.assertEqual(result['snapshot']['edges'], before['snapshot']['edges'] + len(paths))
        # Drop one old consumer and replace another in the same transaction.
        self.edit({paths[0]: None, paths[1]: bodies[paths[1]], 'Api.cs': api})
        updated = self.edit({'Api.cs': api.replace('Old', 'Pending')})
        self.assertEqual(updated['consumerCandidates'], 2)
        self.assertEqual(updated['rebound'], 3)

    def test_empty_consumer_range(self):
        """A method with no callers needs only the edited file, even on undo."""
        old = self.files['M0000.cs']
        new = old[:-1] + ' public int NoCaller() => 0; }'
        for body in (new, old):
            result = self.edit({'M0000.cs': body})
            self.assertGreater(result['consumerLookups'], 0)
            self.assertEqual(result['consumerCandidates'], 0)
            self.assertEqual(result['decodedFiles'], 1)

    def test_mapped_dispatch(self):
        """The concrete provider of an inherited override has no method of its own."""
        for base in ('M', 'global::M'):
            with self.subTest(base=base):
                self.check_mapped_dispatch(base)

    def check_mapped_dispatch(self, base):
        """Resolve the field and the dispatch chain through the existing on-disk hierarchy keys."""
        self.edit({
            'Base.cs': 'public abstract class B { public virtual int Read() => 0; }',
            'Middle.cs': 'public abstract class M : B { public override int Read() => 1; }',
            'Leaf.cs': f'public class Leaf : {base} {{}}',
            'Box.cs': 'public class Box { public B Value; }',
        })
        caller = 'M0000.cs'
        initial = self.files[caller]
        result = self.edit({caller: initial[:-1] + 'public int Fresh(Box box)=>box.Value.Read(); }'})
        self.assertLess(result['summaryFiles'], 24)
        self.assertEqual(result['rebound'], 1)
        graph = invoke(CLI, 'export', self.current)
        names = {node['id']: node['signature'] for node in graph['nodes']}
        edges = [(edge['relation'], names[edge['target']]) for edge in graph['links']
                 if names[edge['source']] == 'M0.Fresh(Box)']
        self.assertEqual(edges, [('calls', 'B.Read()'), ('dispatches_to', 'M.Read()')])
        self.edit({caller: initial})

    def test_mapped_body(self):
        """A field receiver can acquire a virtual call without changing declarations."""
        self.edit({
            'Base.cs': 'public abstract class B { public virtual int Read()=>0; }',
            'Middle.cs': 'public abstract class M : B { public override int Read()=>1; }',
            'Leaf.cs': 'public class Leaf : M {}',
            'Box.cs': 'public class Box { public B Value; }',
            'Caller.cs': 'class Caller { int Fresh(Box box)=>1; }',
        })
        result = self.edit({'Caller.cs': self.files['Caller.cs'].replace('=>1', '=>box.Value.Read()')})
        self.assertLess(result['summaryFiles'], 24)
        self.assertEqual(result['snapshot']['edges'], 6)

    def test_mapped_leaf(self):
        """Invalidate a caller when a qualified leaf loses its concrete receiver."""
        self.edit({
            'Base.cs': 'public abstract class B { public virtual int Read()=>0; }',
            'Middle.cs': 'public abstract class M : B { public override int Read()=>1; }',
            'Leaf.cs': 'public class Leaf : global::M {}',
            'Box.cs': 'public class Box { public B Value; }',
            'Caller.cs': 'class Caller { int Fresh(Box box)=>box.Value.Read(); }',
        })
        leaf = self.files['Leaf.cs']
        changed = self.edit({'Leaf.cs': leaf.replace('class Leaf', 'abstract class Leaf')})
        restored = self.edit({'Leaf.cs': leaf})
        self.assertEqual(changed['snapshot']['edges'] + 1, restored['snapshot']['edges'])

    def test_mapped_closed_interface(self):
        """A qualified constructed interface can be implemented by an inherited method."""
        self.edit({
            'Api.cs': 'public interface I<T> { int Read(); }',
            'Middle.cs': 'public class M { public int Read() => 1; }',
            'Leaf.cs': 'public class Leaf : M, global::I<int> {}',
            'Caller.cs': 'class Caller { void Initial(){} }',
        })
        initial = self.files['Caller.cs']
        result = self.edit({'Caller.cs': initial[:-1] + 'int Fresh(global::I<int> x)=>x.Read(); }'})
        self.assertLess(result['summaryFiles'], 24)
        graph = invoke(CLI, 'export', self.current)
        names = {node['id']: node['signature'] for node in graph['nodes']}
        self.assertEqual([names[edge['target']] for edge in graph['links']
                          if edge['relation'] == 'dispatches_to'], ['M.Read()'])
        self.edit({'Caller.cs': initial})

    def test_mapped_overload(self):
        """A clean type with no matching member can change overload conversion quality."""
        self.edit({
            'api.cs': 'class Api { public int Take(Dog d)=>1; public int Take(Cat c)=>2; }',
            'cat.cs': 'class Cat {}',
            'dog.cs': 'class Dog {}',
            'field.cs': 'class Holder { public Dog Pet; }',
        })
        original = self.files['M0299.cs']
        call = 'int Fresh(Api a, Holder h)=>a.Take(h.Pet); }'
        result = self.edit({'M0299.cs': original[:-1] + call})
        self.assertLess(result['summaryFiles'], 24)
        graph = invoke(CLI, 'export', self.current)
        names = {node['id']: node['signature'] for node in graph['nodes']}
        self.assertEqual([names[edge['target']] for edge in graph['links']
                          if edge['name'] == 'Take'], ['Api.Take(Dog)'])
        self.edit({'M0299.cs': original})

    def test_mapped_budget(self):
        """A long hierarchy must leave the bounded discovery pass without partial output."""
        chain = {'Base.cs': 'class T0 { public virtual int Read()=>0; }'}
        chain.update({f'L{i}.cs': f'class T{i} : T{i-1} {{}}' for i in range(1, 20)})
        self.edit(chain)
        original = self.files['M0000.cs']
        result = self.edit({'M0000.cs': original[:-1] + 'int Fresh(T0 x)=>x.Read(); }'})
        self.assertGreaterEqual(result['summaryFiles'], 300)
        self.edit({'M0000.cs': original})

    def test_local_member_collision(self):
        """A local and a callable member can have identical graph signatures."""
        ordinary = 'public int Helper() { return 0; }'
        nested = 'public int Helper() { int Pick()=>2; return Pick(); }'
        member = 'public int Pick()=>1;'
        plain = 'class Api { ' + ordinary + '\n' + member + ' }'
        before = 'class Api { ' + nested + '\n' + member + ' }'
        after = 'class Api { ' + member + '\n' + nested + ' }'
        self.edit({'api.cs':plain, 'user.cs':'class User { int Run(Api a)=>a.Pick(); }'})
        for source, line in [(before, 2), (after, 1), (before, 2), (plain, 2)]:
            with self.subTest(source=source):
                self.edit({'api.cs':source})
                graph = invoke(CLI, 'export', self.current)
                calls = [edge for edge in graph['links'] if edge['source'].startswith('user.cs:')]
                self.assertEqual(len(calls), 1)
                self.assertTrue(calls[0]['target'].startswith(f'api.cs:{line}:'), calls)

    def test_local_signature_collision(self):
        """A local can acquire the signature of a public or explicit method in place."""
        helper = 'public int Helper() { int Pick(int n)=>2; return Pick(1); }'
        changed = 'public int Helper() { int Pick()=>2; return Pick(); }'
        for owner, receiver, member in [('Api', 'Api', 'public int Pick()=>1;'),
                                        ('Api : IApi', 'IApi', 'int IApi.Pick()=>1;')]:
            with self.subTest(receiver=receiver):
                source = 'class ' + owner + ' { ' + helper + '\n' + member + ' }'
                self.edit({'api.cs':source, 'interface.cs':'interface IApi { int Pick(); }',
                           'user.cs':'class User { int Run(' + receiver + ' a)=>a.Pick(); }'})
                for body in (source.replace(helper, changed), source):
                    self.edit({'api.cs':body})
                    graph = invoke(CLI, 'export', self.current)
                    calls = [edge for edge in graph['links'] if edge['source'].startswith('user.cs:')
                             and edge['target'].startswith('api.cs:')]
                    self.assertEqual(len(calls), 1)
                    self.assertTrue(calls[0]['target'].startswith('api.cs:2:'), calls)
                    relation = 'calls' if receiver == 'Api' else 'dispatches_to'
                    self.assertEqual(calls[0]['relation'], relation)

    def test_foreign_grammar(self):
        """Only callers with generator provenance need the cross-language module table."""
        self.edit({'Calc.g4':'grammar Calc; item: ID; ID: [a-z]+;'})
        source = 'class CalcParser { public int item() => 1; }'
        self.edit({'Parser.cs':source})
        body = source[:-1] + ' public int Read() => item(); }'
        stats = self.edit({'Parser.cs':body})
        self.assertGreater(stats['bindingLookups'], 0)
        banner = '// Generated from Calc.g4 by ANTLR 4.13.2\n'
        self.edit({'Parser.cs':banner + body})
        generated = self.edit({'Parser.cs':banner + source})
        self.assertEqual(generated['bindingLookups'], 0)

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
