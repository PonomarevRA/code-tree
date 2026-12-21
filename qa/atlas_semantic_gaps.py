"""Replay declaration and binding patterns reduced from language-scope audits."""

from collections import Counter
import sys
import unittest

import kernel
from stream import invoke


class SemanticGaps(unittest.TestCase):
    """Verify calls through exported endpoints and compare edits with a cold build."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def calls(self):
        """Return candidate call endpoints with source and target files."""
        graph = invoke(kernel.CLI, 'export', self.current)
        nodes = {n['id']: (n['file'], n['signature']) for n in graph['nodes']}
        return Counter((nodes[e['source']], nodes[e['target']])
                       for e in graph['links'] if e['relation'] == 'calls')

    def test_typescript_generic_headers(self):
        """Skip defaults and object bounds and recognize a function type result."""
        self.start({'types.ts': '''
function leaf() {}
export class Shape<T extends { width: number } = { width: number }> {
    draw() { leaf(); }
}
function action(): () => void { return () => {}; }
export function call() { action(); }
'''}, '--semantic')
        expected = {
            (('types.ts', 'Shape.draw(0)'), ('types.ts', 'leaf(0)')): 1,
            (('types.ts', 'call(0)'), ('types.ts', 'action(0)')): 1,
        }
        self.assertEqual(self.calls(), expected)
        self.edit({'types.ts': self.files['types.ts'].replace('leaf();', 'action();')})
        self.assertIn((('types.ts', 'Shape.draw(0)'), ('types.ts', 'action(0)')), self.calls())

    def test_go_disjoint_variants(self):
        """Resolve the local OS implementation, reject aliases and shared duplicates."""
        file = 'package p\nfunc init() { periodic() }\nfunc periodic() {}\n'
        self.start({'usage_darwin.go': file, 'usage_linux.go': file}, '--semantic', '--segmented')
        expected = {((name, 'init(0)'), (name, 'periodic(0)')): 1 for name in self.files}
        self.assertEqual(self.calls(), expected)
        self.edit({'other_ios.go': 'package p\nfunc periodic() {}\n'})
        self.assertEqual(self.calls(), {key: count for key, count in expected.items()
                                       if key[0][0] == 'usage_linux.go'})
        self.edit({'shared.go': 'package p\nfunc periodic() {}\n'})
        self.assertFalse(self.calls())

    def test_go_empty_struct_result_and_unnamed_receiver(self):
        """Distinguish an anonymous return type's braces from the function body."""
        self.start({
            'api.go': 'package p\ntype Shape struct{}\nfunc (Shape) Draw() {}\nfunc leaf() {}\n',
            'call.go': 'package p\nfunc names(s Shape) map[string]struct{} { s.Draw(); leaf(); return nil }',
        }, '--semantic')
        self.assertEqual(self.calls(), {
            (('call.go', 'names(1)'), ('api.go', 'Shape.Draw(0)')): 1,
            (('call.go', 'names(1)'), ('api.go', 'leaf(0)')): 1,
        })

    def test_csharp_tuple_signatures_and_span_conversion(self):
        """Preserve tuple returns and prefer an exact string overload over a span."""
        self.start({'cs.cs': '''
class C {
    static (int, int) Pair() => (0,0);
    static List<(int, int)>? Items() { Pair(); return null; }
    static void Parse(System.ReadOnlySpan<char> value) {}
    static void Run(string value) { Items(); Parse(value); }
}
'''}, '--semantic')
        self.assertEqual(self.calls(), {
            (('cs.cs', 'C.Items()'), ('cs.cs', 'C.Pair()')): 1,
            (('cs.cs', 'C.Run(string)'), ('cs.cs', 'C.Items()')): 1,
            (('cs.cs', 'C.Run(string)'), ('cs.cs', 'C.Parse(System.ReadOnlySpan<char>)')): 1,
        })
        self.edit({'cs.cs': self.files['cs.cs'].replace('static void Run', 'static void Parse(string value) {} static void Run')})
        self.assertIn((('cs.cs', 'C.Run(string)'), ('cs.cs', 'C.Parse(string)')), self.calls())

    def test_csharp_project_span_name_shadows_sdk_type(self):
        """A user-defined same-name type cannot justify the SDK conversion."""
        self.start({'cs.cs': '''
class C {
    static void Parse(ReadOnlySpan<char> value) {}
    static void Run(string value) { Parse(value); }
}
'''}, '--semantic')
        target = (('cs.cs', 'C.Run(string)'), ('cs.cs', 'C.Parse(ReadOnlySpan<char>)'))
        self.assertIn(target, self.calls())
        self.edit({'shadow.cs': 'struct ReadOnlySpan<T> {}'})
        self.assertNotIn(target, self.calls())
        self.edit({'shadow.cs': None})
        self.assertIn(target, self.calls())


if __name__ == '__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
