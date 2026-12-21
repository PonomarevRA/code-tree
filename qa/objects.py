"""Semantic TS and Java declarations and call sites through the public stream protocol."""
from collections import Counter
from pathlib import Path
import sys
import unittest

import stream
from cache_check import rows


class Objects(unittest.TestCase):
    """Rebuild each revision in reverse input order to check cached object facts."""

    def setUp(self):
        """Enable semantic facts on a fresh immutable chain of snapshots."""
        self.session = stream.Streaming()
        self.session.setUp()
        self.addCleanup(self.session.doCleanups)
        self.session.flags = ['--semantic']

    def step(self, changes):
        """Return repeated relations by signature and verify source-free persistence."""
        self.session.step(changes)
        graph = stream.invoke(stream.BINARY, 'export', self.session.snapshot)
        self.assertNotIn('OBJECT_MARKER', str(graph))
        for row in rows(self.session.snapshot):
            self.assertNotIn(b'OBJECT_MARKER', row)
        self.names = {n['id']: n['signature'] for n in graph['nodes']}
        self.unresolved = [(n['signature'], u['name'])
                           for n in graph['nodes'] for u in n.get('unresolved', [])]
        return Counter((self.names[e['source']], e['relation'], self.names[e['target']])
                       for e in graph['links'] if e['relation'] not in
                       ('contains', 'imports', 'includes', 'depends_on'))

    def test_ts_interface_delta(self):
        """A call targets its interface even as concrete implementations arrive and leave."""
        api = 'export interface Port { send(x: number): void; }'
        client = """import type { Port as P } from './api';
            export function use(p: P) { p.send(5); }"""
        worker = """import { Port } from './api.js';
            export class Worker implements Port { send(x: number) {} }"""
        calls = Counter({('use(1)', 'calls', 'Port.send(1)'): 1})
        self.assertEqual(self.step({'client.ts': client, 'api.ts': api}), calls)
        self.assertNotIn(('use(1)', 'send'), self.unresolved)
        adds = Counter({('Worker', 'implements', 'Port'): 1,
                        ('use(1)', 'dispatches_to', 'Worker.send(1)'): 1})
        self.assertEqual(self.step({'worker.ts': worker}), calls + adds)
        second = Counter({('Other', 'implements', 'Port'): 1,
                          ('use(1)', 'dispatches_to', 'Other.send(1)'): 1})
        self.assertEqual(self.step({'other.ts': worker.replace('Worker', 'Other')}), calls + adds + second)
        self.assertEqual(self.step({'worker.ts': None}), calls + second)
        self.assertFalse(self.step({'api.ts': None}))

    def test_ts_wide_interface_dispatch(self):
        """Both call sites keep all compatible implementations of a wide interface."""
        api = 'export interface Port { send(...args: unknown[]): void; }'
        client = """import { Port } from './api';
            export function use(p: Port) { p.send(5); p.send(6); }"""
        workers = ["import { Port } from './api';"]
        for i in range(50):
            workers.append(f'class Worker{i} implements Port {{ send(...args: unknown[]) {{}} }}')
        workers.extend(f'class Child{i} extends Worker0 {{}}' for i in range(50))
        workers.append('class Unrelated { send(...args: unknown[]) {} }')
        files = {'api.ts': api, 'client.ts': client, 'workers.ts': '\n'.join(workers)}
        expected = Counter({('use(1)', 'calls', 'Port.send(0)'): 2})
        for i in range(50):
            expected[(f'Worker{i}', 'implements', 'Port')] = 1
            expected[(f'Child{i}', 'inherits', 'Worker0')] = 1
            expected[('use(1)', 'dispatches_to', f'Worker{i}.send(0)')] = 2
        self.assertEqual(self.step(files), expected)
        self.assertEqual(self.step({'workers.ts': None}),
                         Counter({('use(1)', 'calls', 'Port.send(0)'): 2}))

    def test_ts_wide_dispatch_respects_target_budget(self):
        """An over-budget target set leaves the static edge and emits no prefix."""
        workers = ['interface Port { send(): void; }', 'function use(p: Port) { p.send(); }']
        workers += [f'class Worker{i} implements Port {{ send() {{}} }}' for i in range(65)]
        pairs = self.step({'app.ts': '\n'.join(workers)})
        relevant = Counter({edge: count for edge, count in pairs.items() if edge[0] == 'use(1)'})
        self.assertEqual(relevant, Counter({('use(1)', 'calls', 'Port.send(0)'): 1}))

    def test_ts_fields_and_results(self):
        """Inherited fields, parameter properties, inferred returns and chained results."""
        pairs = self.step({'service.ts': """
            class Item { run() {} }
            class Base { protected count: number = 0; build() { return new Item(); } }
            class Child extends Base {
                constructor(private readonly item: Item) { super(); }
                work() {
                    this.count += 1;
                    this.item.run();
                    this.build().run();
                    const local = this.build(); local.run();
                    const label = "OBJECT_MARKER";
                    /* this.OBJECT_MARKER.run(); */
                }
            }
            function make(): Item { return new Item(); }
            function start() { make().run(); }
        """})
        self.assertEqual(pairs, {
            ('Child', 'inherits', 'Base'): 1,
            ('Child.work(0)', 'reads_field', 'Base.count'): 1,
            ('Child.work(0)', 'writes_field', 'Base.count'): 1,
            ('Child.work(0)', 'reads_field', 'Child.item'): 1,
            ('Child.work(0)', 'calls', 'Item.run(0)'): 3,
            ('Child.work(0)', 'calls', 'Base.build(0)'): 2,
            ('start(0)', 'calls', 'make(0)'): 1,
            ('start(0)', 'calls', 'Item.run(0)'): 1,
        })

    def test_java_inherited(self):
        """Preserve declared targets and add concrete overrides without repeating calls."""
        pairs = self.step({
            'Port.java': 'package api; public interface Port { void run(); }',
            'Engine.java': """package api;
                public class Engine implements Port { public void run() {} }""",
            'Base.java': """package app;
                import api.Port;
                public class Base {
                    protected Port port;
                    protected Port get() { return port; }
                }""",
            'Caller.java': """package app;
                import api.Port;
                class Caller extends Base {
                    void process(Port value) {
                        this.port = value;
                        port.run();
                        get().run();
                        var copy = get(); copy.run();
                        String s = "OBJECT_MARKER";
                    }
                }"""})
        self.assertEqual(pairs, {
            ('api.Engine', 'implements', 'api.Port'): 1,
            ('app.Caller', 'inherits', 'app.Base'): 1,
            ('app.Base.get(0)', 'reads_field', 'app.Base.port'): 1,
            ('app.Caller.process(1)', 'writes_field', 'app.Base.port'): 1,
            ('app.Caller.process(1)', 'reads_field', 'app.Base.port'): 1,
            ('app.Caller.process(1)', 'calls', 'app.Base.get(0)'): 2,
            ('app.Caller.process(1)', 'calls', 'api.Port.run(0)'): 3,
            ('app.Caller.process(1)', 'dispatches_to', 'api.Engine.run(0)'): 3,
        })
        self.assertFalse(self.unresolved)

    def test_java_shadowing(self):
        """Compound updates have two effects. A local shadow has neither."""
        pairs = self.step({'Counter.java': """class Counter {
            int count;
            void change(int count) {
                count++;
                this.count = count;
                ++this.count;
                if (this.count == count) { this.count += 1; }
            }
        }"""})
        self.assertEqual(pairs, {
            ('Counter.change(1)', 'reads_field', 'Counter.count'): 3,
            ('Counter.change(1)', 'writes_field', 'Counter.count'): 3,
        })

    def test_alias(self):
        """Alias expansion follows settings frames, including through a barrel export."""
        config = '{"compilerOptions":{"paths":{"@core/*":["src/*"]}}}'
        files = {'tsconfig.json': config, 'src/api.ts': 'export interface Port { run(): void; }',
                 'src/barrel.ts': "export { Port as API } from './api';",
                 'app.ts': """import type { API } from '@core/barrel';
                     class Worker implements API { run() {} }
                     function go(x: API) { x.run(); }"""}
        path = self.session.root/'alias'
        stream.invoke(stream.BINARY, 'stream', path, '--semantic', '--index',
                      data=b''.join(stream.frames(files)))
        graph = stream.invoke(stream.BINARY, 'export', path)
        names = {n['id']: n['signature'] for n in graph['nodes']}
        edges = {(names[e['source']], e['relation'], names[e['target']]) for e in graph['links']}
        self.assertIn(('Worker', 'implements', 'Port'), edges)
        self.assertIn(('go(1)', 'calls', 'Port.run(0)'), edges)
        self.assertIn(('go(1)', 'dispatches_to', 'Worker.run(0)'), edges)
        self.assertIn(('app.ts', 'imports', 'src/barrel.ts'), edges)

    def test_anonymous_class(self):
        """An anonymous class owns its own this. Bare Java fields may be static."""
        pairs = self.step({'A.java': """class A {
                int mark;
                static int shared;
                void go() {
                    this.mark = 1;
                    shared++;
                    Runnable r = new Runnable() {
                        int mark;
                        public void run() { this.mark = 2; }
                    };
                }
            }"""})
        self.assertEqual(pairs, {('A.go(0)', 'writes_field', 'A.mark'): 1,
                                 ('A.go(0)', 'writes_field', 'A.shared'): 1,
                                 ('A.go(0)', 'reads_field', 'A.shared'): 1})

    def test_identity_conflicts(self):
        """Identical spellings do not cross packages. Duplicate modules block propagation."""
        api = 'export interface Port { send(): void; }'
        pairs = self.step({
            'p/Api.java': 'package p; public interface Api { void send(); }',
            'q/Api.java': 'package q; public interface Api { void send(); }',
            'p/Worker.java': 'package p; public class Worker implements Api { public void send() {} }',
            'q/Worker.java': 'package q; public class Worker implements Api { public void send() {} }',
            'Main.java': 'import p.Api; class Main { void go(Api api) { api.send(); } }',
            'api.ts': api, 'api.tsx': api,
            'app.ts': "import { Port } from './api'; function use(x: Port) { x.send(); }"})
        self.assertEqual(pairs, {('Main.go(1)', 'calls', 'p.Api.send(0)'): 1,
                                 ('Main.go(1)', 'dispatches_to', 'p.Worker.send(0)'): 1,
                                 ('p.Worker', 'implements', 'p.Api'): 1,
                                 ('q.Worker', 'implements', 'q.Api'): 1})
        self.assertIn(('use(1)', 'send'), self.unresolved)
        pairs[('use(1)', 'calls', 'Port.send(0)')] += 1
        self.assertEqual(self.step({'api.tsx': None}), pairs)
        self.assertNotIn(('use(1)', 'send'), self.unresolved)

    def test_nested_function(self):
        """A typed inner declaration cannot create a call site on the enclosing method."""
        pairs = self.step({'scope.ts': """interface Sink { send(): void; }
            function visit(sink: Sink) {
                function nested(): void { sink.send(); }
                sink.send();
            }"""})
        self.assertEqual(pairs, {('visit(1)', 'calls', 'Sink.send(0)'): 1})

    def test_protected(self):
        """Outside the declaring package a general Base variable grants no protected access."""
        pairs = self.step({'p/Base.java': """package p; public class Base {
                protected int size;
                protected void reset() {}
            }""", 'q/Child.java': """package q; import p.Base; class Child extends Base {
                void go(Base other) { other.reset(); other.size = 3; this.size = 1; reset(); }
            }"""})
        self.assertEqual(pairs, {('q.Child', 'inherits', 'p.Base'): 1,
                                 ('q.Child.go(1)', 'calls', 'p.Base.reset(0)'): 1,
                                 ('q.Child.go(1)', 'writes_field', 'p.Base.size'): 1})

    def test_conflicts(self):
        """Cycles, uncertain return types, private methods and overloads cannot win by order."""
        pairs = self.step({
            'bad.ts': """class A extends B {} class B extends A {}
                class Service { run() {} }
                function uncertain(ok: boolean) {
                    if (ok) return new Service();
                    return null;
                }
                function tryIt() { uncertain(false).run(); }""",
            'Bad.java': """class Private {
                    private void secret() {}
                    void send(String s) {} void send(int n) {}
                }
                class Caller extends Private {
                    void go() { secret(); send(5); }
                }"""})
        self.assertEqual(pairs, {('tryIt(0)', 'calls', 'uncertain(1)'): 1,
                                 ('Caller', 'inherits', 'Private'): 1})
        self.assertIn(('Caller.go(0)', 'send'), self.unresolved)
        self.assertIn(('Caller.go(0)', 'secret'), self.unresolved)


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
