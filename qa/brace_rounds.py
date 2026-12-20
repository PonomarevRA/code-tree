"""Replay compiler-derived native binding cases against cold and updated snapshots."""
from collections import Counter
from pathlib import Path
import sys
import unittest

import stream


class BraceRounds(unittest.TestCase):
    """Check call ownership and exact multiplicity, including missing edges."""
    step = stream.Streaming.step

    def setUp(self):
        """Exercise the native incremental cache and segmented symbol index."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--incremental', '--segmented']

    def calls(self):
        """Compare physical sites so repeated calls cannot hide a lost binding."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertFalse(any(v['errors'] for v in graph['metadata']['providers'].values()))
        nodes = {n['id']: n for n in graph['nodes']}
        return Counter((nodes[e['source']]['name'], e['line'], nodes[e['target']]['name'])
                       for e in graph['links'] if e['relation'] == 'calls')

    def test_computed_property(self):
        """Model parser.ts forEachChildTable, including two visits from one body."""
        source = """function visit(node: Node) {}
const table: Handlers = {
    [Kind.Member]: function walk<T>(node: Node): T | undefined {
        visit(node.left);
        visit(node.right);
    },
};
function outside() { walk(null); }"""
        self.step({'handlers.ts': source})
        expected = Counter({('walk', 4, 'visit'): 1, ('walk', 5, 'visit'): 1})
        self.assertEqual(self.calls(), expected)
        self.step({'handlers.ts': source.replace('visit(node.right)', 'missing(node.right)')})
        del expected['walk', 5, 'visit']
        self.assertEqual(self.calls(), expected)

    def test_local_names(self):
        """Keep named expressions private even when another binding shares the name."""
        source = """function visit() {}
function run() {}
const table = {
    first: async function run() { visit(); run(); },
    second: function* iterate() { yield visit(); },
    nested: { other: function hidden() { visit(); } },
};
function outside() { run(); iterate(); hidden(); }"""
        self.step({'handlers.js': source})
        self.assertEqual(self.calls(), Counter({('run', 4, 'visit'): 1,
                                                ('iterate', 5, 'visit'): 1,
                                                ('outside', 8, 'run'): 1}))

    def test_enum_bodies(self):
        """Keep javac-style enum constant overrides separate from ordinary members."""
        source = """class Parser {
    void statement() {}
    void clause() {}
    enum Action {
        @Deprecated BLOCK(1) { void recover(Parser p) { p.statement(); } },
        CATCH(2) { void recover(Parser p) { p.clause(); } };
        Action(int n) {}
        abstract void recover(Parser p);
        void other(Parser p) { p.statement(); }
    }
}"""
        self.step({'Parser.java': source})
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual({n['signature'] for n in graph['nodes'] if n['name'] == 'recover'},
                         {'Parser.Action.BLOCK.recover(1)', 'Parser.Action.CATCH.recover(1)',
                          'Parser.Action.recover(1)'})
        self.assertEqual(self.calls(), Counter({('recover', 5, 'statement'): 1,
                                                ('recover', 6, 'clause'): 1,
                                                ('other', 9, 'statement'): 1}))
        self.step({'Parser.java': source.replace('p.clause()', 'p.unknown()')})
        self.assertNotIn(('recover', 6, 'clause'), self.calls())

    def test_api_declarators(self):
        """A return macro must not steal the body or hide the second argument."""
        source = """#define LIB_API(T) T
LIB_API(int)
fetch(int a, int b) { return a+b; }
LIB_API(int)
scan(int a) { return fetch(a, 1); }"""
        for suffix in ('c', 'cpp'):
            with self.subTest(suffix=suffix):
                path = 'input.' + suffix
                self.step({path: source})
                self.assertEqual(self.calls(), Counter({('scan', 5, 'fetch'): 1}))
                self.step({path: None})

    def test_assert_identifier(self):
        """Only visible user assertions are targets in Go and TypeScript."""
        self.step({'parser.go': """package parser
func assert(ok bool, msg string) {}
func parse() { assert(true, "test") }
func shadow(assert func(bool, string)) { assert(true, "ignored") }""",
                   'parser.ts': """function assert(ok: boolean) {}
function read() { assert(true); }
function skip(assert: () => void) { assert(); }"""})
        self.assertEqual(self.calls(), Counter({('parse', 3, 'assert'): 1,
                                                ('read', 2, 'assert'): 1}))


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv[1]).resolve()
    unittest.main(argv=sys.argv[:1])
