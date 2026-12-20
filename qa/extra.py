"""Public CLI cases for source-free lexical providers, without reference compilers."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile
import unittest
from cache_check import rows

BINARY = Path(sys.argv.pop(1)).resolve()


def build(files):
    """Build in isolation, then check output after the input directory is gone."""
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp)/'graph'
        with tempfile.TemporaryDirectory() as source:
            for path, text in files.items():
                full = Path(source)/path
                full.parent.mkdir(parents=True, exist_ok=True)
                full.write_text(text, encoding='utf-8')
            subprocess.check_output([BINARY,'build',source,target,'--index'], timeout=15)
        subprocess.check_output([BINARY,'verify',target], timeout=15)
        raw = subprocess.check_output([BINARY,'export',target], timeout=15)
        if b'BODY_MARKER' in raw or any(b'BODY_MARKER' in row for row in rows(target)):
            raise AssertionError('literal or comment leaked into the graph or index')
        return json.loads(raw)


def pairs(graph):
    """Keep repeated sites, comparing the physical lines of caller and target."""
    coords = {n['id']:(n['file'],n['line']) for n in graph['nodes']}
    return sorted(coords[edge['source']]+coords[edge['target']] for edge in graph['links'])


class Extra(unittest.TestCase):
    """Exercise local binding, language scope, unresolved calls and name collisions."""

    def test_relative_script_import(self):
        """Bind later declarations and preserve repeated calls to an aliased function."""
        graph = build({'app.js': """import { work as use } from './lib.js';
export function run() { use(1); return use(2); }
function shadow(use) { use(3); }
""", 'lib.js': 'export function work(x) { return x; }'})
        self.assertEqual(pairs(graph), [('app.js',2,'lib.js',1)]*2)
        self.assertEqual({n['provider'] for n in graph['nodes']}, {'native-javascript'})
        caller = next(n for n in graph['nodes'] if n['name']=='shadow')
        self.assertEqual(caller['unresolved'][0]['name'], 'use')

    def test_ts(self):
        """Support a generic named arrow and method dispatch only on the known receiver."""
        graph = build({'lib.ts': 'export const id = <T>(x: T): T => x;',
                       'a.ts': """import * as lib from './lib';
class C {
  value() { return lib.id<number>(1); }
  run() { return this.value(); }
}
"""})
        self.assertEqual(pairs(graph), [('a.ts',3,'lib.ts',1), ('a.ts',4,'a.ts',3)])
        self.assertEqual({n['provider'] for n in graph['nodes']}, {'native-typescript'})

    def test_java(self):
        """Resolve arity differences and abstain for same-arity overloads."""
        graph = build({'A.java': """class A {
  int f(int a) { return 1; }
  int f(boolean b) { return 2; }
  int f() { return 0; }
  int run() { return f(1)+f(); }
}
"""})
        self.assertEqual(pairs(graph), [('A.java',5,'A.java',4)])
        caller = next(n for n in graph['nodes'] if n['name']=='run')
        self.assertEqual(caller['unresolved'][0]['reason'], 'ambiguous')

    def test_go(self):
        """Do not merge unrelated directories with identical package names."""
        graph = build({'a.go': 'package app\nfunc Run() { Save() }',
                       'b.go': 'package app\nfunc Save() {}',
                       'other/pkg.go': 'package app\nfunc Save() {}',
                       'obj.go': 'package app\nfunc (s *S) Print() {}\nfunc (s *S) Work() { s.Print() }'})
        self.assertEqual(pairs(graph), [('a.go',2,'b.go',2), ('obj.go',3,'obj.go',2)])

    def test_go_callback(self):
        """Only executed or passed closures lend calls to a named outer function."""
        graph = build({'a.go': """package a
func leaf() {}
func run() {
    go func() { leaf() }()
    apply(func(b *B) { leaf() })
    apply(func(leaf func()) { leaf() })
    saved := func() { leaf() }
    leaf()
}"""})
        self.assertEqual(pairs(graph), [('a.go',3,'a.go',2)]*3)

    def test_go_typed_receivers(self):
        """Use explicit parameters, pointer types, composite literals and block shadowing."""
        graph = build({'use.go': """package worker
