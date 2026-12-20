"""Check compiler-derived lexical sites against fresh and incremental indexes."""
from collections import Counter
from pathlib import Path
import sys
import unittest

import stream


class CompilerBraces(unittest.TestCase):
    """Compare named call sites, preserving their exact multiplicity."""
    step = stream.Streaming.step

    def setUp(self):
        """Replay edits using the segmented cache and compare with a cold build."""
        stream.Streaming.setUp(self)
        self.flags = ['--incremental', '--segmented']

    def calls(self):
        """Include full lexical owners to detect accidental global matches."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertFalse(any(p['errors'] for p in graph['metadata']['providers'].values()))
        signatures = {n['id']: n['signature'] for n in graph['nodes']}
        return Counter((signatures[e['source']], e['line'], signatures[e['target']])
                       for e in graph['links'] if e['relation'] == 'calls')

    def test_script_helpers(self):
        """Hoist direct declarations without leaking names into siblings or imports."""
        source = """function token() {}
function parse(token) {
    read();
    function read() { token(); scan(); }
    function scan() { read(); }
}
function other() { read(); token(); }
function outside() { scan(); }"""
        for suffix in ('js', 'ts'):
            with self.subTest(suffix=suffix):
                path = 'parser.' + suffix
                self.step({path: source})
                self.assertEqual(self.calls(), {
                    ('parse(1)', 3, 'parse.read(0)'): 1,
                    ('parse.read(0)', 4, 'parse.scan(0)'): 1,
                    ('parse.scan(0)', 5, 'parse.read(0)'): 1,
                    ('other(0)', 7, 'token(0)'): 1,
                })
                self.step({path: None})

    def test_shadowed_import(self):
        """A captured parameter cannot resolve as a same-named imported namespace."""
        source = """import * as api from './lib';
function parse(api) {
    function nested() { api.read(); }
    nested();
}
function outside() { api.read(); }"""
        self.step({'lib.js': 'export function read() {}', 'parser.js': source})
        self.assertEqual(self.calls(), {
            ('parse(1)', 4, 'parse.nested(0)'): 1,
            ('outside(0)', 6, 'read(0)'): 1,
        })

    def test_shadowed_constructor(self):
        """Captured values hide imported constructors and the inferred instance types."""
        lib = 'export class Engine { constructor() {} run() {} }'
        source = """import { Engine } from './lib';
import * as api from './lib';
function outer(Engine, api) {
    function inside() {
        const a = new Engine();
        const b = new api.Engine();
        a.run(); b.run();
    }
    inside();
}"""
        self.step({'lib.js': lib, 'parser.js': source})
        expected = Counter({('outer(2)', 9, 'outer.inside(0)'): 1})
        self.assertEqual(self.calls(), expected)
        self.step({'parser.js': source.replace('outer(Engine, api)', 'outer(a, b)')})
        expected['outer.inside(0)', 7, 'Engine.run(0)'] = 2
        for line in (5, 6):
            expected['outer.inside(0)', line, 'Engine.constructor(0)'] = 1
        self.assertEqual(self.calls(), expected)

    def test_ts_scopes(self):
        """Keep typed helpers within each parent and skip named expressions."""
        source = """namespace Parser {
    function token() {}
    function parse() {
        const unused = function hidden() {};
        return visit();
        function visit(): void { token(); }
    }
    function scan() {
        function visit() { hidden(); }
        visit();
    }
}"""
        self.step({'parser.ts': source})
        expected = Counter({
            ('Parser.parse(0)', 5, 'Parser.parse.visit(0)'): 1,
            ('Parser.parse.visit(0)', 6, 'Parser.token(0)'): 1,
            ('Parser.scan(0)', 10, 'Parser.scan.visit(0)'): 1,
        })
        self.assertEqual(self.calls(), expected)
        self.step({'parser.ts': source.replace('function visit(): void { token(); }', '')})
        self.assertEqual(self.calls(), {('Parser.scan(0)', 10, 'Parser.scan.visit(0)'): 1})

    def test_java_member_types(self):
        """A private member type can appear after all uses and shadow a package class."""
        source = """class Table { void store() {} }
class Parser {
    Table field;
    void parse() {
        field.store();
        Table local = new Table();
        local.store();
    }
    private static class Table {
        private Table() {}
        private void store() {}
    }
}
class Outside { void skip(Parser.Table t) { t.store(); } }"""
        self.step({'Parser.java': source})
        self.assertEqual(self.calls(), {
            ('Parser.parse(0)', 5, 'Parser.Table.store(0)'): 1,
            ('Parser.parse(0)', 6, 'Parser.Table.Table(0)'): 1,
            ('Parser.parse(0)', 7, 'Parser.Table.store(0)'): 1,
        })
        updated = source.replace('private static class Table', 'private static class Other')
        self.step({'Parser.java': updated.replace('private Table()', 'private Other()')})
        self.assertEqual(self.calls(), {('Parser.parse(0)', line, 'Table.store(0)'): 1 for line in (5, 7)})

    def test_go_factory(self):
        """Only a direct call with matching arity and a single local result supplies the type."""
        source = """package parse
type Tree struct{}
func (t *Tree) read() {}
func parse() {
    t := New("x")
    t.read()
    wrong := New()
    wrong.read()
    chain := New("x").other()
    chain.read()
    unknown := Pair("x")
    unknown.read()
}
func skip(New func(string) *Tree) { t := New("x"); t.read() }
func New(name string, extra ...string) *Tree { return nil }
func Pair(name string) (*Tree, error) { return nil, nil }"""
        self.step({'parse.go': source})
        self.assertEqual(self.calls(), {
            ('parse(0)', 5, 'New(1)'): 1,
            ('parse(0)', 6, 'Tree.read(0)'): 1,
            ('parse(0)', 9, 'New(1)'): 1,
            ('parse(0)', 11, 'Pair(1)'): 1,
        })
        self.step({'parse.go': source.replace('extra ...string) *Tree', 'extra ...string) *Other')})
        self.assertFalse(any(target == 'Tree.read(0)' for _, _, target in self.calls()))

    def test_delegation(self):
        """Recognize direct constructor delegation, keeping field initializers separate."""
        source = """struct Lexer {
    Lexer(int n) {}
    Lexer() : Lexer{1} { read(); }
    Lexer(int a, int b) : Lexer(a) {}
    void read() {}
};
struct Parser { Lexer member; Parser() : member(1) {} };"""
        self.step({'lexer.cpp': source})
        expected = Counter({
            ('Lexer.Lexer(0)', 3, 'Lexer.Lexer(1)'): 1,
            ('Lexer.Lexer(0)', 3, 'Lexer.read(0)'): 1,
            ('Lexer.Lexer(2)', 4, 'Lexer.Lexer(1)'): 1,
        })
        self.assertEqual(self.calls(), expected)
        self.step({'lexer.cpp': source.replace('Lexer(int n) {}', 'Lexer(int n) {} Lexer(float n) {}')})
        self.assertEqual(self.calls(), {('Lexer.Lexer(0)', 3, 'Lexer.read(0)'): 1})


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv[1]).resolve()
    unittest.main(argv=sys.argv[:1])
