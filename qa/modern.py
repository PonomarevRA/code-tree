"""Seven independently usable positive fixtures plus stream, negative and delta QA."""
from pathlib import Path
import sys
import tempfile
import unittest


TEST_CASES = {
    'rust': {'rust/src/main.rs': 'mod util;\nfn run() -> i32 { util::leaf(1) }',
             'rust/src/util.rs': 'pub fn leaf(n: i32) -> i32 { n }'},
    'kotlin': {'kotlin/Run.kt': 'package app\nimport helpers.leaf as useLeaf\nfun run() = useLeaf(1)',
               'kotlin/Leaf.kt': 'package helpers\nfun leaf(n: Int) = n'},
    'php': {'app.php': '<?php\nfunction leaf($n) { return $n; }\nfunction run() { return leaf(1); }'},
    'dart': {'app.dart': 'int leaf(int n) => n;\nint run() { return leaf(1); }'},
    'swift': {'App.swift': 'func leaf(_ n: Int) -> Int { n }\nfunc run() -> Int { leaf(1) }'},
    'groovy': {'App.groovy': 'class App {\n def leaf(n) { return n }\n def run() { leaf(1) }\n}'},
    'scala': {'App.scala': 'object App {\n def leaf(n: Int): Int = n\n def run(): Int = leaf(1)\n}'},
}


class Modern(unittest.TestCase):
    """Send transient inputs and compare each update with a fresh build in reverse order."""

    def setUp(self):
        """Use separate immutable destinations and no on-disk source files."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.base = None
        self.files = {}
        self.counter = 0

    def step(self, delta):
        """Inspect physical sites and compare exported graph contents after every delta."""
        from stream import frames, invoke
        from cache_check import rows
        self.counter += 1
        dest = self.root/str(self.counter)
        args = ['update', self.base, dest] if self.base else ['stream', dest, '--index']
        invoke(BINARY, *args, data=b''.join(frames(delta)))
        for path, source in delta.items():
            if source is None:
                del self.files[path]
            else:
                self.files[path] = source
        self.assertTrue(invoke(BINARY, 'verify', dest)['verified'])
        self.graph = invoke(BINARY, 'export', dest)
        self.assertNotIn('BODY_MARKER', str(self.graph))
        for row in rows(dest):
            self.assertNotIn(b'BODY_MARKER', row)
        if self.base:
            clean = self.root/('fresh'+str(self.counter))
            data = b''.join(frames(dict(reversed(self.files.items()))))
            invoke(BINARY, 'stream', clean, data=data)
            self.assertEqual(invoke(BINARY, 'export', clean), self.graph)
        self.base = dest
        names = {n['id']:n['name'] for n in self.graph['nodes']}
        return sorted((names[e['source']],names[e['target']]) for e in self.graph['links'])

    def test_mixed(self):
        """Same-named functions across seven languages must stay separate."""
        files = {p:s for sample in TEST_CASES.values() for p,s in sample.items()}
        self.assertEqual(self.step(files), [('run','leaf')]*7)
        nodes = {n['id']:n for n in self.graph['nodes']}
        seen = set()
        for edge in self.graph['links']:
            caller, callee = nodes[edge['source']], nodes[edge['target']]
            self.assertEqual(caller['provider'],callee['provider'])
            seen.add(caller['provider'])
        self.assertEqual(seen, {'native-'+lang for lang in TEST_CASES})

    def test_rust_visibility(self):
        """Inaccessible, duplicate and removed module targets rebind old callers."""
        caller = 'use crate::util::leaf as apply;\nfn run() { apply(42); }'
        self.assertFalse(self.step({'one/src/main.rs':caller, 'two/src/util.rs':'pub fn leaf(x: i32) {}'}))
        self.assertFalse(self.step({'one/src/util.rs':'fn leaf(x: i32) {}'}))
        body = 'pub(crate) fn leaf(x: i32) {}'
        self.assertEqual(self.step({'one/src/util.rs':body}), [('run','leaf')])
        self.assertFalse(self.step({'one/src/util/mod.rs':body}))
        self.assertEqual(self.step({'one/src/util.rs':None}), [('run','leaf')])
        self.assertFalse(self.step({'one/src/util/mod.rs':None}))

    def test_rust_methods(self):
        """Self, lifetime and generic syntax must not turn macro contents into calls."""
        text = """struct S;
