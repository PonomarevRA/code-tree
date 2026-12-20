"""C linkage and ambiguity regressions on the public stream interface."""
from pathlib import Path
import sys
import unittest
import stream


class Linkage(stream.Streaming):
    """Use the same delta checker as the public stream tests."""

    def test_cpp_namespaces(self):
        """Recover archive helpers without exporting unnamed namespaces."""
        self.step({'a.cpp': 'namespace ct::archive { namespace { void stamp(){} } }\n'
                            'namespace ct { void publish(){ archive::stamp(); } }',
                   'b.cpp': 'void outsider(){ ct::archive::stamp(); ct::archive::measure(); }',
                   'c.cpp': 'namespace ct::archive { namespace { void stamp(){} } '
                            'void measure(){ stamp(); } }'})
        g=stream.invoke(stream.BINARY,'export',self.snapshot)
        ids={n['id']:(n['file'],n['signature']) for n in g['nodes']}
        pairs=[(ids[e['source']],ids[e['target']]) for e in g['links']]
        self.assertCountEqual(pairs,[
            (('a.cpp','ct.publish(0)'),('a.cpp','ct.archive.stamp(0)')),
            (('b.cpp','outsider(0)'),('c.cpp','ct.archive.measure(0)')),
            (('c.cpp','ct.archive.measure(0)'),('c.cpp','ct.archive.stamp(0)'))])
        self.assertEqual(self.step({'c.cpp':None})['snapshot']['edges'],1)

    def test_cpp_qualified(self):
        """Keep absolute calls, lexical classes and qualified definitions distinct."""
        self.step({'names.cpp': 'namespace A {int f(){return 0;}} '
                                'namespace B {struct A {static int f(){return 1;}}; '
                                'int relative(){return A::f();} int absolute(){return ::A::f();}} '
                                'namespace X::Y {void g();} void X::Y::g(){} '
                                'namespace Y {void g();} void run(){Y::g(); X::Y::g();}'})
        g=stream.invoke(stream.BINARY,'export',self.snapshot)
        ids={n['id']:n['signature'] for n in g['nodes']}
        self.assertCountEqual([(ids[e['source']],ids[e['target']]) for e in g['links']],[
            ('B.relative(0)','B.A.f(0)'),('B.absolute(0)','A.f(0)'),('run(0)','X.Y.g(0)')])

    def test_cpp_parent_lookup(self):
        """A closer declaration blocks an outer function even at the wrong arity."""
        self.step({'outer.cpp':'namespace A { void leaf(){} }',
                   'use.cpp':'namespace A::B { void run(){leaf();} }'})
        for change,target in [('namespace A::B { void leaf(int n){} }',None),
                              ('namespace A::B { void leaf(){} }','inner.cpp'),
                              (None,'outer.cpp')]:
            self.step({'inner.cpp':change})
            graph=stream.invoke(stream.BINARY,'export',self.snapshot)
            files={n['id']:n['file'] for n in graph['nodes']}
            self.assertEqual([files[e['target']] for e in graph['links']], [target] if target else [])

    def test_cpp_imports(self):
        """Observe scoped using directives, local declarations and competing imports."""
        self.step({'defs.cpp':'namespace A::store {void save(){} void read(){}}',
                   'use.cpp':'namespace A::engine {using namespace store; void run(){save();}} '
                             'namespace A { void run(){ {using store::read; read();} read(); } }',
                   'other.cpp':'using namespace A::store; using namespace B; void call(){save();}'})
        def calls():
            """Read resolved calls with their source file for each revision."""
            g=stream.invoke(stream.BINARY,'export',self.snapshot)
            nodes={n['id']:n for n in g['nodes']}
            return sorted((nodes[e['source']]['file'],nodes[e['target']]['name']) for e in g['links'])
        self.assertEqual(calls(),[('other.cpp','save'),('use.cpp','read'),('use.cpp','save')])
        self.step({'b.cpp':'namespace B {void save(){}}'})
        self.assertEqual(calls(),[('use.cpp','read'),('use.cpp','save')])
        self.step({'b.cpp':None})
        self.assertEqual(len(calls()),3)

    def test_cpp_template(self):
        """Class parameters must not hide function bodies in an unnamed namespace."""
        self.step({'cache.cpp':'namespace lib::cache { namespace { using io::flush; '
                               'template<class T> T decode(T x){return x;} } '
                               'int load(){flush(); return decode<int>(42);} }',
                   'io.cpp':'namespace lib::io {void flush(){}} '
                            'int foreign(){return lib::cache::decode<int>(1);}'})
        g=stream.invoke(stream.BINARY,'export',self.snapshot)
        ids={n['id']:n['signature'] for n in g['nodes']}
        self.assertCountEqual([(ids[e['source']],ids[e['target']]) for e in g['links']],[
            ('lib.cache.load(0)','lib.io.flush(0)'),('lib.cache.load(0)','lib.cache.decode(1)')])

    def test_c_linkage(self):
        """Rebinding must also notice a second definition and a change of linkage."""
        self.step({'use.c':'int run(void){return helper(1);}'})
        for src, expected in [('static int helper(int n){return n;}',0),
                              ('int helper(int n){return n;}',1)]:
            self.assertEqual(self.step({'a.c':src})['snapshot']['edges'], expected)
        self.assertEqual(self.step({'b.c':src})['snapshot']['edges'],0)
        self.assertEqual(self.step({'b.c':None})['snapshot']['edges'],1)

    def test_cpp_member(self):
        """Require qualification and avoid arbitrary receiver and overload guesses."""
        self.step({'a.cpp':'static void helper(){} void C::run(){helper(); X::f(); p.f();}'})
        first=self.step({'b.cpp':'void X::f(){}'})
        self.assertEqual(first['snapshot']['edges'],2)
        self.assertEqual(self.step({'c.cpp':'void X::f(){}'})['snapshot']['edges'],1)
        self.assertEqual(self.step({'b.cpp':None})['snapshot']['edges'],2)
        self.assertEqual(self.step({'c.cpp':None})['snapshot']['edges'],1)

    def test_cpp_local(self):
        """Respect the receiver lifetime and never resolve through a different expression."""
        source = ('void run(){ Engine item; item.read(); { auto item=other; item.read(); } '
                  'item.read(); other.item.read(); { Engine temp; temp.read(); } temp.read(); }')
        self.step({'use.cpp':source})
        change = self.step({'engine.cpp':'void Engine::read(){}'})
        self.assertEqual(change['snapshot']['edges'],3)
        self.assertEqual(self.step({'engine.cpp':None})['snapshot']['edges'],0)

    def test_splice(self):
        """A split comment opener must not publish its contents."""
        code = 'int go(){ /\\\n* BODY_MARKER(); *\\\n/ return 1;}'
        self.step({'s.c':code})
        snapshot = stream.invoke(stream.BINARY,'export',self.snapshot)
        self.assertEqual(snapshot['metadata']['providers']['native-c']['errors'],1)
        self.assertNotIn('BODY_MARKER',str(snapshot))

    def test_private(self):
        """Function pointers hide external names. A static prototype establishes linkage."""
        self.step({'a.c':'int cb(int x){return x;} static int mine(void); int mine(void){return 2;}',
                   'b.c':'int run(int (*cb)(int)){return cb(mine());}',
                   'a.cpp':'namespace a { static int priv(){return 2;} int ok(){return priv();} }',
                   'b.cpp':'void run(){a::priv();}'})
        graph=stream.invoke(stream.BINARY,'export',self.snapshot)
        self.assertEqual(len(graph['links']),1)
        self.assertTrue(graph['links'][0]['source'].startswith('a.cpp:'))

    def test_c_scope(self):
        """A struct return tag is not a nested scope. The callback hides a global function."""
        self.step({'x.c':'struct S *f(void){if (test()) return 0; return 0;}\n'
                         'static int test(void){return 1;}\n'
                         'int run(int test){return test();}',
                   'y.c':'int test(void){return 2;}'})
        g = stream.invoke(stream.BINARY,'export',self.snapshot)
        self.assertEqual([n['name'] for n in g['nodes']], ['f','test','run','test'])
        self.assertEqual(len(g['links']),1)
        self.assertEqual(g['links'][0]['target'],g['nodes'][1]['id'])


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv.pop(1)).resolve()
    # Only run this class's contract tests, not the inherited stream suite.
    tests = unittest.TestSuite(Linkage(name) for name in vars(Linkage) if name.startswith('test_'))
    sys.exit(not unittest.TextTestRunner().run(tests).wasSuccessful())