func Run(a, b *Store) {
    a.Flush(); b.Flush()
    var c Store
    c.Flush()
    d := &Store{}
    d.Flush()
    e := new(Store)
    { e := unknown(); e.Flush() }
    e.Flush()
    if e := unknown(); e != nil { e.Flush() } else { e.Flush() }
    e.Flush()
    var foreign other.Store
    foreign.Flush(); unknown.Flush()
}
""", 'store.go': 'package worker\ntype Store struct{}\nfunc (s *Store) Flush() {}',
             'other/store.go': 'package worker\nfunc (s *Store) Flush() {}'})
        self.assertEqual(pairs(graph), [('use.go',2,'store.go',3)]*6)
        caller = next(n for n in graph['nodes'] if n['name']=='Run')
        self.assertEqual(sum(u['name']=='Flush' for u in caller['unresolved']),5)

    def test_go_delta(self):
        """Changing a receiver or arity must invalidate an existing package caller."""
        import stream
        stream.BINARY = BINARY
        session = stream.Streaming()
        session.setUp()
        self.addCleanup(session.doCleanups)
        session.step({'a.go':'package p\nfunc run() { var g Group; g.Do(1) }'})
        path = 'b.go'
        target = 'package p\nfunc (g *Group) Do(x int) {}'
        for text, count in [(target,1), (target.replace('Group','Other'),0),
                            (target.replace('x int',''),0), (target,1), (None,0)]:
            result = session.step({path:text})
            self.assertEqual(result['snapshot']['edges'],count)

    def test_cpp(self):
        """Handle namespaces, default arguments, comments and quoted fake invocations."""
        graph = build({'demo.cpp': '''namespace n {
int leaf(int x=1) { return x; }
int run() { /* BODY_MARKER leaf() */ auto s=R"(BODY_MARKER leaf())"; return leaf(); }
}
'''})
        self.assertEqual(pairs(graph), [('demo.cpp',3,'demo.cpp',2)])

    def test_cpp_line_splice(self):
        """A continued C++ line comment still hides calls on the next physical line."""
        source = "void leaf() {}\nvoid run(){ // ignored \\\r\n BODY_MARKER(); leaf();\r\n leaf(); }"
        graph = build({'a.cpp': source})
        self.assertEqual(pairs(graph), [('a.cpp',2,'a.cpp',1)])
        self.assertEqual(graph['links'][0]['line'], 4)

    def test_regex_and_division(self):
        """Control conditions can precede a regex, ordinary parentheses can precede division."""
        source = """function leaf() { return 2; }
function run(x) {
    if ((x)) /BODY_MARKER()/g.test(x);
    while (x) /BODY_MARKER()/.exec(x);
    return (x) / leaf() / leaf();
}
"""
        graph = build({'a.js': source})
        self.assertEqual(pairs(graph), [('a.js',2,'a.js',1)]*2)

    def test_regex_after_operators(self):
        """Check expression operands, adjacent operators, and statements after a block."""
        operators = ('+', '-', '<', '>', '<<', '>>', '>=', '===', '&&', '||', '??', '/', '**', '+ -')
        lines = ['function run(x) {', 'if (x) {} /BODY_MARKER()/.test(x);']
        for op in operators:
            lines.append(f'x {op} /BODY_MARKER()/.test(x);')
        lines.append('return x + /BODY_MARKER()/.test(x); }')
        graph = build({'ops.js': '\n'.join(lines)})
        self.assertEqual(graph['metadata']['unresolved'], len(operators)+2)

    def test_division_after_operands(self):
        """Postfix operators, object literals and calls keep both operands of chained division."""
        source = """function leaf() { return 2; }
function run(x) {
    x++ / leaf() / leaf();
    x-- / leaf() / leaf();
    x.return / leaf() / leaf();
    x.if() / leaf() / leaf();
    const n = {value: x} / leaf() / leaf();
    return leaf() / leaf();
}
"""
        graph = build({'div.ts': source})
        self.assertEqual(pairs(graph), [('div.ts',2,'div.ts',1)]*12)

    def test_boundaries(self):
        """Do not infer calls across languages or through unknown receivers."""
        graph = build({'a.go': 'package a\nfunc Other() {}',
                       'b.ts': 'function work() { obj.Other(); Other(); }',
                       'c.js': 'function Other() {}',
                       's.cpp': 'int Other(){ return 0; }'})
        self.assertFalse(graph['links'])
        caller = next(n for n in graph['nodes'] if n['name']=='work')
        self.assertEqual(len(caller['unresolved']), 2)

    def test_template(self):
        """Do not interpret identifier-shaped text inside a nested template as a call."""
        source = 'function a() {}\nfunction b() { const v = `a ${`BODY_MARKER a()`}`; a(); }'
        graph = build({'x.ts': source})
        self.assertEqual(pairs(graph), [('x.ts',2,'x.ts',1)])

    def test_utf16(self):
        """Columns include surrogate pairs, and literal text cannot create an edge."""
        graph = build({'x.js': 'function a() {}\r\nfunction b(){ "😀"; a(); /a()/.test("BODY_MARKER"); }'})
        self.assertEqual(pairs(graph), [('x.js',2,'x.js',1)])
        self.assertEqual(graph['links'][0]['column'], 21)


if __name__ == '__main__':
    unittest.main()
