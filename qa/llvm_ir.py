"""Check LLVM module binding and explicit control flow through the public CLI."""
import json
import sys
import unittest

import stream
from cache_check import rows
from template_ir import edges


def pairs(graph, relation):
    """Include block owners so identical labels in two functions cannot mask a mismatch."""
    return [(a['signature'], b['signature']) for a, b in edges(graph, relation)]


class Llvm(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Reject silent parse failures even when the test expects zero edges."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(graph['metadata']['providers'],
                         {'native-llvm': {'files': len(self.files), 'errors': 0}})
        return graph

    def test_declarations(self):
        """Add, duplicate and remove real definitions, preserving the caller's dependency keys."""
        self.flags = ['--incremental', '--semantic', '--segmented']
        self.step({'caller.ll': '''declare void @leaf()
@value = external global i32
define void @entry() {
  %r = load i32, ptr @value
  call void @leaf()
  ret void
}'''})
        graph = self.graph()
        self.assertCountEqual([n['name'] for n in graph['nodes'] if n['kind'] == 'declaration'],
                              ['leaf', 'value'])
        self.assertFalse(edges(graph))
        self.assertFalse(edges(graph, 'uses'))
        definitions = 'define void @leaf() { ret void }\n@value = global i32 0'
        for delta, target in [({'lib.llvm': definitions}, 'lib.llvm'),
                              ({'other.ll': definitions}, None),
                              ({'lib.llvm': None}, 'other.ll'),
                              ({'other.ll': None}, None)]:
            self.step(delta)
            graph = self.graph()
            for relation, name, kind in [('calls', 'leaf', 'function'), ('uses', 'value', 'global')]:
                matches = [(a['name'], b['file'], b['name'], b['kind']) for a, b in edges(graph, relation)]
                self.assertEqual(matches, [('entry', target, name, kind)] if target else [])

    def test_aliases_and_private_addresses(self):
        """An indirect call can take an address without invoking its operand."""
        self.step({'entry.ll': '''@dispatch = alias void (), ptr @leaf
@table = constant [2 x ptr] [
  ptr @dispatch, ptr @slot
]
@data = alias i32, ptr @slot
!metadata = !{ptr @dispatch}
define void @run(ptr %fp) {
  call void @dispatch()
  call void %fp(ptr @leaf)
  call void bitcast (void ()* @leaf to void ()*)()
  store i32 1, ptr @data
  ret void
}
define internal void @leaf() { ret void }
@slot = private global i32 0''',
                   'other.ll': '''define void @other() { call void @leaf() ret void }
@external = constant ptr @slot'''})
        graph = self.graph()
        self.assertEqual(pairs(graph, 'calls'), [('run', 'dispatch')])
        self.assertCountEqual(pairs(graph, 'uses'), [
            ('dispatch', 'leaf'), ('table', 'dispatch'), ('table', 'slot'),
            ('data', 'slot'), ('run', 'leaf'), ('run', 'leaf'), ('run', 'data')])

    def test_header_constants(self):
        """Aggregate prefix and prologue data must not hide the executable body."""
        self.step({'header.ll': '''%Pair = type { i32, ptr }
@stamp = global i32 0
define void @leaf() { ret void }
define void @caller() prefix { i32, i32 } { i32 1, i32 2 } { call void @leaf() ret void }
define void @combined() prefix %Pair { i32 1, ptr @stamp }
    prologue <{ i8, ptr }> <{ i8 2, ptr @leaf }> {
entry:
  store i32 4, ptr @stamp
  br label %next
next:
  call void @leaf()
  ret void
}
define void @scalar() prefix i32 0 prologue { i32 } zeroinitializer {
  call void @leaf()
  ret void
}'''})
        graph = self.graph()
        self.assertCountEqual(pairs(graph, 'calls'), [
            ('caller', 'leaf'), ('combined', 'leaf'), ('scalar', 'leaf')])
        self.assertEqual(pairs(graph, 'jumps_to'), [('combined::entry', 'combined::next')])
        self.assertCountEqual(pairs(graph, 'uses'), [
            ('combined', 'stamp'), ('combined', 'leaf'), ('combined', 'stamp')])

    def test_quoted(self):
        """Check quoted punctuation, keyword names, UTF-16 sites and opaque literal bytes."""
        self.step({'q.llvm': '''@msg = private constant [12 x i8] c"BODY_MARKER!"
define void @"("() { ret void }
define void @"call"() { ret void }
define void @"user;"() {
"🪨": br label %"step 1"
"step 1":
  call void @"("()
  call void @call()
  call void asm sideeffect "BODY_MARKER @call()", ""()
  ; call void @call()
  ret void
}'''})
        graph = self.graph()
        self.assertCountEqual(pairs(graph, 'calls'), [('user;', '('), ('user;', 'call')])
        self.assertEqual(pairs(graph, 'jumps_to'), [('user;::🪨', 'user;::step 1')])
        branch, = [link for link in graph['links'] if link['relation'] == 'jumps_to']
        self.assertEqual((branch['line'], branch['column']), (5, 18))
        self.assertNotIn('BODY_MARKER', json.dumps(graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'BODY_MARKER', row)

    def test_control(self):
        """Do not infer a loop from source order or a branch from a phi operand."""
        self.step({'flow.ll': '''define i32 @choose(i32 %n) {
entry:
  switch i32 %n, label %exit [
    i32 0, label %loop
    i32 1, label %later
  ]
loop:
  %i = phi i32 [ 0, %entry ], [ 1, %again ]
  br label %again
again:
  br i1 true, label %loop, label %exit
exit:
  ret i32 %n
later:
  br label %exit
}
define void @other(ptr %dst) {
  indirectbr ptr %dst, [ label %exit, label %2 ]
exit:
  ret void
2:
  ret void
}'''})
        graph = self.graph()
        self.assertCountEqual(pairs(graph, 'contains'),
                              [('choose', 'choose::' + n) for n in ('entry', 'loop', 'again', 'exit', 'later')]
                              + [('other', 'other::exit'), ('other', 'other::2')])
        expected = [('entry', 'exit'), ('entry', 'loop'), ('entry', 'later'), ('loop', 'again'),
                    ('again', 'loop'), ('again', 'exit'), ('later', 'exit')]
        self.assertCountEqual(pairs(graph, 'jumps_to'),
                              [('choose::' + a, 'choose::' + b) for a, b in expected]
                              + [('other', 'other::exit'), ('other', 'other::2')])
        self.assertEqual(pairs(graph, 'may_repeat'), [('choose::loop', 'choose::again')])

        self.step({'flow.ll': self.files['flow.ll'].replace('br label %again', 'br label %exit')})
        self.assertFalse(pairs(self.graph(), 'may_repeat'))

    def test_invocations(self):
        """Only explicit destinations contribute jumps. Duplicate labels cannot bind."""
        self.step({'flow.ll': '''define void @leaf() { ret void }
define void @run(ptr %fn) {
  invoke void @leaf() to label %ok unwind label %fail
ok:
  callbr void @leaf() to label %done [label %again]
again:
  invoke void %fn(ptr @leaf) to label %done unwind label %fail
fail:
  br label %done
done:
  ret void
}
define void @bad() {
  br label %ok
ok: ret void
ok: ret void
}'''})
        graph = self.graph()
        self.assertCountEqual(pairs(graph, 'calls'), [('run', 'leaf')] * 2)
        self.assertEqual(pairs(graph, 'uses'), [('run', 'leaf')])
        self.assertCountEqual(pairs(graph, 'jumps_to'), [
            ('run', 'run::ok'), ('run', 'run::fail'), ('run::ok', 'run::done'),
            ('run::ok', 'run::again'), ('run::again', 'run::done'),
            ('run::again', 'run::fail'), ('run::fail', 'run::done')])

    def test_slots_and_metadata(self):
        """Distinguish local slots, quoted names and data addresses from executable targets."""
        self.step({'slots.ll': '''define void @0() { ret void }
define void @"0"() { ret void }
@ptr = global ptr @0, !extra !{ptr @"0"}
@other = alias ptr, ptr @ptr
define void @use() {
  #dbg_value(ptr @ptr, !0, !DIExpression(), !1)
  call void @0(), !custom !{ptr @ptr}
  call void @other()
  ret void
}''',
                   'more.ll': 'define void @run() { call void @0() call void @"0"() ret void }'})
        graph = self.graph()
        self.assertCountEqual(pairs(graph, 'calls'), [('use', '0'), ('run', '"0"')])
        self.assertCountEqual(pairs(graph, 'uses'), [('ptr', '0'), ('other', 'ptr')])

    def test_lexical_damage(self):
        """Unclosed quoted names must discard all preceding facts in the damaged module."""
        self.step({'bad.ll': 'define void @before() { ret void }\ndeclare void @"broken()'})
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertFalse(graph['nodes'])
        self.assertEqual(graph['metadata']['providers']['native-llvm']['errors'], 1)


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
