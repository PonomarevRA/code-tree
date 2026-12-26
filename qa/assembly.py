"""Check native assembly control flow and symbol binding through the public CLI."""
import json
from itertools import product
import sys
import unittest

from cache_check import rows
import stream
from stream import invoke
from template_ir import edges


def pairs(graph, relation='calls'):
    """Keep every site, including repeated calls and self-loops."""
    return [(a['name'], b['name']) for a, b in edges(graph, relation)]


def expected_flow(code):
    """Walk the successors of each direct target without using the scanner's component algorithm."""
    successors = [[] for _ in code]
    branches = []
    for index, op in enumerate(code):
        if op.startswith('j'):
            target = int(op[-1])
            successors[index].append(target)
            branches.append((index, target))
        if (op == 'nop' or op.startswith('jne')) and index + 1 < len(code):
            successors[index].append(index + 1)
    for source, target in branches:
        yield 'jumps_to', source, target
        if target > source:
            continue
        visited = set()
        pending = [target]
        while pending:
            block = pending.pop()
            if block not in visited:
                visited.add(block)
                pending.extend(successors[block])
        if source in visited:
            yield 'may_repeat', target, source


class Assembly(unittest.TestCase):
    """Verify every update against a reversed fresh stream, including index bytes."""

    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self, changes, errors=0):
        """All fixtures are source-free even when a lexical failure discards a file."""
        self.step(changes)
        graph = invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(graph['metadata']['providers']['native-assembly']['errors'], errors)
        self.assertNotIn('BODY_MARKER', json.dumps(graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'BODY_MARKER', row)
        return graph

    def test_gas_numeric(self):
        """Match the nearest repeated number and distinguish a real loop from a jump into a return."""
        graph = self.graph({'unit.S': '''.section .text.test,"ax",@progbits
.type walk,@function
walk:
    jmp 1f
1:  jz 2f
    jne 1b
1:  ret
2:  jmp 1b
.size walk, .-walk
other:
    jmp 1b
    jmp 2f
'''})
        jumps = edges(graph, 'jumps_to')
        self.assertCountEqual([(a['line'], b['line']) for a, b in jumps], [(3, 5), (5, 8), (5, 5), (8, 7)])
        self.assertEqual([(a['line'], b['line']) for a, b in edges(graph, 'may_repeat')], [(5, 5)])
        self.assertCountEqual(pairs(graph, 'contains'), [('walk', '1'), ('walk', '1'), ('walk', '2')])
        self.assertFalse(pairs(graph))

    def test_small_graphs(self):
        """Enumerate 512 three-block functions and check both transfer directions and multiplicity."""
        options = ['ret', 'nop'] + [f'{op} .L{i}' for op in ('jmp', 'jne') for i in range(3)]
        source = []
        expected = []
        for index, code in enumerate(product(options, repeat=3)):
            name = f'fn{index}'
            source.extend([f'.type {name}, @function', f'{name}:'])
            source.extend(f'.L{i}: {op}' for i, op in enumerate(code))
            for relation, start, end in expected_flow(code):
                expected.append((relation, f'{name}::.L{start}', f'{name}::.L{end}'))
        graph = self.graph({'walk.s': '\n'.join(source)})
        actual = []
        for relation in ('jumps_to', 'may_repeat'):
            for start, end in edges(graph, relation):
                actual.append((relation, start['signature'], end['signature']))
        self.assertCountEqual(actual, expected)

    def test_arm_ownership(self):
        """CFI scopes, Mach-O block names and AArch64 immediate operands retain their original owner."""
        graph = self.graph({'main.s': '''.section __TEXT,__text,regular,pure_instructions
.globl _walk
_walk:
.cfi_startproc
    cbz w0, LBB0_2
header:
    tbz x1, #3, LBB0_2
LBB0_1:
    bl _leaf // a direct call
    b.ne header
LBB0_2: ret
.cfi_endproc
    bl _leaf
.section __TEXT,__const
_fake: bl _leaf
''', 'lib.S': '.globl _leaf\n_leaf: ret'})
        self.assertEqual(pairs(graph), [('_walk', '_leaf')])
        self.assertCountEqual(pairs(graph, 'jumps_to'), [
            ('_walk', 'LBB0_2'), ('header', 'LBB0_2'), ('LBB0_1', 'header')])
        self.assertEqual(pairs(graph, 'may_repeat'), [('header', 'LBB0_1')])
        self.assertCountEqual(pairs(graph, 'contains'), [
            ('_walk', 'LBB0_1'), ('_walk', 'header'), ('_walk', 'LBB0_2')])
        self.assertNotIn('_fake', {n['name'] for n in graph['nodes']})

    def test_riscv(self):
        """Only link-register jal instructions are calls. A zero link means a local jump."""
        graph = self.graph({'rv.s': '''work: ret
.type run,%function
run:
    beqz a0, .Lexit
.Lagain: jal ra, work
    jal x1, work
    jal work
    jalr ra, 0(t0)
    bne a0, a1, .Lagain
    jal x0, .Lexit
.Lexit: jal zero, work
'''})
        self.assertEqual(pairs(graph), [('run', 'work')]*3)
        self.assertCountEqual(pairs(graph, 'jumps_to'), [
            ('run', '.Lexit'), ('.Lagain', '.Lagain'), ('.Lagain', '.Lexit')])
        self.assertEqual(pairs(graph, 'may_repeat'), [('.Lagain', '.Lagain')])
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_nasm_and_masm(self):
        """Separate equal NASM locals, MASM named labels and repeated anonymous markers."""
        graph = self.graph({'x.nasm': '''section .text
global start, next
start:
.loop: call near leaf
    jnz short .loop
next: jmp .loop
.loop: call leaf
    ret
''', 'm.asm': '''.code
leaf PROC
    ret
leaf ENDP
walk PROC PRIVATE
    jz @F
@@: call NEAR PTR leaf
inside: loop @B
@@: jmp @B
walk ENDP
''', 'else.s': 'remote: bl walk'})
        self.assertCountEqual(pairs(graph), [('start', 'leaf'), ('next', 'leaf'), ('walk', 'leaf')])
        self.assertCountEqual([(a['file'], a['line'], b['line']) for a, b in edges(graph, 'jumps_to')], [
            ('x.nasm', 4, 4), ('x.nasm', 6, 7), ('m.asm', 5, 7), ('m.asm', 8, 7), ('m.asm', 9, 9)])
        self.assertCountEqual(pairs(graph, 'may_repeat'), [('.loop', '.loop'), ('@@', 'inside'), ('@@', '@@')])

    def test_comments_macros_data(self):
        """Do not interpret strings, comments, macros or a nested data section as instructions."""
        graph = self.graph({'main.asm': '''.text
leaf: ret
run:
    .ascii "/* BODY_MARKER */ call leaf"
    /* 🌲 */ call /* ok */ leaf@PLT # call leaf
    bl leaf /* comment starts
    call leaf
    */
    ; call leaf
    // call leaf
    @ call leaf
    .macro X
    call leaf
    .endm
    %macro X 0
    call leaf
    %endmacro
    X MACRO
    call leaf
    ENDM
    .pushsection .rodata
    fake: call leaf
    .popsection
    callq leaf
    .data
    data: call leaf
'''})
        self.assertCountEqual([n['name'] for n in graph['nodes']], ['run', 'leaf'])
        self.assertEqual(pairs(graph), [('run', 'leaf')]*3)
        self.assertEqual([(e['line'], e['column']) for e in graph['links']], [(5, 28), (6, 8), (24, 11)])

    def test_symbol_spelling_and_exit(self):
        """Typed code and data share a section. A zero-link indirect exit has no fallthrough."""
        graph = self.graph({'code.s': '''.type .Lhelper,@function
.Lhelper: ret
.size .Lhelper,.-.Lhelper
.type run,#function
run:
    call .Lhelper #42 /* a comment
    call _worker@8
    call imported wrt ..plt
    bl imported @comment
    jmp .Lstop
.Lstop: jalr zero, 0(ra)
.Lafter: j .Lstop
    jmp table
.type table,@object
table: .quad 7
    call imported
''', 'lib.s': '.globl imported\nimported: ret',
                            'library.masm': '_worker@8 PROC\n ret\n_worker@8 ENDP'})
        self.assertCountEqual(pairs(graph), [('run', '.Lhelper'), ('run', '_worker@8'),
                                            ('run', 'imported'), ('run', 'imported')])
        self.assertCountEqual(pairs(graph, 'jumps_to'), [('run', '.Lstop'), ('.Lafter', '.Lstop')])
        self.assertFalse(pairs(graph, 'may_repeat'))
        self.assertNotIn('table', {n['name'] for n in graph['nodes']})

    def test_no_indirect_or_ambiguous(self):
        """Keep indirect and malformed operands out of the resolver, including unresolved sites."""
        graph = self.graph({'reject.s': '''leaf: ret
run:
    call rax
    call R11D
    call *leaf(%rip)
    call [leaf]
    call qword ptr [leaf]
    call leaf+8
    call leaf-1
    call leaf@GOT
    call leaf@PLT+8
    call $123
    %call leaf
    callq 0x1234
    blr x9
    blx r3
    jalr ra, 0(t0)
    jal t0, leaf
    jmp *%rax
    jmp [leaf]
    br x8
    jz .Lnone
    jne .Ltwice
.Ltwice: ret
.Ltwice: ret
'''})
        self.assertEqual(graph['metadata']['unresolved'], 0)
        for relation in ('calls', 'jumps_to', 'may_repeat'):
            self.assertFalse(pairs(graph, relation))
        self.assertEqual(len(pairs(graph, 'contains')), 2)

    def test_lexical_failure(self):
        """An incomplete macro or block comment cannot publish partial bindings."""
        graph = self.graph({'a.s': 'start: call start\n .macro invalid',
                            'b.S': 'second: call second /* BODY_MARKER'}, errors=2)
        self.assertFalse(graph['nodes'])
        self.assertFalse(graph['links'])

    def test_symbol_named_like_directive(self):
        """A symbol spelling a MASM directive must not consume the rest of a GAS file."""
        graph = self.graph({'unit.S': '''.globl macro
macro: ret
proc: ret
segment: ret
run:
    call macro
    call proc
    call segment
'''})
        self.assertCountEqual(pairs(graph), [('run', name) for name in ('macro', 'proc', 'segment')])

    def test_gas_operands_named_like_masm_keywords(self):
        """MASM declarations must not swallow GAS memory operands or single-token push operands."""
        graph = self.graph({'ops.s': '''macro: ret
caller:
    leaq macro(%rip), %rax
    call macro
    ret
''', 'more.S': '''proc: ret
segment: ret
other:
    push proc
    push segment
    push macro
    call proc
    ret
'''})
        self.assertCountEqual(pairs(graph), [('caller', 'macro'), ('other', 'proc')])
        self.assertCountEqual([n['name'] for n in graph['nodes']], ['macro', 'caller', 'proc', 'segment', 'other'])

    def test_arm_attached_comments(self):
        """A comment cannot start a new routine. Preserve ELF types and decorated symbol uses."""
        graph = self.graph({'arm.s': '''leaf: bx lr
run:
    @note: bl leaf
    bl leaf
    bx lr
''', 'other.S': '''.type .Lrun, @function
.Lrun: @note: bl @fast@8
    call @fast@8
    ret
''', 'attrs.masm': '@fast@8 PROC\n ret\n@fast@8 ENDP'})
        self.assertCountEqual(pairs(graph), [('run', 'leaf'), ('.Lrun', '@fast@8')])
        self.assertCountEqual([n['name'] for n in graph['nodes']], ['leaf', 'run', '.Lrun', '@fast@8'])

    def test_arm_authenticated_returns(self):
        """Neither AArch64 authenticated return can fall through into a back branch."""
        graph = self.graph({'a.s': 'foo:\n.L1: retab\n.L2: b .L1',
                            'b.S': 'bar:\n.L1: retaa\n.L2: b .L1'})
        self.assertEqual(pairs(graph, 'jumps_to'), [('.L2', '.L1')]*2)
        self.assertFalse(pairs(graph, 'may_repeat'))

    def test_rebind(self):
        """Local shadowing, missing exports and duplicates agree with clean semantic builds."""
        self.flags = ['--semantic', '--infer']
        source = 'run: jmp .loop\n.loop: call leaf\n jne .loop'
        library = '.globl leaf\nleaf: ret'
        graph = self.graph({'b.s': source, 'c.s': library})
        self.assertEqual(pairs(graph), [('run', 'leaf')])
        self.assertFalse(pairs(self.graph({'a.s': library})))
        graph = self.graph({'b.s': source+'\nleaf: ret'})
        self.assertEqual([target['file'] for _, target in edges(graph)], ['b.s'])
        graph = self.graph({'a.s': None, 'b.s': source.replace('jne .loop', 'ret')})
        self.assertEqual([target['file'] for _, target in edges(graph)], ['c.s'])
        self.assertFalse(pairs(graph, 'may_repeat'))
        self.assertFalse(pairs(self.graph({'c.s': 'leaf: ret'})))
        self.assertEqual(pairs(self.graph({'c.s': library})), [('run', 'leaf')])


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
