"""ES module, class and typed-receiver cases over the public stream protocol."""
from pathlib import Path
import sys
import unittest
import stream
from cache_check import rows


class TypeScript(unittest.TestCase):
    """Use the stream suite's byte-for-byte clean rebuild check for every delta."""

    def setUp(self):
        """Allocate an independent chain of immutable snapshots per case."""
        self.session = stream.Streaming()
        self.session.setUp()
        self.addCleanup(self.session.doCleanups)

    def step(self, changes):
        """Preserve repeated call sites. Check private cache fields after decoding."""
        self.session.step(changes)
        graph = stream.invoke(stream.BINARY, 'export', self.session.snapshot)
        for row in rows(self.session.snapshot):
            self.assertNotIn(b'BODY_MARKER', row)
        names = {n['id']: n['signature'] for n in graph['nodes']}
        self.assertNotIn("BODY_MARKER", str(graph))
        self.nodes = list(names.values())
        self.unresolved = graph['metadata']['unresolved']
        return sorted((names[e['source']],names[e['target']]) for e in graph['links'])

    def test_exported_members(self):
        """Resolve only the correct instance, static or explicit constructor slot."""
        pairs = self.step({
            'lib.ts': '''class Service {
                constructor(x: number) {}
                static make() {}
                read() {}
                private hidden() {}
            }
            export { Service as Client };''',
            'app.ts': '''import { Client as API } from './lib.js';
            function start(s: API) {
                API.make(); s.read(); const x = new API(1); x.read();
                s.make(); API.read(); s.hidden(); new API();
            }'''})
        self.assertEqual(pairs, [('start(1)','Service.constructor(1)'),
                                 ('start(1)','Service.make(0)'),
                                 ('start(1)','Service.read(0)'),
                                 ('start(1)','Service.read(0)')])
        self.assertEqual(self.unresolved, 4)

    def test_namespace_and_type_only(self):
        """Namespace imports and TS type imports grant different value access."""
        pairs = self.step({
            'lib.ts': '''export class Box<T> { static create() {} get() {} }
                export namespace Tool { export function run() {} function local() {} }''',
            'app.ts': '''import * as api from './lib';
                import type { Box } from './lib';
                function go(x: api.Box<number>, y: Box<number>) {
                    api.Box.create(); x.get(); y.get(); Box.create(); api.Tool.run(); api.Tool.local();
                }'''})
        self.assertEqual(pairs,[('go(2)','Box.create(0)'),('go(2)','Box.get(0)'),
                                ('go(2)','Box.get(0)'),('go(2)','Tool.run(0)')])
        self.assertEqual(self.unresolved, 2)

    def test_field_types(self):
        """Fields and parameter properties can appear after the first method."""
        pairs = self.step({'m.ts': '''class Engine { process() {} }
            class Worker {
                go() { this.left.process(); this.right.process(); this.other.process(); }
                constructor(private readonly left: Engine) {}
                private right = new Engine();
            }'''})
        self.assertEqual(pairs,[('Worker.go(0)','Engine.process(0)')]*2)

    def test_shadows(self):
        """Reassignment, shadowing and unions do not establish a unique class."""
        pairs = self.step({'m.ts': '''class Box { static create() {} get() {} }
            function run(Box, a: Box | string, b: Box[], next) {
                Box.create(); a.get(); b.get(); let moved: Box = next;
                moved = next; moved.get();
                const x = new Box(); x.get();
            }'''})
        self.assertFalse(pairs)

    def test_reexport_delta(self):
        """Unresolved, redirected and deleted re-exports rebind old callers."""
        app = "import { API } from './facade'; function start(x: API) { x.read(); }"
        facade = "export { Client as API } from './middle';"
        middle = "import C from './lib'; export { C as Client };"
        lib = 'export default class A { read() { return "BODY_MARKER"; } }'
        self.assertFalse(self.step({'app.ts': app, 'facade.ts': facade, 'middle.ts': middle}))
        self.assertEqual(self.step({'lib.ts': lib}), [('start(1)','A.read(0)')])
        self.assertFalse(self.step({'lib.ts': lib.replace('read()', 'read(x)')}))
        self.assertEqual(self.step({'lib.ts': lib.replace('class A', 'class B')}), [('start(1)','B.read(0)')])
        self.assertFalse(self.step({'middle.ts': None}))

    def test_object_return_type(self):
        """Object return annotations do not count as bodies, even in type-only overloads."""
        pairs = self.step({'m.ts': """
            interface Shape { fake(): { get(): number }; }
            function value() { return 1; }
            function object(x: string): { key: number };
            function object(x: string): { key: number } {
                if (!x) return { key: value() };
                return { key: value() };
            }
            function nested(): Promise<{ key: number }> { return value(); }
        """})
        self.assertEqual(sorted(self.nodes), ['nested(0)','object(1)','value(0)'])
        self.assertEqual(pairs,[('nested(0)','value(0)'),('object(1)','value(0)'),('object(1)','value(0)')])

    def test_template_code_only(self):
        """Nested substitutions preserve executable sites, escapes, comments and outer arity."""
        pairs = self.step({'a.ts': r"""
            import { cut } from './text.js';
            function show(x: string) { return x; }
            function format(x: string) {
                return show(`BODY_MARKER() \${BODY_MARKER()} ${cut(x, "}")} ${`nested ${cut(x,"}")}`}
                    ${/* BODY_MARKER() */ /BODY_MARKER()/.test(x) ? x : "BODY_MARKER()"}`);
            }
        """, 'text.ts':'export function cut(x: string, y: string) { return x; }'})
        self.assertEqual(pairs,[('format(1)','cut(2)'),('format(1)','cut(2)'),('format(1)','show(1)')])
        self.assertEqual(self.unresolved, 1)

    def test_cycle_and_ambiguity(self):
        """Cycles terminate, and ambiguous forwarded targets do not win by order."""
        app = "import { run } from './lib'; function main() { run(); }"
        facade = "export { run } from './api';"
        self.assertFalse(self.step({'app.js':app, 'lib.js':facade, 'api.js':"export { run } from './lib';"}))
        body = 'export function run() {}'
        self.assertFalse(self.step({'api.js':body, 'api.ts':body}))
        self.assertEqual(self.step({'api.ts':None}), [('main(0)','run(0)')])


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
