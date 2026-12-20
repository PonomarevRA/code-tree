"""Stream-only script fixtures. Importing TEST_CASES starts no test and reads no input."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

TEST_CASES = {
    'lua': {'unit.lua': 'local function leaf() return 1 end\nlocal function run() return leaf() end\n'},
    'powershell': {'unit.ps1': 'function leaf { 1 }\nfunction run { leaf }\n'},
    'ruby': {'unit.rb': 'def leaf()\n  1\nend\ndef run()\n  leaf()\nend\n'},
    'r': {'unit.R': 'leaf <- function() { 1 }\nrun <- function() { leaf() }\n'},
    'vbnet': {'unit.vb': 'Module Test\n Sub leaf()\n End Sub\n Sub run()\n  leaf()\n End Sub\nEnd Module\n'},
    'vba': {'unit.bas': 'Sub leaf()\nEnd Sub\nSub run()\n Call leaf\nEnd Sub\n'},
    'matlab': {'unit.m': 'function y = leaf()\ny = 1;\nend\nfunction y = run()\ny = leaf();\nend\n'},
    'perl': {'unit.pl': 'sub leaf { return 1; }\nsub run { return leaf(); }\n'},
    'gdscript': {'unit.gd': 'func leaf():\n    return 1\nfunc run():\n    return leaf()\n'},
    'elixir': {'unit.ex': 'defmodule Unit do\n  def leaf(), do: 1\n  def run(), do: leaf()\nend\n'},
    'delphi': {'unit.pas': 'program UnitTest;\nprocedure leaf;\nbegin\nend;\nprocedure run;\nbegin\n leaf();\nend;\nbegin\nend.\n'},
    'assembly': {'unit.asm': 'section .text\nleaf:\n  ret\nrun:\n  call leaf\n  ret\n'},
}


def scan(folder, files, previous=None):
    """Publish and inspect both the graph and decoded cache without writing sources."""
    from cache_check import rows
    from stream import frames, invoke
    args = ('stream', folder, '--index') if previous is None else ('update', previous, folder)
    activity = invoke(BINARY, *args, data=b''.join(frames(files)))
    if not invoke(BINARY, 'verify', folder)['verified']:
        raise AssertionError('verification failed')
    graph = invoke(BINARY, 'export', folder)
    if 'BODY_MARKER' in json.dumps(graph) or any(b'BODY_MARKER' in row for row in rows(folder)):
        raise AssertionError('source body leaked into the graph or index')
    return graph, activity


def pairs(graph):
    """Compare physical declaration sites, preserving repeat calls."""
    places = {n['id']: (n['file'], n['line']) for n in graph['nodes']}
    return sorted(places[e['source']] + places[e['target']] for e in graph['links'])


class Scripts(unittest.TestCase):
    """Exercise lexical boundaries, scope and source-free update invariants."""

    def setUp(self):
        """Isolate all snapshots, including independent full rebuilds."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def test_all(self):
        """Each provider must find exactly the intended local edge."""
        for language, files in TEST_CASES.items():
            with self.subTest(language=language):
                graph, meta = scan(self.root/language, files)
                self.assertEqual(meta['providers'], {'native-'+language: {'files': 1, 'errors': 0}})
                names = {n['id']: n['name'] for n in graph['nodes']}
                self.assertEqual(sorted(names.values()), ['leaf', 'run'])
                self.assertEqual([(names[e['source']], names[e['target']]) for e in graph['links']],
                                 [('run', 'leaf')])


    def test_comments_and_literals(self):
        """Apparent calls in comments and quoted strings must not produce any edge."""
        cases = {
            't.lua': "function leaf() end\nfunction run() --[=[ BODY_MARKER leaf() ]=]\n return [[leaf()]] end",
            't.psm1': "function leaf { 1 }\nfunction run { <# leaf BODY_MARKER #> 'leaf' }",
            't.rb': 'def leaf; end\ndef run\n # BODY_MARKER leaf()\n "leaf()"\nend',
            't.r': 'leaf <- function() 1\nrun <- function() { # BODY_MARKER leaf()\n "leaf()" }',
            't.vb': "Class C\n Sub leaf()\n End Sub\n Sub run()\n ' BODY_MARKER leaf()\n End Sub\nEnd Class",
            't.vba': 'Sub leaf()\nEnd Sub\nSub run()\n REM BODY_MARKER leaf()\n x = "leaf()"\nEnd Sub',
            't.m': "function leaf()\nend\nfunction run()\n % BODY_MARKER leaf()\n s='leaf()';\nend",
            't.pm': 'sub leaf { 1; }\nsub run { # BODY_MARKER leaf()\n "leaf()"; }',
            't.gd': 'func leaf():\n    pass\nfunc run():\n    """BODY_MARKER leaf()"""\n    pass',
            't.exs': 'defmodule T do\n def leaf(), do: 1\n def run() do\n # BODY_MARKER leaf()\n "leaf()"\n end\nend',
            't.dpr': "procedure leaf; begin end;\nprocedure run; begin {BODY_MARKER leaf();} s:='leaf()'; end;",
            't.s': "leaf:\n ret\nrun:\n # BODY_MARKER call leaf\n .ascii \"call leaf\"\n ret",
        }
        graph, meta = scan(self.root/'opaque', cases)
        self.assertEqual(meta['nodes'], len(cases)*2)
        self.assertFalse(graph['links'])
        self.assertFalse(meta['unresolved'])

    def test_lua_scopes(self):
        """Bind nested locals and table methods without capturing shadowed globals."""
        src = """local function leaf() end
local T = {}
function T:leaf() end
function T:run()
  if self then self:leaf() elseif not self then leaf() else leaf {} end
  local function work(leaf) leaf() end
  for i=1,2 do work() end
  repeat leaf 'x' until true
  return function() leaf() end
end
function other()
  local leaf = 42
  leaf()
  work()
  unknown:leaf()
end
"""
        graph, _ = scan(self.root/'scopes', {'t.lua': src})
        self.assertEqual(pairs(graph), [('t.lua', 4, 't.lua', i) for i in [1, 1, 1, 3, 6]])
        self.assertEqual(graph['metadata']['unresolved'], 4)

    def test_lua_tables(self):
        """Cover grouped locals, forward assignments, table constructors and nested self."""
        text = """local a,b = {},{}
local f
function a.leaf() end
function b.leaf() end
function b.run() a.leaf(); b.leaf(); f() end
f = function() end
local T = { leaf = function() end }
function T.methods:leaf() end
function T.methods:run() self:leaf(); T.leaf() end
local function outside() leaf() end
"""
        graph, _ = scan(self.root/'tables', {'t.lua': text})
        self.assertEqual(pairs(graph), [('t.lua', caller, 't.lua', callee)
                                       for caller,callee in [(5,3),(5,4),(5,6),(9,7),(9,8)]])

    def test_lua_module_boundaries(self):
        """Do not expose a nested method or the literal require string in the index."""
        files = {'client.lua': """local a=require 'utils'
local b=require 'BODY_MARKER'
local function run() a.leaf(); b.leaf() end""",
                 'utils.lua': 'local t = {nested={}}\nfunction t.nested:leaf() end\nreturn t'}
        graph, _ = scan(self.root/'modules', files)
        self.assertFalse(graph['links'])

    def test_lua_positions(self):
        """Maintain UTF-16 columns across multibyte characters, CRLF and long comments."""
        src = 'local leaf = function() end\r\n--[==[\\n ]=] BODY_MARKER\r\n]==]\r\nfunction run()\r\n  x="😀"; leaf()\r\nend'
        graph, _ = scan(self.root/'coords', {'t.lua': src})
        self.assertEqual(pairs(graph), [('t.lua', 4, 't.lua', 1)])
        self.assertEqual(graph['links'][0]['line'], 5)
        self.assertEqual(graph['links'][0]['column'], 11)

    def test_receivers(self):
        """Methods in another class with the same name must not create ambiguity."""
        cases = {
            'a.rb': 'class A\n def leaf; end\n def run; self.leaf(); end\nend\nclass B\n def leaf; end\nend',
            'a.vb': 'Class A\n Sub Leaf()\n End Sub\n Sub run()\n Me.leaf()\n End Sub\nEnd Class\nClass B\n Sub leaf()\n End Sub\nEnd Class',
            'a.ps1': 'class A {\n [void] leaf() {}\n [void] run() { $this.leaf() }\n}\nclass B {\n [void] leaf() {}\n}',
            'a.gd': 'class A:\n    func leaf(): pass\n    func run(): self.leaf()\nclass B:\n    func leaf(): pass',
            'a.ex': 'defmodule A do\n def leaf(), do: 1\n def run(), do: leaf()\nend\ndefmodule B do\n def leaf(), do: 2\nend',
        }
        graph, _ = scan(self.root/'classes', cases)
        self.assertEqual(pairs(graph), sorted((p, 4 if p=='a.vb' else 3, p, 2) for p in cases))

    def test_lua_invalid(self):
        """Discard the entire file on unclosed literals, blocks or excessive nesting."""
        malformed = ['--[=[ BODY_MARKER', 'function run() leaf()', 'x = "BODY_MARKER', 'do '*150+'end '*150]
        files = {f'{i}.lua': 'local function leaf() end\n'+s for i,s in enumerate(malformed)}
        graph, meta = scan(self.root/'bad', files)
        self.assertEqual(meta['providers']['native-lua']['errors'], len(files))
        self.assertFalse(graph['nodes'])

    def test_lua_delta(self):
        """Add, replace and delete a required Lua module. Rebuild each state independently."""
        main = "local M = require('pkg.tools')\nlocal function run() return M.leaf() end"
        initial = {'client.lua': main, 'other.lua': 'function leaf() end'}
        path = 'pkg/tools.lua'
        lib = 'local T = {}\nT.leaf = function() return 1 end\nreturn T'
        files = {}
        previous = None
        for iteration, edit in enumerate([initial, {path: lib}, {path: lib.replace('leaf', 'next')}, {path: None}]):
            target = self.root/str(iteration)
            graph, counters = scan(target, edit, previous)
            for name, text in edit.items():
                if text is None:
                    del files[name]
                else:
                    files[name] = text
            if iteration in (1, 2):
                self.assertEqual((counters['parsed'], counters['rebound'], counters['reused']), (1, 2, 1))
            self.assertEqual(pairs(graph), [('client.lua', 2, path, 2)] if iteration==1 else [])
            fresh = self.root/f'fresh-{iteration}'
            scan(fresh, dict(reversed(list(files.items()))))
            for name in ('graph.ctg', 'facts.cti'):
                self.assertEqual((target/name).read_bytes(), (fresh/name).read_bytes())
            previous = target


if __name__ == '__main__':
    BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
