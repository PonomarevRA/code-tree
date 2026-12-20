"""Compiler idioms in C++ lexical scopes and direct calls on temporaries."""
import sys
import unittest

import cpp_dispatch
import stream


class Compiler(unittest.TestCase):
    """Compare stream updates against reversed, independent cold builds."""
    setUp = cpp_dispatch.CppDispatch.setUp
    step = cpp_dispatch.CppDispatch.step
    graph = cpp_dispatch.CppDispatch.graph
    edges = cpp_dispatch.CppDispatch.edges

    def test_namespace_after_macros(self):
        """An unexpanded flag macro cannot own calls inside the parser namespace."""
        self.step({'parser.cpp': 'FLAG(Limit, 1)\nOPTION(Debug)\nnamespace lang {\n'
                                 'void parseBlock() {} void parse(){ parseBlock(); } }'})
        nodes, _ = self.graph()
        names = {n['name'] for n in nodes.values()}
        self.assertTrue(names.isdisjoint({'FLAG', 'OPTION'}))
        self.assertEqual(self.edges('calls'), {('lang.parse(0)', 'lang.parseBlock(0)'): 1})

    def test_temporary(self):
        """Use only the first selector, and rebind after header and body changes."""
        source = ('namespace lang { namespace { void run(){ '
                  'path::Builder(1).tail().tail(); ::lang::path::Builder{}.tail(); }} }')
        header = 'namespace lang::path { struct Builder { void tail(); }; }'
        body = 'namespace lang::path { void Builder::tail() {} }'
        self.step({'use.cpp': source, 'impl.cpp': body})
        self.assertFalse(self.edges('calls'))
        self.step({'api.hpp': header})
        expected = {('lang.run(0)', 'lang.path.Builder.tail(0)'): 2}
        self.assertEqual(self.edges('calls'), expected)
        self.step({'impl.cpp': None})
        self.assertFalse(self.edges('calls'))
        self.step({'impl.cpp': body})
        self.assertEqual(self.edges('calls'), expected)
        self.step({'copy.hpp': header})
        self.assertFalse(self.edges('calls'))
        self.step({'copy.hpp': None})
        self.assertEqual(self.edges('calls'), expected)
        self.step({'api.hpp': None})
        self.assertFalse(self.edges('calls'))

    def test_shadowed_and_ambiguous(self):
        """Reject parameter/local factories, equal arities and unknown receivers."""
        self.step({'printer.cpp': 'struct Printer { void print(int){} void print(float){} void run(){} };'
                                  'void test(auto Printer){ Printer().run(); }'
                                  'void local(){ auto Printer=make; Printer().run(); }'
                                  'void use(){ Printer().print(1); obj.Printer().run(); '
                                  'ptr->Printer().run(); factory().run(); Printer()->run(); }'})
        self.assertFalse(self.edges('calls'))

    def test_factory(self):
        """A hidden type cannot supply the return type of its namesake factory."""
        self.step({'x.cpp': 'struct Printer { void run(){} }; struct Other { void run(){} }; '
                            'Other Printer(){ return {}; } void call(){ Printer().run(); }'})
        self.assertEqual(self.edges('calls'), {('call(0)', 'Printer(0)'): 1})
        self.step({'x.cpp': 'namespace lang { struct Printer { void run(){} }; '
                            'void call(){ Printer().run(); } }'})
        self.assertEqual(self.edges('calls'), {('lang.call(0)', 'lang.Printer.run(0)'): 1})
        self.step({'y.cpp': 'namespace lang { Other Printer(){ return {}; } }'})
        self.assertEqual(self.edges('calls'), {('lang.call(0)', 'lang.Printer(0)'): 1})

    def test_header_helper(self):
        """Only absent unqualified names can use an included global helper."""
        self.step({'use.cpp': '#include "bytes.h"\nnamespace lib::ir { '
                              'void emit(){ write(1); other::write(1); } }'})
        nodes, _ = self.graph()
        self.assertEqual([u['reason'] for n in nodes.values() for u in n.get('unresolved', [])],
                         ['unresolved', 'unresolved'])
        self.step({'bytes.h': 'inline void write(int n) {}'})
        self.assertEqual(self.edges('calls'), {('lib.ir.emit(0)', 'write(1)'): 1})
        self.step({'ops.cpp': 'namespace lib { void write(int n) {} }'})
        self.assertEqual(self.edges('calls'), {('lib.ir.emit(0)', 'lib.write(1)'): 1})
        self.step({'ops.cpp': 'namespace lib { void write() {} }'})
        self.assertFalse(self.edges('calls'))
        self.step({'ops.cpp': 'namespace lib { void write(int n) {} void write(float n) {} }'})
        self.assertFalse(self.edges('calls'))
        self.step({'ops.cpp': None, 'bytes.h': None})
        self.assertFalse(self.edges('calls'))

    def test_exact_type(self):
        """A temporary is a value and cannot dispatch to a derived override."""
        self.step({'passes.cpp': 'namespace lang { struct Pass { virtual void scan(){} };'
                                 'struct Check:Pass { void scan() override {} };'
                                 'void apply(){ Pass{}.scan(); Check().scan(); } }'})
        self.assertEqual(self.edges('calls'), {('lang.apply(0)', 'lang.Pass.scan(0)'): 1,
                                              ('lang.apply(0)', 'lang.Check.scan(0)'): 1})
        self.assertFalse(self.edges('dispatches_to'))


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
