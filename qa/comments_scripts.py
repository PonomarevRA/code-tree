"""Comment boundaries with physical positions and cold/incremental graph parity."""
import sys
import unittest

import kernel
from scripts import TEST_CASES
from stream import invoke


class CommentBoundaries(unittest.TestCase):
    """Keep a single genuine call while adding declaration-shaped distractions."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def real_call(self, callee='leaf'):
        """
        Require exactly one resolved call to callee and no lexical errors.

        Return its physical site so tests can also check source coordinates.
        """
        graph = invoke(kernel.CLI, 'export', self.current)
        for provider in graph['metadata']['providers'].values():
            self.assertEqual(provider['errors'], 0)
        self.assertEqual(graph['metadata']['unresolved'], 0)
        names = {node['id']: node['name'] for node in graph['nodes']}
        self.assertNotIn('fake', names.values())
        links = graph['links']
        self.assertEqual([(names[e['source']], e['relation'], names[e['target']])
                          for e in links], [('run', 'calls', callee)])
        return links[0]

    def test_kotlin(self):
        """
        Distinguish a newline inside a comment from a separator before a call.
        """
        initial = 'fun leaf() = 1\r\nfun run() = leaf ()'
        self.start({'A.kt': initial}, '--semantic')
        self.real_call()
        block = '/*\r\n /* ) */ fun fake() = leaf()\r\n */'
        self.edit({'A.kt': initial.replace('leaf ()', f'leaf {block} ()')})
        self.assertEqual(self.real_call()['line'], 2)
        self.edit({'A.kt': initial.replace('= leaf ()', f'= {block} leaf()')})
        site = self.real_call()
        self.assertEqual((site['line'], site['column']), (4, 5))
        self.edit({'A.kt': initial})
        self.real_call()

    def test_trailing_closure(self):
        """
        Keep a multiline comment from changing the arity of a trailing lambda.
        """
        prefix = 'fun leaf(action: () -> Int) = 1\nfun run() = leaf'
        self.start({'B.kt': prefix + ' { 1 }'}, '--semantic')
        self.real_call()
        for gap in ['/*\n*/', '() /* fake()\n*/']:
            self.edit({'B.kt': prefix + gap + ' { 1 }'})
            self.real_call()

    def test_ruby(self):
        """
        Require a complete document marker even if its prefix is in column one.
        """
        files = TEST_CASES['ruby']
        self.start(files, '--semantic')
        self.real_call()
        comment = '=begin docs\n=ending\ndef fake()\nleaf()\nend\n=end docs\n'
        self.edit({'unit.rb': comment + files['unit.rb']})
        self.real_call()

    def test_matlab(self):
        """
        Reject block markers sharing a line with text, including a fake closing tag.
        """
        files = TEST_CASES['matlab']
        self.start(files, '--semantic')
        self.real_call()
        source = files['unit.m']
        comment = '  %{\r\n %} text\r\nfunction fake()\nleaf()\nend\n  %}\n'
        self.edit({'unit.m': '%{\n%{\n%}\nfunction fake()\nend\n%}\n' + source})
        self.real_call()
        self.edit({'unit.m': comment + source})
        self.real_call()
        self.edit({'unit.m': '%{ note\n' + source.replace('1;', '1; %{')})
        self.real_call()

    def test_amdp(self):
        """
        Ignore unmatched delimiters in SQLScript while preserving later ABAP calls.
        """
        prefix = 'CLASS z IMPLEMENTATION. METHOD test BY DATABASE PROCEDURE FOR HDB LANGUAGE SQLSCRIPT. '
        body = 'SELECT 1 FROM DUMMY; ENDMETHOD. METHOD run. test( ). ENDMETHOD. ENDCLASS.'
        self.start({'z.abap': prefix + body}, '--semantic')
        self.real_call('test')
        comment = '/* ) ENDMETHOD.\n METHOD fake. */ '
        self.edit({'z.abap': prefix + comment + body})
        self.real_call('test')


if __name__ == '__main__':
    kernel.CLI, = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
