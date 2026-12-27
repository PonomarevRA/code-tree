"""Verify callback ownership, lexical exclusions and stream update parity."""
from pathlib import Path
import sys
import unittest

import kernel
from stream import invoke


class Callbacks(unittest.TestCase):
    """Run the actual JS/TS binders and compare all update artifacts with a cold build."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def graph(self):
        """Keep parallel sites and their physical caller and callee coordinates."""
        graph = invoke(kernel.CLI, 'export', self.current)
        self.assertFalse(any(p['errors'] for p in graph['metadata']['providers'].values()))
        self.nodes = {node['id']: node for node in graph['nodes']}
        self.links = graph['links']
        return sorted((e['line'], e['column'], e['source'], e['target'])
                      for e in self.links if e['relation'] == 'calls')

    def test_sibling_handlers(self):
        """Keep both sites on a single line and leave unrelated code outside each callback."""
        source = """import { load as read } from './lib.js';
function left() { read(1); }
register("💡", async (x) => { read(x); read(x); });
register(function (v) { return read(v); }, v => read(v));
function right() { read(2); }
register(read);
read(3);"""
        self.start({'lib.js': 'export function load(v) {}', 'app.js': source},
                   '--semantic', '--infer', '--segmented')
        target = 'lib.js:1:17'
        expected = [(2, 19, 'app.js:2:10', target),
                    (3, 31, 'app.js:3:26', target), (3, 40, 'app.js:3:26', target),
                    (4, 32, 'app.js:4:10', target), (4, 49, 'app.js:4:46', target),
                    (5, 20, 'app.js:5:10', target)]
        self.assertEqual(self.graph(), expected)
        self.edit({'app.js': source.replace('read(x); read(x)', 'read(x); nope(x)')})
        self.assertEqual(self.graph(), expected[:2] + expected[3:])
        self.edit({'lib.js': 'export function load(a, b) {}'})
        self.assertEqual(self.graph(), [])
        self.edit({'lib.js': 'export function load(v) {}', 'app.js': source})
        self.assertEqual(self.graph(), expected)

    def test_nested_callbacks(self):
        """A short expression stops at the next argument. A nested declaration owns its body."""
        source = """import { load } from './lib';
function start() {
  register((x: number): void => {
    load(x);
    register(y => load(y), load(x));
    function helper() { load(x); }
  });
  load(0);
}"""
        self.start({'lib.ts': 'export function load(value: number) {}', 'app.ts': source},
                   '--structure', '--segmented')
        target = 'lib.ts:1:17'
        outer = 'app.ts:3:30'
        inner = 'app.ts:5:16'
        self.assertEqual(self.graph(), [
            (4, 5, outer, target), (5, 19, inner, target), (5, 28, outer, target),
            (6, 25, 'app.ts:6:14', target), (8, 3, 'app.ts:2:10', target)])
        parents = [(e['source'], e['target']) for e in self.links if e['relation'] == 'contains']
        self.assertIn((outer, inner), parents)
        self.assertIn(('app.ts:2:10', outer), parents)
        self.assertEqual(self.nodes[inner]['kind'], 'lambda')
        self.edit({'app.ts': '\n' + source})

    def test_reverse_impact(self):
        """Changing a callback target reaches the caller through one containment edge."""
        source = """function run() { return defer(() => leaf()); }
function leaf() {}"""
        self.start({'app.js': source}, '--semantic', '--infer', '--segmented')
        self.assertEqual(self.graph(), [(1, 37, 'app.js:1:34', 'app.js:2:10')])
        impact = invoke(kernel.CLI, 'impact', self.current, '--node', 'app.js:2:10')
        self.assertEqual([(r['id'], r['depth']) for r in impact['rows']],
                         [('app.js:2:10', 0), ('app.js:1:34', 1), ('app.js:1:10', 2)])
        self.edit({'app.js': source.replace('leaf()', 'miss()', 1)})
        self.assertEqual(self.graph(), [])

    def test_hidden_closures(self):
        """Stored functions, catch variables and destructured locals must not capture an import."""
        source = """import { read } from './lib';
on(() => { try {} catch (read) { read(1); } });
on(() => { var x, read; read(2); });
on(() => { const {x: {read}} = obj; read(3); });
on(() => { const deferred = (read) => read(4); });
on(() => (read) => read(5));
on(() => { const deferred = function (read) { on(() => read(6)); }; });
on(() => { class read {} read(7); });
on(() => { function read(v) {} read(8); });
on((() => read(9)));"""
        self.start({'lib.js': 'export function read(x) {}', 'app.js': source}, '--semantic')
        calls = self.graph()
        self.assertEqual([c for c in calls if c[3].startswith('lib.js:')],
                         [(10, 11, 'app.js:10:8', 'lib.js:1:17')])

    def test_typed_callback(self):
        """A generic return type must not orphan the lambda in the optional tree."""
        source = """import * as util from './lib';
