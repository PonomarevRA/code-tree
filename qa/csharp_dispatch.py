"""Qualify cross-file C# relationships and incremental virtual candidate binding."""

from collections import Counter
import sys
import unittest

import kernel
from stream import invoke


class CSharpDispatch(unittest.TestCase):
    """Compare all snapshot artifacts with a cold rebuild after every source edit."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def relationships(self, relation):
        """Keep signatures and occurrence counts for both endpoints."""
        graph = invoke(kernel.CLI, 'export', self.current)
        nodes = {node['id']: node['signature'] for node in graph['nodes']}
        return Counter((nodes[edge['source']], nodes[edge['target']]) for edge in graph['links']
                       if edge['relation'] == relation)

    def test_cross_file_updates(self):
        """Adding or removing an override must rebind otherwise unchanged callers."""
        self.start({
            'Base.cs': 'namespace N; public class B { protected virtual int F(int x) => x; }',
            'Middle.cs': 'namespace N; public class M : B { public int Call(int x) => F(x); }',
        }, '--semantic', '--segmented')
        self.assertEqual(self.relationships('inherits'), {('N.M', 'N.B'): 1})
        self.assertEqual(self.relationships('calls'), {('N.M.Call(int)', 'N.B.F(int)'): 1})
        self.assertFalse(self.relationships('dispatches_to'))
        child = 'namespace N; public class C : M { protected override int F(int x) => base.F(x); }'
        self.edit({'Child.cs': child})
        self.assertEqual(self.relationships('dispatches_to'), {('N.M.Call(int)', 'N.C.F(int)'): 1})
        self.assertEqual(self.relationships('calls'),
                         {('N.M.Call(int)', 'N.B.F(int)'): 1, ('N.C.F(int)', 'N.B.F(int)'): 1})
        self.edit({'Middle.cs': self.files['Middle.cs'].replace('F(x)', 'F(x + 1)')})
        self.assertEqual(self.relationships('dispatches_to'), {('N.M.Call(int)', 'N.C.F(int)'): 1})
        self.edit({'Child.cs': None})
        self.assertFalse(self.relationships('dispatches_to'))

    def test_hidden_virtual_introduces_a_different_slot(self):
        """A new virtual declaration and its override do not implement the older slot."""
        self.start({
            'Base.cs': 'public class B { public virtual int F(int x) => x; }',
            'Middle.cs': 'public class M : B { public new virtual int F(int x) => x + 1; }',
            'Child.cs': 'public class C : M { public override int F(int x) => x + 2; }',
            'Caller.cs': 'class Caller { int One(B x) => x.F(1); int Two(M x) => x.F(2); }',
        }, '--semantic', '--segmented')
        self.assertEqual(self.relationships('calls'),
                         {('Caller.One(B)', 'B.F(int)'): 1, ('Caller.Two(M)', 'M.F(int)'): 1})
        self.assertEqual(self.relationships('dispatches_to'), {('Caller.Two(M)', 'C.F(int)'): 1})
        self.edit({'Middle.cs': self.files['Middle.cs'].replace('new virtual', 'override')})
        self.assertEqual(self.relationships('dispatches_to'),
                         {('Caller.One(B)', 'M.F(int)'): 1, ('Caller.One(B)', 'C.F(int)'): 1,
                          ('Caller.Two(M)', 'C.F(int)'): 1})

    def test_interface_mapping_and_constructed_base(self):
        """Match explicit interface bodies and exclude incompatible generic instantiations."""
        self.start({
            'Contract.cs': 'public interface I { int F(int x); } '
                           'public abstract class Base<T> { public abstract T F(T x); }',
            'Implementations.cs': 'public class Explicit : I { int I.F(int x) => x; } '
                                  'public class Number : Base<int> { public override int F(int x) => x; } '
                                  'public class Text : Base<string> { public override string F(string x) => x; }',
            'Caller.cs': 'class Caller { int Run(I owner) => owner.F(1); '
                         'int Generic(Base<int> owner) => owner.F(2); }',
        }, '--semantic', '--segmented')
        self.assertEqual(self.relationships('implements'), {('Explicit', 'I'): 1})
        self.assertEqual(self.relationships('dispatches_to'),
                         {('Caller.Run(I)', 'Explicit.F(int)'): 1, ('Caller.Generic(Base<int>)', 'Number.F(int)'): 1})

    def test_concrete_descendant_exposes_its_inherited_override(self):
        """A nonabstract method in an abstract leaf has no proven runtime receiver."""
        self.start({
            'Base.cs': 'public abstract class B { public virtual int F() => 0; }',
            'Middle.cs': 'public abstract class M : B { public override int F() => 1; } '
                         'public abstract class Unused : B { public override int F() => 2; }',
            'Child.cs': 'public class C : M {}',
            'Caller.cs': 'class Caller { int Invoke(B receiver) => receiver.F(); }',
        }, '--semantic', '--segmented')
        self.assertEqual(self.relationships('dispatches_to'), {('Caller.Invoke(B)', 'M.F()'): 1})
        self.edit({'Child.cs': None})
        self.assertFalse(self.relationships('dispatches_to'))
        self.edit({'Alternative.cs': 'public sealed class Other : Unused {}'})
        self.assertEqual(self.relationships('dispatches_to'), {('Caller.Invoke(B)', 'Unused.F()'): 1})

    def test_inherited_interface_calls(self):
        """A receiver may inherit a contract without redeclaring its method."""
        self.start({
            'Contract.cs': 'public interface Parent { int Step(); }',
            'Child.cs': 'public interface Child : Parent {}',
            'Implementation.cs': 'public class Impl : Child { public int Step() => 1; }',
            'Caller.cs': 'class Callers { int A(Parent x) => x.Step(); int B(Child x) => x.Step(); }',
        }, '--semantic', '--segmented')
        self.assertEqual(self.relationships('calls'),
                         {('Callers.A(Parent)', 'Parent.Step()'): 1, ('Callers.B(Child)', 'Parent.Step()'): 1})
        self.assertEqual(self.relationships('dispatches_to'),
                         {('Callers.A(Parent)', 'Impl.Step()'): 1, ('Callers.B(Child)', 'Impl.Step()'): 1})
        self.edit({'Child.cs': 'public interface Child {}',
                   'Caller.cs': 'class Callers { int A(Parent x) => x.Step(); }'})
        self.assertFalse(self.relationships('dispatches_to'))


    def file_relationships(self, relation):
        """Distinguish paired declarations with identical qualified names."""
        graph = invoke(kernel.CLI, 'export', self.current)
        nodes = {node['id']: (node['file'], node['signature']) for node in graph['nodes']}
        return {(nodes[edge['source']], nodes[edge['target']]) for edge in graph['links']
                if edge['relation'] == relation}

    def test_reference_and_implementation_have_separate_targets(self):
        """Direct and incremental lookups retain each side of a paired component."""
        reference = 'lib/Component/ref/Component.cs'
        interface = 'lib/Component/src/Contract.cs'
        implementation = 'lib/Component/src/Implementation.cs'
        usage = 'app/Usage.cs'
        test = 'lib/Component/tests/Acceptance.cs'
        self.start({
            reference: 'namespace Contract; public interface IRun { int Run(); } '
                       'public class Runner : IRun { public static IRun Current; public int Run() => throw null; } '
                       'public class RefUse { int Call(IRun runner) => runner.Run(); }',
            interface: 'namespace Contract; public interface IRun { int Run(); }',
            implementation: 'namespace Contract; public class Runner : IRun { public static IRun Current; public int Run() => 1; }',
            usage: 'using Contract; public class Use { int Call(IRun runner) => runner.Run(); int Field() => Runner.Current.Run(); }',
            test: 'using Contract; class Acceptance { int Call(IRun runner) => runner.Run(); }',
        }, '--semantic', '--segmented')
        self.assertEqual(self.file_relationships('implements'), {
            ((reference, 'Contract.Runner'), (reference, 'Contract.IRun')),
            ((implementation, 'Contract.Runner'), (interface, 'Contract.IRun')),
        })
        self.assertEqual(self.file_relationships('calls'), {
            ((reference, 'Contract.RefUse.Call(IRun)'), (reference, 'Contract.IRun.Run()')),
            ((usage, 'Use.Call(IRun)'), (interface, 'Contract.IRun.Run()')),
            ((usage, 'Use.Field()'), (interface, 'Contract.IRun.Run()')),
            ((test, 'Acceptance.Call(IRun)'), (interface, 'Contract.IRun.Run()')),
        })
        self.assertEqual(self.file_relationships('dispatches_to'), {
            ((reference, 'Contract.RefUse.Call(IRun)'), (reference, 'Contract.Runner.Run()')),
            ((usage, 'Use.Call(IRun)'), (implementation, 'Contract.Runner.Run()')),
            ((usage, 'Use.Field()'), (implementation, 'Contract.Runner.Run()')),
            ((test, 'Acceptance.Call(IRun)'), (implementation, 'Contract.Runner.Run()')),
        })
        self.edit({usage: self.files[usage].replace('=> runner.Run();', '=> runner.Run() + 1;')})
        self.edit({reference: None})
        self.assertEqual(self.file_relationships('implements'),
                         {((implementation, 'Contract.Runner'), (interface, 'Contract.IRun'))})

    def test_unrelated_reference_path_does_not_hide_collision(self):
        """Component directory identity, declaration kind and unique definitions are required."""
        reference = 'first/Component/ref/Component.cs'
        source = 'second/Component/src/Contract.cs'
        runner = 'second/Component/src/Runner.cs'
        self.start({
            reference: 'namespace Contract; public interface IRun { int Run(); }',
            source: 'namespace Contract; public interface IRun { int Run(); }',
            runner: 'namespace Contract; public class Runner : IRun { public int Run() => 1; }',
        }, '--semantic', '--segmented')
        self.assertFalse(self.file_relationships('implements'))
        self.edit({reference: None, 'second/Component/ref/Other.cs':
                   'namespace Contract; public interface IRun { int Run(); }'})
        self.assertFalse(self.file_relationships('implements'))
        self.edit({'second/Component/ref/Other.cs': None, 'second/Component/ref/Component.cs':
                   'namespace Contract; public abstract class IRun { public abstract int Run(); }'})
        self.assertFalse(self.file_relationships('implements'))
        self.edit({'second/Component/ref/Component.cs':
                   'namespace Contract; public interface IRun { int Run(); }'})
        self.assertEqual(self.file_relationships('implements'),
                         {((runner, 'Contract.Runner'), (source, 'Contract.IRun'))})
        self.edit({'second/Component/tests/Duplicate.cs':
                   'namespace Contract; public interface IRun { int Run(); }'})
        self.assertFalse(self.file_relationships('implements'))


    def test_selected_projects_can_veto_a_reference_pair(self):
        """Literal assembly changes rebind cached C# and ambiguous project owners defer."""
        ref = 'Shared/Feature/ref/Feature.cs'
        ref_project = 'Shared/Feature/ref/Feature.csproj'
        impl = 'Shared/Feature/src/Runner.cs'
        impl_project = 'Shared/Feature/src/Other.csproj'
        source = 'Use.cs'
        incompatible = '<Project><PropertyGroup><AssemblyName>Other</AssemblyName></PropertyGroup></Project>'
        compatible = incompatible.replace('Other','fEATURE')
        conditional = compatible.replace(
            '<PropertyGroup>', """<PropertyGroup Condition="'$(TargetFramework)'!=''">""",
        )
        self.start({
            ref: 'namespace Package; public interface IRun { int Run(); }',
            ref_project: '<Project/>',
            impl: 'namespace Package; public interface IRun { int Run(); } '
                  'public class Runner : IRun { public int Run() => 1; }',
            impl_project: incompatible,
            source: 'class Use { int Run(Package.IRun item) => item.Run(); }',
        }, '--semantic', '--segmented')
        self.assertFalse(self.file_relationships('implements'))
        self.assertFalse(self.file_relationships('dispatches_to'))
        self.edit({impl_project: compatible})
        expected = {((impl, 'Package.Runner'), (impl, 'Package.IRun'))}
        self.assertEqual(self.file_relationships('implements'), expected)
        self.assertEqual(self.file_relationships('dispatches_to'),
                         {((source, 'Use.Run(Package.IRun)'), (impl, 'Package.Runner.Run()'))})
        self.edit({impl_project: '<Project/>'})
        self.assertFalse(self.file_relationships('implements'))
        self.edit({impl_project: conditional})
        self.assertFalse(self.file_relationships('implements'))
        dynamic = compatible.replace('fEATURE','$(BaseAssembly)')
        self.edit({impl_project: dynamic})
        self.assertFalse(self.file_relationships('implements'))
        same_stem_project = 'Shared/Feature/src/Feature.csproj'
        self.edit({impl_project: None, same_stem_project: '<Project/>'})
        self.assertEqual(self.file_relationships('implements'), expected)
        for empty_name in ('<AssemblyName/>', '<AssemblyName Condition="false"/>'):
            self.edit({same_stem_project: compatible.replace('<AssemblyName>fEATURE</AssemblyName>',empty_name)})
            self.assertFalse(self.file_relationships('implements'))
            self.assertFalse(self.file_relationships('dispatches_to'))
        conflicting = compatible.replace(
            '</PropertyGroup>', '<AssemblyName>Other</AssemblyName></PropertyGroup>',
        )
        self.edit({impl_project: conflicting, same_stem_project: None})
        self.assertFalse(self.file_relationships('implements'))
        self.edit({impl_project: compatible, 'Shared/Feature/src/Second.csproj': incompatible})
        self.assertFalse(self.file_relationships('implements'))
        self.assertFalse(self.file_relationships('dispatches_to'))


if __name__ == '__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
