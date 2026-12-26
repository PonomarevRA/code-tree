"""C# source shapes found in Runtime and the boundaries that still reject invalid input."""
import sys
import unittest

import kernel
from stream import invoke


class RuntimeIndex(unittest.TestCase):
    """Compare native snapshots across directory builds, streams and updates."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def test_nested_generics(self):
        """Preserve the entire owner, resume sibling declarations and rebind after renaming a type."""
        names = [f'MyStruct{i}' for i in range(500)]
        body = 'namespace Example {\n'
        for index, name in enumerate(names):
            body += f'public struct {name}<T{index}> {{\n'
        body += 'void Inside(){ Inside(); }\n' + '}\n' * len(names)
        body += 'class Sibling { void Outside() {} } }'
        self.start({'Deep.cs': body}, '--semantic', '--segmented')
        graph = invoke(kernel.CLI, 'export', self.current)
        self.assertEqual(graph['metadata']['providers']['native-csharp']['errors'], 0)
        self.assertEqual(sum(n['kind'] == 'struct' for n in graph['nodes']), 500)
        signature = 'Example.' + '.'.join(names) + '.Inside()'
        methods = [n['signature'] for n in graph['nodes'] if n['kind'] == 'method']
        self.assertEqual(methods, [signature, 'Example.Sibling.Outside()'])
        self.assertEqual([e['name'] for e in graph['links'] if e['relation'] == 'calls'], ['Inside'])

        source = self.root/'source'
        source.mkdir()
        (source/'Deep.cs').write_text(body)
        directory = self.root/'directory'
        invoke(kernel.CLI, 'build', source, directory, *self.options)
        self.assertTrue(invoke(kernel.CLI, 'verify', directory)['verified'])
        for item in self.current.iterdir():
            self.assertEqual(item.read_bytes(), (directory/item.name).read_bytes(), item.name)
        self.edit({'Deep.cs': body.replace('MyStruct499', 'Last')})
        updated = invoke(kernel.CLI, 'symbol', self.current, 'Inside')
        self.assertEqual([r['signature'] for r in updated['rows']], [signature.replace('MyStruct499', 'Last')])

    def test_template(self):
        """Ignore the unexpanded type name and keep the same-line call at its physical column."""
        body = 'class A { void F(){} void Run(){ var t = typeof(##TYPE_NAME##); F(); } }'
        self.start({'Template.cs': body}, '--semantic', '--segmented')
        graph = invoke(kernel.CLI, 'export', self.current)
        self.assertEqual(graph['metadata']['providers']['native-csharp']['errors'], 0)
        self.assertNotIn('TYPE_NAME', str(graph))
        self.assertEqual([(e['name'], e['column']) for e in graph['links']], [('F', body.index('F();')+1)])
        self.edit({'Template.cs': body.replace('##TYPE_NAME##', 'A')})

    def test_rejections(self):
        """Discard invalid scopes, broken directives and excessively deep declarations without partial facts."""
        bad = {
            'Missing.cs': 'namespace N { class A { void F(){} }',
            'Fragment.cs': 'void F(){} }',
            'Branch.cs': '#if !NET\nclass A { void F(){ X()); } }\n#endif',
            'Condition.cs': '#if A &&\nclass A {}\n#endif',
            'Marker.cs': 'class A { void F(){ var t = typeof(##BAD#); } }',
            'Trailing.cs': 'class A { void F(){ var t = typeof(##BAD##()); } }',
            'Depth.cs': 'class A {' * 513 + '}' * 513,
            'Owner.cs': ('class ' + 'A' * 2048 + ' {') * 4 + '}' * 4,
            'Name.cs': 'class ' + 'A' * 4097 + ' {}',
            'Local.cs': 'class A {' + 'void F(){' * 100 + '}' * 101,
        }
        self.start(bad)
        graph = invoke(kernel.CLI, 'export', self.current)
        self.assertEqual(graph['metadata']['providers']['native-csharp']['errors'], len(bad))
        self.assertFalse(graph['nodes'])

    def test_defined_branch(self):
        """Exclude a malformed inactive branch only when NET is explicitly defined."""
        body = 'class A { void F(){\n#if !NET\nX());\n#else\nF();\n#endif\n} }'
        self.start({'Trimming.cs': body}, '--semantic', '--define', 'NET')
        graph = invoke(kernel.CLI, 'export', self.current)
        self.assertEqual(graph['metadata']['providers']['native-csharp']['errors'], 0)
        self.assertEqual([e['name'] for e in graph['links']], ['F'])


if __name__ == '__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