function outer() {
  register(async (x: number): Promise<void> => { util.load(x); });
}"""
        self.start({'lib.ts': 'export function load(x: number) {}', 'app.ts': source}, '--structure')
        calls = self.graph()
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][3], 'lib.ts:1:17')
        parents = [e['source'] for e in self.links if e['relation'] == 'contains' and e['target'] == calls[0][2]]
        self.assertEqual(parents, ['app.ts:2:10'])

    def test_jsx_nested_handlers(self):
        """Inline attributes in a map callback retain their original calls and bindings."""
        source = """import { show } from './lib';
function draw(rows) {
  return rows.map(row => <Item select={() => show(row)} other={show => show(row)} />);
}"""
        self.start({'lib.js': 'export function show(x) {}', 'app.jsx': source}, '--semantic')
        self.assertEqual(self.graph(), [(3, 46, 'app.jsx:3:43', 'lib.js:1:17')])

    def test_arrow_this(self):
        """Arrow callbacks capture this, while ordinary function expressions have their own this."""
        source = """class R { leaf(){} run(){ return items.map(x => this.leaf()); }}
class S { leaf(){} run(){ return items.map(function(x){ this.leaf(); }); }}"""
        self.start({'x.js': source, 'x.ts': source}, '--semantic', '--infer', '--segmented')
        self.assertEqual(self.graph(), [(1, 54, 'x.js:1:46', 'x.js:1:11'),
                                        (1, 54, 'x.ts:1:46', 'x.ts:1:11')])
        nested = source.replace('x => this.leaf()', 'x => items.map(y => this.leaf())')
        self.edit({'x.ts': nested})
        self.assertEqual(self.graph(), [(1, 54, 'x.js:1:46', 'x.js:1:11'),
                                        (1, 69, 'x.ts:1:61', 'x.ts:1:11')])

    def test_captured_receiver(self):
        """The nearest binding wins, including an untyped parameter shadowing an outer instance."""
        source = """class R { leaf(){} } function run(){ const r = new R(); return items.map(x => r.leaf()); }"""
        self.start({'x.js': source, 'x.ts': source}, '--semantic', '--infer', '--segmented')
        self.assertEqual(self.graph(), [(1, 81, 'x.js:1:76', 'x.js:1:11'),
                                        (1, 81, 'x.ts:1:76', 'x.ts:1:11')])
        shadow = source.replace('x =>', 'r =>')
        self.edit({'x.js': shadow, 'x.ts': shadow})
        self.assertEqual(self.graph(), [])
        nested = source.replace('x => r.leaf()', 'r => items.map(y => r.leaf())')
        self.edit({'x.js': nested, 'x.ts': nested})
        self.assertEqual(self.graph(), [])

    def test_inherited_target(self):
        """The TS object pass resolves inherited members under the same lexical owner."""
        source = """class Base { leaf() {} }
class R extends Base { run(){ return items.map(x => this.leaf()); } }
function visit(r: R) { items.map(x => r.leaf()); items.map(r => r.leaf()); }"""
        self.start({'x.ts': source}, '--semantic', '--segmented')
        self.assertEqual(self.graph(), [(2, 58, 'x.ts:2:50', 'x.ts:1:14'),
                                        (3, 41, 'x.ts:3:36', 'x.ts:1:14')])

    def test_object_method(self):
        """An object method declaration and its body must not create calls from the outer arrow."""
        source = """import { read } from './lib';
function run(){ on(() => { const obj = { read(v) {return read(v)} }; read(1); }); }"""
        self.start({'lib.js': 'export function read(x) {}', 'x.js': source}, '--semantic')
        self.assertEqual(self.graph(), [(2, 70, 'x.js:2:23', 'lib.js:1:17')])
        self.edit({'x.js': source.replace('read(1);', '')})
        self.assertEqual(self.graph(), [])

    def test_call_then_statement_block(self):
        """A standalone block after a call is separate with or without an explicit semicolon."""
        source = """import { read } from './lib';
function run(){ on(() => { read(1)
{read(2)}
 }); }"""
        self.start({'lib.js': 'export function read(x) {}', 'x.js': source, 'x.ts': source},
                   '--semantic', '--infer', '--segmented')
        expected = [(2, 28, 'x.js:2:23', 'lib.js:1:17'), (2, 28, 'x.ts:2:23', 'lib.js:1:17'),
                    (3, 2, 'x.js:2:23', 'lib.js:1:17'), (3, 2, 'x.ts:2:23', 'lib.js:1:17')]
        self.assertEqual(self.graph(), expected)
        explicit = source.replace('read(1)', 'read(1);')
        self.edit({'x.js': explicit, 'x.ts': explicit})
        self.assertEqual(self.graph(), expected)
        for prefix, suffix in (('label: ', ''), ('switch (n) { case 1: ', '}')):
            with self.subTest(prefix=prefix):
                block = prefix + '{read(1)\n{read(2)}}' + suffix
                edited = source.replace('read(1)\n{read(2)}', block)
                self.edit({'x.js': edited, 'x.ts': edited})
                first = 29 + len(prefix)
                self.assertEqual(self.graph(), [
                    (2, first, 'x.js:2:23', 'lib.js:1:17'), (2, first, 'x.ts:2:23', 'lib.js:1:17'),
                    *expected[2:]])

    def test_object_method_keys(self):
        """Check computed, quoted and generic methods, including calls in the computed key."""
        source = """import { read } from './lib';
