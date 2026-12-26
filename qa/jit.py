"""Exercise CoreCLR method boundaries and control transfers through the public CLI."""
import json
import sys
import unittest

import stream
from cache_check import rows
from template_ir import edges


CALLER = """; Assembly listing for method App:Main():int (FullOpts)
G_M000_IG01:  ;; offset=0x0
    call [App:Leaf(int):int]
    call [rax+0x20]
    call CORINFO_HELP_NEWFAST
    blr x1 ; App:Leaf(int):int
    ; call BODY_MARKER
    ret
; Total bytes of code 24
    call [App:Leaf(int):int]
"""
LEAF = """; Assembly listing for method App:Leaf(int):int (Tier0)
G_M000_IG01:
    ret
"""


class Jit(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Use the persistent binding index and a clean reversed build on every edit."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--incremental', '--segmented']

    def graph(self):
        """Check provider selection, errors and source-free facts as well as edges."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(graph['metadata']['providers'],
                         {'native-jit': {'files': len(self.files), 'errors': 0}})
        self.assertNotIn('BODY_MARKER', json.dumps(graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'BODY_MARKER', row)
        return graph

    def test_overloads_and_tiers(self):
        """Only an exact, unambiguous overload is callable, even across snapshots."""
        self.step({'caller.jit.asm': CALLER, 'lib.dasm': LEAF.replace('(int)', '(long)')})
        self.assertFalse(edges(self.graph()))
        self.step({'target.jit': LEAF})
        self.assertEqual([(a['name'], b['signature']) for a, b in edges(self.graph())],
                         [('App:Main():int', 'App:Leaf(int):int (Tier0)')])
        self.step({'target.jit': LEAF + LEAF.replace('Tier0', 'Tier1-OSR')})
        graph = self.graph()
        self.assertFalse(edges(graph))
        self.assertEqual(len([n for n in graph['nodes'] if n['name'] == 'App:Leaf(int):int']), 2)
        self.step({'target.jit': LEAF.replace('Tier0', 'MinOpts')})
        self.assertEqual(len(edges(self.graph())), 1)
        self.step({'target.jit': None})
        self.assertFalse(edges(self.graph()))

    def test_fallthrough(self):
        """A backward conditional branch that targets an exit is not a loop."""
        self.step({'probe.jitdisasm': """; Assembly listing for method App:Loop(int):int (Instrumented Tier0)
G_M000_IG01:
    b G_M000_IG03
G_M000_IG02:
    ret lr
G_M000_IG03:
    b.le G_M000_IG02
G_M000_IG04:
    cbnz w0, G_M000_IG03
    ret lr
; Total bytes of code 40
"""})
        graph = self.graph()
        self.assertEqual(len(edges(graph, 'contains')), 4)
        self.assertEqual(len(edges(graph, 'jumps_to')), 3)
        self.assertEqual([(a['line'], b['line']) for a, b in edges(graph, 'may_repeat')], [(6, 8)])

    def test_local_groups(self):
        """Repeated group IDs never leak into a subsequent method or a bare log."""
        self.step({'trace.jit.txt': """G_M000_IG10: call [App:Leaf(int):int]
; Assembly listing for method App:Main():int (Tier1)
G_M000_IG01:
    7500 jne SHORT G_M000_IG01
    jmp G_M000_IG02
; Assembly listing for method App:Other():int (FullOpts)
G_M000_IG02:
    bl App:Leaf(int):int
    b G_M000_IG01
""", 'leaf.jitasm': LEAF})
        graph = self.graph()
        self.assertEqual([(a['name'], b['name']) for a, b in edges(graph)],
                         [('App:Other():int', 'App:Leaf(int):int')])
        for relation in ('jumps_to', 'may_repeat'):
            self.assertEqual([(a['line'], b['line']) for a, b in edges(graph, relation)], [(3, 3)])

    def test_nested_types(self):
        """Keep CLR nested class names, instance markers and unresolved register calls distinct."""
        self.step({'nested.dasm': """; Assembly listing for method Probe:Main():int (FullOpts)
G_M000_IG01:
    blr x1
    call [rax+0x20]
    call [rax+Inner:Other(int):int:this]
; Assembly listing for method Probe+Inner:Leaf(int):int (FullOpts)
G_M000_IG01:
    call [Probe+Inner:Other(int):int:this]
; Assembly listing for method Probe+Inner:Other(int):int:this (FullOpts)
G_M000_IG01:
    ret lr
"""})
        graph = self.graph()
        self.assertEqual(len([n for n in graph['nodes'] if n['kind'] == 'jit_method']), 3)
        self.assertEqual([(a['name'], b['name']) for a, b in edges(graph)],
                         [('Probe+Inner:Leaf(int):int', 'Probe+Inner:Other(int):int:this')])
        self.assertFalse(any(n.get('unresolved') for n in graph['nodes']))

    def test_indirect_branch(self):
        """Do not turn a memory-indirect jump into a named local edge."""
        self.step({'branch.dasm': LEAF.replace('    ret', '    jmp [G_M000_IG01]')})
        self.assertFalse(edges(self.graph(), 'jumps_to'))

    def test_duplicate_group(self):
        """Reject ambiguous jumps and avoid learning targets from comments and raw addresses."""
        self.step({'bad.dasm': LEAF + 'G_M000_IG01:\n  jmp G_M000_IG01\n'
                   '  blr x5\n  call [0x1234] ; App:Leaf(int):int\n'})
        graph = self.graph()
        self.assertFalse(edges(graph))
        self.assertFalse(edges(graph, 'jumps_to'))
        self.assertFalse(any(n.get('unresolved') for n in graph['nodes']))


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