impl S {
    fn leaf<'a>(&self, p: &'a str) {}
    fn make() -> S { S }
    fn run(&self, other: &S, opaque: &U) {
        /* /* nested */ BODY_MARKER() */
        let x = r##"ignore " BODY_MARKER() "##;
        self.leaf(x); Self::make(); other.leaf(x); opaque.leaf(x); skip!(BODY_MARKER());
    }
}
"""
        self.assertEqual(self.step({'lib.rs':text}), [('run','leaf'),('run','leaf'),('run','make')])
        self.assertEqual(self.graph['metadata']['unresolved'],1)

    def test_expression_macros(self):
        """Unknown macro syntax and string contents cannot masquerade as calls."""
        source = 'fn leaf() -> i32 { 1 } fn run() { assert_eq!(leaf(), 1); custom!(leaf()); println!("leaf()"); }'
        self.assertEqual(self.step({'test.rs':source}), [('run','leaf')])

    def test_trailing_lambda(self):
        """A trailing block adds one argument, with or without parentheses."""
        caller = 'package demo\nfun run() { wrap { 2 }; wrap(1) { 3 }; wrap(1,2) { 4 } }'
        helper = 'package demo\nfun wrap(block: () -> Int) = block()\nfun wrap(n:Int, block: () -> Int) = block()'
        self.assertFalse(self.step({'Run.kt':caller}))
        self.assertEqual(self.step({'Helper.kt':helper}), [('run','wrap')]*2)
        self.assertFalse(self.step({'Helper.kt':None}))

    def test_rust_nested_path(self):
        """Keep nested module paths, including aliases, separate from unrelated modules."""
        files = {'x/src/lib.rs':'use crate::core::net as api; fn run() { api::get(); crate::core::net::get(); }',
                 'x/src/core/net/mod.rs':'pub fn get() {}', 'x/src/net.rs':'pub fn get() {}'}
        self.assertEqual(self.step(files), [('run','get')]*2)
        self.assertTrue(all(e['target'].startswith('x/src/core/net/mod.rs:') for e in self.graph['links']))

    def test_callback_names(self):
        """Neither a variable nor a callback parameter selects a same-named file symbol."""
        files = {'a.dart':'int leaf() => 1; int run(int Function() leaf) { return leaf(); }',
                 'a.swift':'func leaf() {}\nfunc run(_ leaf: () -> Void) { leaf() }',
                 'a.groovy':'def leaf() { 1 }\ndef run(Closure leaf) { leaf() }',
                 'a.php':'<?php function leaf() {} function run($leaf) { $leaf(); }'}
        self.assertFalse(self.step(files))
        self.assertEqual(self.graph['metadata']['unresolved'], 4)

    def test_nested(self):
        """Do not attribute inner declarations, local variables or calls to an outer body."""
        files = {
            'lib.rs': 'fn leaf() {} fn run() { fn nested() { leaf(); } }',
            'lib.kt': 'fun leaf() {}\nfun run() { fun nested() { leaf() } }',
            'lib.swift': 'func leaf() {}\nfunc run() { func nested() { leaf() } }',
            'lib.php': '<?php function leaf() {} function run() { function nested() { leaf(); } }',
            'lib.dart': 'void leaf() {} void run() { void nested() { leaf(); } }',
            'lib.scala': 'object A { def leaf() = 1; def run() = { def nested() = leaf(); 0 } }',
        }
        self.assertFalse(self.step(files))
        self.assertEqual(self.graph['metadata']['unresolved'], 0)
        # The next statement following a local expression still belongs to run.
        delta = {'lib.kt': 'fun leaf() {}\nfun run() { fun nested() = leaf()\n leaf() }',
                 'lib.rs': 'fn leaf() {} fn run() { fn nested() { let leaf = 1; } leaf(); }'}
        self.assertEqual(self.step(delta), [('run','leaf')]*2)
        self.assertEqual(self.graph['metadata']['unresolved'], 0)

    def test_kotlin_package(self):
        """A private top-level function is visible in its own file only."""
        use = 'package p\nfun run() = leaf(42)'
        body = 'package p\nprivate fun leaf(x: Int, y: Int = 0) = x + y'
        self.assertFalse(self.step({'Run.kt':use,'Leaf.kt':body}))
        self.assertEqual(self.step({'Leaf.kt':body.replace('private ','')}), [('run','leaf')])
        self.assertFalse(self.step({'Leaf.kt':body.replace('private ','').replace('package p','package q')}))

    def test_kotlin_receivers(self):
        """Use typed receivers and imported objects. Do not guess unknown receivers."""
        data = '''package p
class Box { fun read() = 3
    private fun hidden() = 0
}
object Tool { fun work() { } }
'''
        app = '''package app
import p.Box as Crate
import p.Tool
fun run(x: Crate, y: Unknown) { x.read(); y.read(); x.hidden(); Tool.work() }
'''
        self.assertEqual(self.step({'Data.kt':data,'Use.kt':app}), [('run','read'),('run','work')])
        self.assertEqual(self.graph['metadata']['unresolved'],2)

    def test_opaque(self):
        """Comments, literals, PHP markup and interpolation text cannot enter facts."""
        samples = {
            'str.php': '<?php function run() { $x = <<<DOC\nBODY_MARKER();\nDOC;\n} ?> BODY_MARKER()',
            'str.kt': 'fun run() { val x = """BODY_MARKER()""" /* outer /* inner */ BODY_MARKER() */ }',
            'str.swift': 'func run() { let x = #"foo " BODY_MARKER() "# }',
            'str.dart': "void run() { final x = r'BODY_MARKER()'; }",
            'str.groovy': 'def run() { def rex = /BODY_MARKER()/; """BODY_MARKER()""" }',
            'str.scala': 'object App { def run() = "BODY_MARKER()" }',
        }
        self.assertFalse(self.step(samples))
        self.assertEqual(len(self.graph['nodes']),len(samples))
        self.assertEqual(self.graph['metadata']['unresolved'],0)

    def test_ambiguous_and_shadowed(self):
        """Equal arity, callback shadowing and malformed files must not create links."""
        files = {'a.kt':'fun pick(x: Int) = x\nfun pick(x: String) = x\nfun run() = pick(0)',
                 'b.rs':'fn work() {} fn call(work: fn()) { work(); }',
                 'bad.rs':'fn early() {} fn broken() { /* BODY_MARKER()'}
        self.assertFalse(self.step(files))
        self.assertEqual(self.graph['metadata']['providers']['native-rust']['errors'],1)
        self.assertEqual(self.graph['metadata']['unresolved'],2)


if __name__ == '__main__':
    BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