function run(){ on(() => { const obj = { ["read"](v) {return read(v)} }; read(1); }); }"""
        self.start({'lib.js': 'export function read(x) {}', 'x.js': source, 'x.ts': source},
                   '--semantic', '--infer', '--segmented')
        js = 'x.js:2:23'
        ts = 'x.ts:2:23'
        target = 'lib.js:1:17'
        self.assertEqual(self.graph(), [(2, 74, js, target), (2, 74, ts, target)])
        quoted = source.replace('["read"]', '"read"')
        generic = source.replace('["read"](v)', 'read<T>(v: T)')
        self.edit({'x.js': quoted, 'x.ts': generic})
        self.assertEqual(self.graph(), [(2, 72, js, target), (2, 76, ts, target)])
        computed = source.replace('["read"]', 'a: 1, [read(0)]')
        self.edit({'x.js': computed, 'x.ts': computed})
        self.assertEqual(self.graph(), [(2, 49, js, target), (2, 49, ts, target),
                                        (2, 81, js, target), (2, 81, ts, target)])
        nested = source.replace('= {', '= { sub: {').replace('};', '} };')
        self.edit({'x.js': nested, 'x.ts': nested})
        self.assertEqual(self.graph(), [(2, 83, js, target), (2, 83, ts, target)])

    def test_stored_arrow_postfix(self):
        """Postfix updates finish a value. A prefix update or binary operator still needs its operand."""
        source = """import { read } from './lib';
function run(){ on(() => { const f = x => x++
read(1)
 }); }"""
        self.start({'lib.js': 'export function read(x) {}', 'x.js': source, 'x.ts': source},
                   '--semantic', '--infer', '--segmented')
        expected = [(3, 1, 'x.js:2:23', 'lib.js:1:17'), (3, 1, 'x.ts:2:23', 'lib.js:1:17')]
        self.assertEqual(self.graph(), expected)
        for expr in ('x++;', 'x--', 'x--;', 'x++ &&', 'x-- &&', '++', '--'):
            with self.subTest(expr=expr):
                edited = source.replace('x++', expr)
                if expr in ('++', '--'):
                    edited = edited.replace('read(1)', 'read(1).value')
                self.edit({'x.js': edited, 'x.ts': edited})
                self.assertEqual(self.graph(), expected if expr in ('x++;', 'x--', 'x--;') else [])
        block = source.replace('read(1)', '{read(1)}')
        self.edit({'x.js': block, 'x.ts': block})
        self.assertEqual(self.graph(), [(3, 2, 'x.js:2:23', 'lib.js:1:17'),
                                        (3, 2, 'x.ts:2:23', 'lib.js:1:17')])

    def test_stored_arrow_line_break(self):
        """An omitted semicolon ends a statement, except when the next line continues the expression."""
        source = """import { read } from './lib';
function run(){ on(() => { const f = x => x
read(1)
}); }"""
        self.start({'lib.js': 'export function read(x) {}', 'x.js': source}, '--semantic')
        expected = [(3, 1, 'x.js:2:23', 'lib.js:1:17')]
        self.assertEqual(self.graph(), expected)
        self.edit({'x.js': source.replace('=> x\n', '=> x;\n')})
        self.assertEqual(self.graph(), expected)
        self.edit({'x.js': source.replace('=> x\n', '=> x &&\n')})
        self.assertEqual(self.graph(), [])
        self.edit({'x.js': source.replace('=> x\n', '=> x\n  && ')})
        self.assertEqual(self.graph(), [])

    def test_lexical_exclusions(self):
        """Parameters and locals hide imports only inside their own callback or descendants."""
        source = """import { load as read } from './lib';
import type { load as onlyType } from './lib';
register(read => read(1));
register(({read}) => read(2));
register(function (read) { read(3); });
register(() => { const read = other; read(4); });
register((read: any) => { register(() => read(5)); });
register(() => { obj.read(6); onlyType(7); });
register(() => { /* read(8) */ return "read(9)"; });
function outside(read: any) { register(() => read(10)); }
function around() {
  register(() => { let read; read(11); });
  read(12);
}
register(() => read(13));"""
        self.start({'lib.ts': 'export function load(x: number) {}', 'app.ts': source}, '--semantic')
        self.assertEqual(self.graph(), [(13, 3, 'app.ts:11:10', 'lib.ts:1:17'),
                                        (15, 16, 'app.ts:15:13', 'lib.ts:1:17')])


if __name__ == '__main__':
    kernel.CLI = Path(sys.argv[1]).resolve()
    unittest.main(argv=sys.argv[:1])
