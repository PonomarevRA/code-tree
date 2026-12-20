"""Scope, callback and arity challenges for native script providers."""
from pathlib import Path
import sys
import unittest

import modern


class LanguageCases(unittest.TestCase):
    """Reuse the stream client that checks snapshot integrity and update parity."""

    setUp = modern.Modern.setUp
    step = modern.Modern.step

    def test_lua_for(self):
        """The iterator expression and following scope can access the outer function."""
        text = '''local function leaf() return 1 end
        local function run()
            for key, leaf in leaf() do leaf() end
            for leaf = 1, 4 do leaf() end
            leaf()
        end'''
        self.assertEqual(self.step({'for.lua': text}), [('run', 'leaf')]*2)
        self.assertEqual([e['line'] for e in self.graph['links']], [3, 5])

    def test_callbacks(self):
        """A function-valued parameter shadows a global only within its declaration."""
        samples = {
            'r.R': 'leaf <- function() 1\ncall <- function(leaf) leaf()\nrun <- function() leaf()',
            'v.vb': 'Sub leaf()\nEnd Sub\nSub use(ByVal LEAF As Action)\nleaf()\nEnd Sub\nSub run()\nleaf()\nEnd Sub',
            'b.bas': 'Sub leaf()\nEnd Sub\nSub use(ByRef leaf As Variant)\nCall leaf()\nEnd Sub\nSub run()\nleaf()\nEnd Sub',
            'm.m': 'function leaf()\nend\nfunction use(leaf)\nleaf();\nend\nfunction run()\nleaf();\nend',
            'g.gd': 'func leaf(): pass\nfunc use(leaf): leaf()\nfunc run(): leaf()',
            'd.pas': 'procedure leaf; begin end;\nprocedure use(leaf: TProc); begin leaf(); end;\nprocedure run; begin leaf(); end;',
            'a.rb': 'def leaf; end\ndef use(leaf)\n return leaf\nend\ndef run\n leaf()\nend',
        }
        for name, text in samples.items():
            with self.subTest(name=name):
                self.assertEqual(self.step({name: text}).count(('run', 'leaf')), len(self.files))
        self.assertEqual(self.step({'a.rb': samples['a.rb']}), [('run', 'leaf')]*len(samples))

    def test_short_lambda(self):
        """Recognize R shorthand and keep the callback argument local."""
        self.assertEqual(self.step({'a.R': r'''leaf <- \(n) n
run <- \(x) leaf(x)
use <- \(leaf) leaf(42)'''}), [('run', 'leaf')])

    def test_static_scripting(self):
        """Only explicit command names and a module's own receiver match."""
        files = {
            'a.ps1': 'function leaf { 1 }\nfunction run { & leaf; & $leaf }',
            'a.pm': 'sub leaf { 1 } sub run { &leaf; my $ref = \\&leaf; }',
            'a.ex': 'defmodule A do\n def leaf(), do: 1\n def run(), do: __MODULE__.leaf()\nend',
        }
        self.assertEqual(self.step(files), [('run', 'leaf')]*3)
        self.assertEqual(self.step({'a.ex': None}), [('run', 'leaf')]*2)

    def test_generics(self):
        """Nested type commas cannot change the outer argument count."""
        files = {
            'g.rs': 'fn take(a:i32) {} fn pair<A,B>() -> i32 { 0 } fn run(){ take(pair::<i32,i64>()); }',
            'g.kt': 'fun take(a:Int) {}\nfun <A,B> pair() = 0\nfun run() { take(pair<Int,Long>()) }',
            'g.dart': 'void take(int n) {} int pair<A,B>() => 0; void run(){ take(pair<int,double>()); }',
            'g.scala': 'object A { def take(a:Int) = 0; def pair[A,B]() = 0; def run() = take(pair[Int,Long]()) }',
        }
        self.assertEqual(self.step(files), [('run', 'pair')]*4 + [('run', 'take')]*4)

    def test_comparisons(self):
        """A less-than comparison and a greater-than comparison remain separate arguments."""
        text = 'fun take(a:Boolean, b:Boolean) {}\nfun run(a:Int,b:Int,c:Int,d:Int) { take(a < b, c > (d)) }'
        self.assertEqual(self.step({'cmp.kt': text}), [('run', 'take')])

    def test_kotlin_named(self):
        """Named argument labels cannot shadow local functions or erase typed receivers."""
        code = '''class Data { fun leaf() = 1 }
fun save(leaf:Int) = leaf
fun leaf() = 1
fun run() { save(leaf = leaf()) }
'''
        self.assertEqual(self.step({'run.kt': code}), [('run', 'leaf'), ('run', 'save')])

    def test_php_case(self):
        """PHP method names fold ASCII case while dynamic variable calls stay unresolved."""
        code = '<?php function Leaf() {} function run() { LEAF(); $leaf(); }'
        self.assertEqual(self.step({'run.php': code}), [('run', 'Leaf')])
        method = '<?php class C { function Leaf() {} function run() { $this->LEAF(); $other->leaf(); } }'
        self.assertEqual(self.step({'run.php': method}), [('run', 'Leaf')])
        self.assertEqual(self.graph['nodes'][0]['signature'], 'C#Leaf(0)')

    def test_trailing_blocks(self):
        """A block argument adds one positional argument only in supported dialects."""
        samples = {
            'b.groovy': 'class C { def wrap(Closure f) { f() } def run() { wrap { 1 }; wrap(1) { 2 } } }',
            'b.scala': 'object C { def wrap(f: Int => Int) = f(0); def run() = wrap { x => x + 1 } }',
        }
        self.assertEqual(self.step(samples), [('run', 'wrap')]*2)
        self.assertEqual(self.step({'b.scala': None}), [('run', 'wrap')])


if __name__ == '__main__':
    modern.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
