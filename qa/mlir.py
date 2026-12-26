"""Check explicit MLIR symbols, nested regions and branch targets through CTSTREAM1."""
import json
import sys
import unittest

import stream
from cache_check import rows
from template_ir import edges


class Mlir(unittest.TestCase):
    step = stream.Streaming.step
    setUp = stream.Streaming.setUp

    def graph(self, errors=0):
        """Do not mistake a failed parse or another provider for a passing negative test."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(graph['metadata']['providers'],
                         {'native-mlir': {'files': len(self.files), 'errors': errors}})
        self.assertNotIn('BODY_MARKER', json.dumps(graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'BODY_MARKER', row)
        return graph

    def test_canonical_and_lowered(self):
        """Match the assembly forms printed before and after lowering to LLVM."""
        self.flags = ['--semantic', '--incremental', '--segmented']
        source = """module {
  func.func @dec(%n: i32) -> i32 { return %n : i32 }
  func.func @run(%arg: i32) -> i32 attributes {test.note = "BODY_MARKER"} {
    cf.br ^bb1(%arg : i32)
  ^bb1(%i: i32): // 2 preds: ^bb0, ^bb1
    %x = call @dec(%i) : (i32) -> i32
    %z = arith.constant 0 : i32
    %c = arith.cmpi sgt, %x, %z : i32
    cf.cond_br %c, ^bb1(%x : i32), ^bb2
  ^bb2:
    return %x : i32
  }
}"""
        lowered = source.replace('func.func', 'llvm.func').replace('cf.', 'llvm.').replace('call @', 'llvm.call @')
        for body in (source, lowered, lowered.replace('@dec(', '@new(', 1)):
            self.step({'loop.mlir': body})
            graph = self.graph()
            calls = [(a['name'], b['name']) for a, b in edges(graph)]
            self.assertEqual(calls, [] if '@new' in body else [('run', 'dec')])
            self.assertCountEqual([(a['name'], b['name']) for a, b in edges(graph, 'jumps_to')],
                                  [('run', 'bb1'), ('bb1', 'bb1'), ('bb1', 'bb2')])
            self.assertEqual([(a['name'], b['name']) for a, b in edges(graph, 'may_repeat')],
                             [('bb1', 'bb1')])

    def test_scopes(self):
        """A private callee, a declaration and a quoted name belong to distinct scopes."""
        self.step({'a.mlir': """module @one {
  func.func private @extern()
  func.func @"two words"() { return }
  func.func @caller() {
    func.call @"two words"() : () -> ()
    func.call @extern() : () -> ()
    func.call_indirect %f() : () -> ()
    // call @caller() : () -> ()
    "demo.log"() {text = "call @caller() BODY_MARKER"} : () -> ()
    return
  }
}
module @two {
  func.func private @extern() { return }
  func.func @caller() { func.call @extern() : () -> () return }
}""", 'b.mlir': 'func.func @extern() { return }'})
        graph = self.graph()
        self.assertCountEqual([(a['line'], b['line']) for a, b in edges(graph)], [(4, 3), (15, 14)])
        self.assertEqual([n['line'] for n in graph['nodes'] if n['kind'] == 'declaration'], [2])

    def test_regions_and_gpu(self):
        """Qualified kernel launches and branches stay within their symbol table and region."""
        self.step({'gpu.mlir': """module {
  gpu.module @kernels {
    gpu.func @sum() kernel { gpu.return }
  }
  func.func @host() {
    gpu.launch_func @kernels::@sum blocks in (%a, %a, %a) threads in (%b, %b, %b)
    scf.if %cond { cf.br ^other }
    cf.br ^other
  ^other:
    return
  }
}"""})
        graph = self.graph()
        self.assertEqual([(a['name'], b['name']) for a, b in edges(graph)], [('host', 'sum')])
        self.assertEqual(len(edges(graph, 'jumps_to')), 1)

    def test_declaration_before_region(self):
        """A global initializer or a quoted operation cannot supply a function body."""
        self.step({'extern.mlir': """module {
  llvm.func @external() -> i32
  llvm.mlir.global internal @g() : i32 {
    %c = llvm.mlir.constant(0 : i32) : i32
    llvm.return %c : i32
  }
  llvm.func @caller() -> i32 {
    %r = llvm.call @external() : () -> i32
    llvm.return %r : i32
  }
}""", 'other.mlir': '''func.func private @external()
"test.operation"() {key = 2 : i32} : () -> ()
func.func @id(%x: tensor<2x4xi32>) -> tensor<2x4xi32> { return %x : tensor<2x4xi32> }'''})
        graph = self.graph()
        self.assertFalse(edges(graph))
        self.assertCountEqual([n['kind'] for n in graph['nodes'] if n['name'] == 'external'],
                              ['declaration', 'declaration'])
        self.assertCountEqual([n['name'] for n in graph['nodes'] if n['kind'] == 'function'],
                              ['caller', 'id'])

    def test_invoke(self):
        """Preserve both outcomes of an exception-aware call."""
        self.step({'exceptions.mlir': """module {
  llvm.func @risky() { llvm.return }
  llvm.func @personality(...) -> i32
  llvm.func @caller() attributes {personality = @personality} {
    llvm.invoke @risky() to ^ok unwind ^bad : () -> ()
  ^ok:
    llvm.return
  ^bad:
    %ex = llvm.landingpad cleanup : !llvm.struct<(ptr, i32)>
    llvm.resume %ex : !llvm.struct<(ptr, i32)>
  }
}"""})
        graph = self.graph()
        self.assertEqual([(a['name'], b['name']) for a, b in edges(graph)], [('caller', 'risky')])
        self.assertCountEqual([b['name'] for a, b in edges(graph, 'jumps_to')], ['ok', 'bad'])

    def test_malformed(self):
        """Reject unbalanced groups and strings without exposing preceding definitions."""
        for bad in ('{', '[}', '"BODY_MARKER', '{' * 70 + '}' * 70):
            self.step({'bad.mlir': 'func.func @prefix() { return }\nfunc.func @bad() {' + bad + '}'})
            graph = self.graph(errors=1)
            self.assertFalse([n for n in graph['nodes'] if n['kind'] == 'function'])


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
