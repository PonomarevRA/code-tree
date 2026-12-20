"""Postfix invocation and argument-list probes for the shared lexical scanner.

Optional offline replay: python3 -B qa/extra_next.py CLI --compiler-sources DIRECTORY
Place these exact Git blobs in a flat directory with original names and line endings.
golang/go src/go/parser/parser.go parsePrimaryExpr
llvm/llvm-project clang/lib/Parse/ParseExpr.cpp ParsePostfixExpressionSuffix
microsoft/TypeScript v5.8.3 src/compiler/parser.ts parseCallExpressionRest
openjdk/jdk src/jdk.compiler/share/classes/com/sun/tools/javac/parser/JavacParser.java typeArgumentsOpt

At 3d27fae and after adding postfix forms and Java type witnesses, the four files
gave 831 nodes, 1856 calls, 6281 unresolved. TypeScript namespace lookup gave
4244 calls and 3893 unresolved. Only the 11 sampled new sites are judged here.
"""
import argparse
from collections import Counter
from hashlib import sha1
from pathlib import Path
import tempfile
import unittest

import stream


BLOBS = {
    'parser.go': 'a788bab65482bbd3bafde49ca2f543d9b68ce57b',
    'ParseExpr.cpp': '0ed3cab29d336a4652a530d2f5fb89f11b71d98d',
    'parser.ts': '8c69cccba1282188991b63a75b7c3224236aa9ed',
    'JavacParser.java': 'ae0fc99cef08f84cf6e5c4b829e00ff603ed8cb1',
}


def replay(directory):
    """Check source identity, then compare hand-labelled call and target lines in parser.ts."""
    files = {}
    for name, expected in BLOBS.items():
        data = (directory / name).read_bytes()
        if sha1(f'blob {len(data)}\0'.encode() + data).hexdigest() != expected:
            raise ValueError(f'Unexpected Git blob: {name}')
        files[name] = data.decode('utf-8')
    with tempfile.TemporaryDirectory() as temp:
        snapshot = Path(temp) / 'compiler'
        stats = stream.invoke(stream.BINARY, 'stream', snapshot, '--index', data=b''.join(stream.frames(files)))
        if not stream.invoke(stream.BINARY, 'verify', snapshot)['verified']:
            raise ValueError('Invalid compiler snapshot')
        graph = stream.invoke(stream.BINARY, 'export', snapshot)
    nodes = {node['id']: node for node in graph['nodes']}
    observed = set()
    for edge in graph['links']:
        source, target = nodes[edge['source']], nodes[edge['target']]
        if edge['relation'] == 'calls' and source['file'] == target['file'] == 'parser.ts':
            observed.add((edge['line'], target['line']))
    expected = {(1614, 1645), (2815, 2702), (3761, 3753), (4395, 2193), (4923, 2687),
                (5871, 2193), (6613, 6650), (7006, 2599), (7615, 7587), (8244, 2084),
                (9362, 5039)}
    print(stats, 'sampled hits', len(expected & observed), '/', len(expected))
    if expected - observed or (1614, 1380) in observed:
        raise AssertionError('TypeScript namespace targets changed')


