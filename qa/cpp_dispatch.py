"""Check C++ direct and speculative edges in snapshots and reversed stream order."""
from collections import Counter
import sys
import unittest

import stream


class CppDispatch(unittest.TestCase):
    """Require byte-identical cold and incremental graphs after each edit."""
    step = stream.Streaming.step

    def setUp(self):
        """Use indexed semantic facts and no filesystem context."""
        stream.Streaming.setUp(self)
        self.flags = ['--incremental', '--segmented', '--semantic']

    def graph(self):
        """Reject duplicate source coordinates even with structural facts enabled."""
        data = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertFalse(any(p['errors'] for p in data['metadata']['providers'].values()))
        nodes = {n['id']: n for n in data['nodes']}
        self.assertEqual(len(nodes), len(data['nodes']))
        return nodes, data['links']

    def edges(self, relation):
        """Preserve multiplicity and both endpoint signatures."""
        nodes, links = self.graph()
        return Counter((nodes[e['source']]['signature'], nodes[e['target']]['signature'])
                       for e in links if e['relation'] == relation)

    def test_virtual(self):
        """Only indirect receivers dispatch. Value calls and qualified calls stay direct."""
        self.step({'api.hpp': 'class Base { public: virtual void run() {} void save() {} };',
                   'types.cpp': 'class Child final : public Base { public: void run() override {} '
                                'void save() {} void go(){ Base::run(); } };'
                                'struct Other { virtual void run() {} };',
                   'use.cpp': 'void test(Base* p, Base& r, Base value, Child* c){'
                              'p->run(); r.run(); value.run(); p->save(); c->run(); '
                              'auto x=value; x.run(); unknown.run(); p.run(); r->run(); }'})
        self.assertEqual(self.edges('inherits'), {('Child', 'Base'): 1})
        self.assertEqual(self.edges('calls'), {('Child.go(0)', 'Base.run(0)'): 1,
            ('test(4)', 'Base.run(0)'): 3, ('test(4)', 'Base.save(0)'): 1, ('test(4)', 'Child.run(0)'): 1})
        self.assertEqual(self.edges('dispatches_to'), {('test(4)', 'Child.run(0)'): 2})
        self.step({'api.hpp': 'class Base { public: void run() {} void save() {} };'})
        self.assertFalse(self.edges('dispatches_to'))
        self.step({'api.hpp': None})
        self.assertFalse(self.edges('inherits'))

    def test_qualified(self):
        """Retain the explicit receiver qualifier and reject invalid pointer syntax."""
        self.step({'x.cpp': 'namespace n {struct A {virtual void f(){}}; struct B:A {void f() override {}}; '
                            'void use(A* p, A& r){ A* q=p; A& x=r; p->A::f(); r.A::f(); q->f(); x.f(); '
                            'q.f(); x->f(); unknown.A::f(); r.B::f(); }}'})
        self.assertEqual(self.edges('calls'), {('n.use(2)', 'n.A.f(0)'): 4})
        self.assertEqual(self.edges('dispatches_to'), {('n.use(2)', 'n.B.f(0)'): 2})

    def test_overloads(self):
        """Do not guess between equal-arity declarations or hidden signatures."""
        self.step({'x.cpp': 'struct A { virtual void f(int) {} virtual void f(double) {} }; '
                            'struct B:A { void f(int) override {} }; '
                            'struct C:B { void f(int, int) {} }; '
                            'void use(A* a, C* c){ a->f(0); c->f(0); }'})
        self.assertFalse(self.edges('dispatches_to'))
        self.assertFalse(self.edges('calls'))

    def test_prototype(self):
        """A separately added implementation supersedes its prototype until deletion."""
        self.step({'api.hpp': 'namespace n { struct A { virtual void f(int) const = 0; }; '
                              'struct B : A { void f(int value) const override; }; }',
                   'use.cpp': 'void invoke(const n::A& arg) { arg.f(1); }'})
        self.assertEqual(self.edges('calls'), {('invoke(1)', 'n.A.f(1)'): 1})
        for changes, path in (({'impl.cpp': 'void n::B::f(int value) const {}'}, 'impl.cpp'),
                              ({'impl.cpp': None}, 'api.hpp')):
            self.step(changes)
            self.assertEqual(self.edges('dispatches_to'), {('invoke(1)', 'n.B.f(1)'): 1})
            nodes, links = self.graph()
            self.assertEqual([nodes[e['target']]['file'] for e in links
                              if e['relation'] == 'dispatches_to'], [path])

    def test_branches(self):
        """Narrow a virtual call to a subtree and reject incompatible overloads."""
        self.step({'types.hpp': 'struct A { virtual void f(int x) {} void g() {} }; '
                                'struct B:A {}; struct C:B {void f(int v) {g();}}; '
                                'struct D:C {void f(int) final {}}; '
                                'struct X:A {void f(int) {}}; '
                                'struct Y:B {void f(double) {}}; struct Z:B {void f(int) const {}};',
                   'use.cpp': 'void use(B& r, C* c){ r.f(1); c->f(1); c->g(); r.f(); }'})
        self.assertEqual(self.edges('calls'), {('use(2)', 'A.f(1)'): 1, ('use(2)', 'C.f(1)'): 1,
                                         ('C.f(1)', 'A.g(0)'): 1, ('use(2)', 'A.g(0)'): 1})
        self.assertEqual(self.edges('dispatches_to'), {('use(2)', 'C.f(1)'): 1, ('use(2)', 'D.f(1)'): 2})

    def test_hidden_prototype(self):
        """A prototype can hide a base overload even without a definition."""
        self.step({'x.cpp': 'struct A { virtual void f() {} }; struct B:A { virtual void f(int); }; '
                            'void use(B& b){ b.f(); }'})
        self.assertFalse(self.edges('calls'))

    def test_uncertain(self):
        """Incomplete and cyclic hierarchies must not create inferred edges."""
        self.step({'x.cpp': 'struct A:B {virtual void f(){}}; struct B:A {void f(){}}; '
                            'struct C:A, B {void f(){}}; void use(A* a){ a->f(); }'})
        self.assertFalse(self.edges('inherits'))
        self.assertFalse(self.edges('dispatches_to'))
        self.step({'x.cpp': 'struct A {virtual void f(){}}; struct B:A {void f(){}}; '
                            'void use(A* a){ a->f(); }', 'y.cpp': 'struct A {virtual void f(){}};'})
        self.assertFalse(self.edges('inherits'))
        self.assertFalse(self.edges('dispatches_to'))

    def test_structure(self):
        """The optional structure pass retains compatible unique coordinates."""
        self.flags.append('--structure')
        self.step({'x.cpp': 'struct A {virtual void f(){}}; struct B:A {void f() override { if(ok) g(); }}; '
                            'void use(A* a){ a->f(); }'})
        self.assertEqual(self.edges('dispatches_to'), {('use(1)', 'B.f(0)'): 1})
        self.assertTrue(self.edges('contains'))

    def test_opt_in(self):
        """Ordinary lexical builds still publish only callable definitions."""
        self.flags.remove('--semantic')
        self.step({'x.cpp': 'struct A {virtual void f(){}}; struct B:A {void f() override {}}; '
                            'void use(A* a){ a->f(); }'})
        self.assertFalse(self.edges('inherits'))
        self.assertFalse(self.edges('dispatches_to'))
        self.assertEqual(self.edges('calls'), {('use(1)', 'A.f(0)'): 1})


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
