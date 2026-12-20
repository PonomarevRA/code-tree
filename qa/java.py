"""Native Java candidate checks with byte-for-byte replay of incremental revisions."""
import sys
import unittest
from pathlib import Path
from collections import Counter

import stream
from cache_check import rows

stream.BINARY = Path(sys.argv.pop(1)).resolve()


class Java(unittest.TestCase):
    """Share the stream contract harness without rerunning its independent cases."""
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Return the verified graph and count repeated physical edges separately."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        nodes = {n['id']: n for n in graph['nodes']}
        pairs = Counter((nodes[e['source']]['name'], nodes[e['target']]['file'],
                         nodes[e['target']]['name']) for e in graph['links'])
        return graph, pairs

    def test_packages(self):
        """A later explicit import wins over same-named classes in other packages."""
        self.step({'a/Main.java': '''package a;
            import api.Utils;
            import static api.Utils.save;
            class Main { void go() { save(2); Utils.save(4); api.Utils.save(6); } }''',
                   'a/Utils.java': 'package a; public class Utils { public static void save(int n){} }'})
        self.assertFalse(self.graph()[1])
        public = 'package api; public class Utils { public static void save(int n){} }'
        changed = self.step({'lib/Utils.java': public})
        self.assertEqual(changed['rebound'], 2)
        self.assertEqual(self.graph()[1], {('go', 'lib/Utils.java', 'save'): 3})
        self.step({'lib/Utils.java': public.replace('public static', 'static')})
        self.assertFalse(self.graph()[1])
        self.step({'lib/Utils.java': public})
        self.step({'alt/Utils.java': public})
        self.assertFalse(self.graph()[1])
        self.step({'alt/Utils.java': None})
        self.assertEqual(self.graph()[1], {('go', 'lib/Utils.java', 'save'): 3})
        self.step({'lib/Utils.java': None})

    def test_typed_receivers(self):
        """Resolve fields, nested shadowing, parameterized receivers and new expressions."""
        self.step({'A.java': '''package kafka;
            class A {
                void run(final B<Long> b) {
                    b.call(); field.call();
                    { Other field = null; field.call(); this.field.call(); }
                    field.call();
                    B<String> local = b; local.call();
                    var derived = new B<>(); derived.call();
                    new B().call();
                }
                private B<String> field;
            }''',
                   'B.java': 'package kafka; class B<T> { B() {} void call() {} }',
                   'Other.java': 'package kafka; class Other { void call() {} }'})
        self.assertEqual(self.graph()[1], {('run', 'B.java', 'call'): 7,
                                           ('run', 'Other.java', 'call'): 1,
                                           ('run', 'B.java', 'B'): 2})

    def test_visibility_and_mode(self):
        """Reject wrong receiver modes, hidden targets, shadowed classes and chained values."""
        self.step({'A.java': '''package p;
            class A {
                void run(B x) {
                    B.instance(); x.hidden(); unknown.instance(); get().instance();
                    x.staticMethod(); x.instance(); B.staticMethod();
                }
                void shadow(Object B) { B.staticMethod(); }
            }''',
                   'B.java': '''package p;
                       class B { private void hidden() {} void instance() {} static void staticMethod() {} }'''})
        self.assertEqual(self.graph()[1], {('run', 'B.java', 'instance'): 1,
                                           ('run', 'B.java', 'staticMethod'): 1})

    def test_interface_and_arity(self):
        """The declared API is the target. Do not guess among same-arity overloads."""
        self.step({'Api.java': '''package p;
            public interface Api {
                void send(String a);
                void send(long a);
                void send(String a, String b);
                void collect(String... values);
            }''',
                   'App.java': '''package q; import p.Api;
            class App {
                void run(Api api) {
                    api.send("MARKER_4a8f"); api.send("a","b"); api.collect(); api.collect("c","d");
                    /* MARKER_4a8f() */ String v = "MARKER_4a8f()";
                }
            }'''})
        graph, pairs = self.graph()
        self.assertEqual(pairs, {('run', 'Api.java', 'send'): 1, ('run', 'Api.java', 'collect'): 2})
        caller = next(n for n in graph['nodes'] if n['name'] == 'run')
        self.assertEqual([u['reason'] for u in caller['unresolved']], ['ambiguous'])
        self.assertNotIn('MARKER_4a8f', str(graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'MARKER_4a8f', row)

    def test_nested_receivers(self):
        """Qualified constructors retain the type while anonymous bodies use a separate caller."""
        self.step({'A.java': """package a; import p.Lib;
            class A {
                void go() {
                    new p.Lib<Integer>().run();
                    new Lib<>() { @Override public void run(){ hidden(); } };
                }
                void hidden() {}
            }""",
                   'Lib.java': """package p;
                       public class Lib<T> { public Lib() {} public void run() {} }"""})
        self.assertEqual(self.graph()[1], {('go', 'Lib.java', 'Lib'): 2, ('go', 'Lib.java', 'run'): 1})

    def test_delegation(self):
        """Explicit this and super constructors respect arity and subclass visibility."""
        child = """package app;
            import api.Parent;
            public class Child<T extends Runnable> extends Parent<T> {
                Child() { this(1); }
                Child(int n) { super(n); }
                void run(Parent<T> other) { super.save(); other.save(); super.hidden(); }
            }"""
        parent = """package api;
            public class Parent<T> {
                protected Parent(int n) {}
                protected void save() {}
                private void hidden() {}
            }"""
        self.step({'Child.java': child})
        own = {('Child','Child.java','Child'): 1}
        self.assertEqual(self.graph()[1], own)
        self.step({'Parent.java':parent})
        self.assertEqual(self.graph()[1], {**own, ('Child','Parent.java','Parent'):1,
                                          ('run','Parent.java','save'):1})
        self.step({'Parent.java':parent.replace('protected','private')})
        self.assertEqual(self.graph()[1], own)
        self.step({'Parent.java':parent.replace('protected','public')})
        self.assertEqual(self.graph()[1], {**own, ('Child','Parent.java','Parent'):1,
                                          ('run','Parent.java','save'):2})
        self.step({'Parent.java':None})
        self.assertEqual(self.graph()[1], own)

    def test_super_same_package(self):
        """Package access works only on the named direct parent and at a valid arity."""
        self.step({'Child.java': """package p;
            class Child extends Base {
                Child() { super(); }
                void run() { super.call(); super.call(1); super.unknown(); }
            }""",
                   'Base.java': 'package p; class Base { Base(){} void call(){} }',
                   'Unrelated.java': 'package p; class Unrelated { void unknown(){} }'})
        self.assertEqual(self.graph()[1], {('Child','Base.java','Base'):1, ('run','Base.java','call'):1})

    def test_static_shadowing(self):
        """Local methods hide imported static names. Conflicting imports stay unresolved."""
        self.step({'A.java': '''package a; import static b.Util.run;
            class A { void run() {} void local() { run(); } }''',
                   'C.java': '''package a; import static b.Util.run; import static c.Util.run;
            class C { void other() { run(); } }''',
                   'Util.java': 'package b; public class Util { public static void run() {} }'})
        self.assertEqual(self.graph()[1], {('local', 'A.java', 'run'): 1})


if __name__ == '__main__':
    unittest.main()