class Postfix(unittest.TestCase):
    """Exercise the public provider route with physical files and exact signatures."""
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def calls(self):
        """Retain each site to catch duplicate events and wrong overload choices."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        nodes = {node['id']: node for node in graph['nodes']}
        return Counter((nodes[edge['source']]['file'], nodes[edge['source']]['name'],
                        nodes[edge['target']]['signature'])
                       for edge in graph['links'] if edge['relation'] == 'calls')

    def test_direct(self):
        """Grouping a bare name keeps the callee through several parentheses."""
        self.flags = ['--incremental', '--segmented']
        native = 'int leaf(int x){return x;} int run(){ return ((leaf))(1); }'
        script = 'function leaf(x){return x;} function run(){return (leaf)(1);}'
        self.step({'a.c': native, 'b.cpp': native.replace('leaf', 'other'),
                   'c.go': 'package p\nfunc leaf(x int) int {return x}\nfunc run() int {return (leaf)(1)}',
                   'd.js': script, 'e.ts': script})
        expected = {(name, 'run', 'other(1)' if name == 'b.cpp' else 'leaf(1)'): 1 for name in self.files}
        self.assertEqual(self.calls(), expected)
        self.step({'d.js': script.replace('(leaf)(1)', '(leaf)()')})
        del expected['d.js', 'run', 'leaf(1)']
        self.assertEqual(self.calls(), expected)

    def test_nested_argument(self):
        """Identity callbacks, arguments and chained calls do not execute a passed function."""
        self.step({'a.c': '''int leaf(int x) { return x; }
            int run(int (*leaf)(int)){ return (leaf)(1); }
            void use() { unknown(leaf)(2); }''',
                   'b.js': '''function leaf(x) { return x }
            function shadow(leaf) { return (leaf)(1); }
            function run() { (unknown(leaf))(1); obj(leaf)(2); }''',
                   'c.go': '''package p
            func leaf(x int) int {return x}
            func run(leaf func(int) int) int {return (leaf)(1)}'''})
        self.assertFalse(self.calls())

    def test_optional(self):
        """Optional invocation preserves imports, receiver lookup and type-argument boundaries."""
        self.step({'dep.js': 'export function take(x){return x;}',
                   'app.js': '''import {take} from './dep.js';
                       function run(){ take?.(1); (take)?.(1); }''',
                   'app.ts': '''class A {
                        save<T,U>(x:T) { return x }
                        run() { this.save?.<number, string>(1); }
                   }'''})
        self.assertEqual(self.calls(), {('app.js', 'run', 'take(1)'): 2,
                                        ('app.ts', 'run', 'A.save(1)'): 1})
        self.step({'dep.js': None})
        self.assertEqual(self.calls(), {('app.ts', 'run', 'A.save(1)'): 1})

    def test_generic_commas(self):
        """A nested two-type call contributes exactly one argument to its enclosing invocation."""
        self.step({'sample.cpp': '''int take(int a){return a;}
                int take(int a, int b){return b;}
                template<typename A, typename B> int pair(int x){return x;}
                int run(){return take(pair<int, float>(1));}''',
                   'sample.ts': '''function pair<T,U>(x:T) {return x;}
                function take(x:number){return x;}
                function run(){return take(pair<number, string>(1));}''',
                   'A.java': '''class A {
                int take(int x){return x;}
                int take(int a, int b){return b;}
                <T,U> int pair(int x){return x;}
                int run(){return take(this.<String,Integer>pair(1));}
            }'''})
        self.assertEqual(self.calls(), {
            (file, 'run', ('A.' if file == 'A.java' else '') + name + '(1)'): 1
            for file in self.files for name in ['take', 'pair']
        })

    def test_java_type_witness(self):
        """Explicit type arguments preserve static and instance receivers across file updates."""
        self.flags = ['--incremental', '--segmented']
        lib = '''class Target {
            static <X,Y> void send(X value) {}
            <T> void save(T value) {}
        }'''
        self.step({'Target.java': lib, 'Client.java': '''class Client {
                void save(String value) {}
                void send(String value) {}
                void run(Target item) {
                    Target.<String,Integer>send("a");
                    item.<List<String>>save(null);
                    missing.<String>save("unknown");
                }
            }'''})
        self.assertEqual(self.calls(), {('Client.java', 'run', 'Target.send(1)'): 1,
                                        ('Client.java', 'run', 'Target.save(1)'): 1})
        self.step({'Target.java': None})
        self.assertFalse(self.calls())

    def test_namespace(self):
        """Resolve forward and parent names before global fallback, including recomputed edits."""
        self.flags = ['--incremental', '--segmented']
        src = '''function token() {}
            namespace Parser {
                function scan() { token(); }
                function hidden(token: () => void) { token(); }
                namespace Inner {
                    function inner() { token(); }
                }
                function token() {}
            }
            function outside() { token(); }'''
        self.step({'parser.ts': src})
        expected = {('parser.ts', 'scan', 'Parser.token(0)'): 1,
                    ('parser.ts', 'inner', 'Parser.token(0)'): 1,
                    ('parser.ts', 'outside', 'token(0)'): 1}
        self.assertEqual(self.calls(), expected)
        self.step({'parser.ts': src.replace('                function token() {}', '')})
        self.assertEqual(self.calls(), {('parser.ts', name, 'token(0)'): 1
                                        for name in ('scan', 'inner', 'outside')})

    def test_comparisons(self):
        """C, JavaScript and Go have no postfix angle-bracket type arguments."""
        self.step({'a.js': '''function leaf(a){return a}
                   function run(x,y){return leaf < x && x > (y)}''',
                   'b.c': '''int leaf(int x){return x;}
                   int run(int x,int y){return leaf < x && x > (y);}''',
                   'c.go': '''package p
                   func leaf(x int) int {return x}
                   func run(x,y int) bool {return leaf < x && x > (y)}'''})
        self.assertFalse(self.calls())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('--compiler-sources', type=Path)
    args = parser.parse_args()
    stream.BINARY = args.binary.resolve()
    if args.compiler_sources:
        replay(args.compiler_sources)
    unittest.main(argv=[__file__])
