"""Check native Lua and Luau across typed scopes and source-free module edits."""
from pathlib import Path
import sys
import tempfile
import unittest

import scripts


class Luau(unittest.TestCase):
    """Assert physical declarations and call sites across both suffixes."""

    def setUp(self):
        """Give every fixture independent graph and index paths."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def calls(self, source):
        """Compare caller and target lines after requiring a clean native parse."""
        graph, meta = scripts.scan(self.root/'snapshot', {'test.luau': source})
        self.assertEqual(meta['providers'], {'native-lua': {'files': 1, 'errors': 0}})
        return [(a, b) for _, a, _, b in scripts.pairs(graph)]

    def test_generics_and_names(self):
        """Ignore identifiers used only as type arguments, while preserving parameter shadows."""
        pairs = self.calls('''local function leaf<T>(x: T): T return x end
local function run<A, B...>(x: Map<A, leaf>, cb: (leaf: A) -> A, ...: B...): A
    return leaf<<A>>(x)
end
local dispatch: Handler<A> = function(a: A) return run(a) end
local function hidden(leaf: () -> A) return leaf() end
local function finish() return dispatch(1) end''')
        self.assertEqual(pairs, [(2, 1), (5, 2), (7, 5)])

    def test_if_expression_and_statement(self):
        """An if expression can appear in a statement block and contain more conditions."""
        pairs = self.calls('''local function leaf() return 1 end
local function run(v)
    if v then
        return if v.a then leaf() else if v.b then leaf() else 0
    else
        return 2 + if v.c then leaf() elseif v.d then 4 else 5
    end
end
local function after() return leaf() end''')
        self.assertEqual(pairs, [(2, 1)]*3 + [(9, 1)])

    def test_comments_and_literals(self):
        """Opaque interpolated strings and long comments cannot close the enclosing scope."""
        pairs = self.calls('''local function leaf() end
local function run()
    local text = `BODY_MARKER end {leaf()}` -- end
    local nested = `text {`end {"}"} leaf()`}`
    --[=[ leaf() end ]=]
    leaf()
end''')
        self.assertEqual(pairs, [(2, 1)])

    def test_after_wildcard_and_varargs(self):
        """A following statement does not extend a wildcard declaration or a vararg list."""
        text = '''global <const> *
if flag then return end
local function leaf() end
local function run(...)
    local a,b = ...
    if a then leaf() end
end'''
        graph, meta = scripts.scan(self.root/'varargs', {'code.lua': text})
        self.assertEqual(meta['providers']['native-lua']['errors'], 0)
        self.assertEqual(scripts.pairs(graph), [('code.lua', 4, 'code.lua', 3)])

    def test_exported_class_in_lua(self):
        """Luau projects also store class definitions in files with a Lua suffix."""
        text = '''export open class Point
    function leaf(self) end
    function run(self) self:leaf() end
end'''
        graph, meta = scripts.scan(self.root/'export', {'class.lua': text})
        self.assertEqual(meta['providers']['native-lua']['errors'], 0)
        self.assertEqual(scripts.pairs(graph), [('class.lua', 3, 'class.lua', 2)])

    def test_typeof_context(self):
        """Only the initializer evaluates its typeof argument at runtime."""
        pairs = self.calls('''local function f() return 2 end
local function cast(): typeof(f()) return 1 end
local function calc()
    type T = typeof(f())
    local v: typeof(f()) = typeof(f())
    return v :: typeof(f())
end''')
        self.assertEqual(pairs, [(3, 1)])

    def test_signatures(self):
        """Declaration files define callable names without opening function bodies."""
        text = '''declare function expect<T>(value: T): ()
declare function run(callback: () -> ()): ()'''
        graph, meta = scripts.scan(self.root/'defs', {'test.d.lua': text})
        self.assertEqual(meta['providers']['native-lua']['errors'], 0)
        self.assertEqual([n['name'] for n in graph['nodes']], ['expect', 'run'])
        self.assertFalse(graph['links'])

    def test_class_scope(self):
        """Explicit self receivers stay inside the nearest Luau class."""
        pairs = self.calls('''open class First
    function leaf(self) end
    function run(self) self:leaf() end
end
local class Second
    function leaf(self) end
    function run(self) self:leaf() end
end''')
        self.assertEqual(pairs, [(3, 2), (7, 6)])

    def test_script_path(self):
        """Bind sibling modules, direct function returns and children of init scripts."""
        files = {
            'pkg/shared.lua': 'local T = {}\nfunction T:run<A>(a: A) end\nreturn T',
            'pkg/init.luau': 'local T = require(script.shared)\nlocal function start() T:run() end',
            'pkg/doWork.luau': 'local function work() end\nreturn work',
            'pkg/sub/entry.lua': '''local T = require(script.Parent.Parent.shared)
local f = require(script.Parent.Parent.doWork)
local function run() T:run(); f() end''',
        }
        graph, _ = scripts.scan(self.root/'full', files)
        self.assertEqual(scripts.pairs(graph), [
            ('pkg/init.luau', 2, 'pkg/shared.lua', 2),
            ('pkg/sub/entry.lua', 3, 'pkg/doWork.luau', 1),
            ('pkg/sub/entry.lua', 3, 'pkg/shared.lua', 2)])
        updated, _ = scripts.scan(self.root/'edit', {'pkg/shared.lua': None}, self.root/'full')
        del files['pkg/shared.lua']
        cold, _ = scripts.scan(self.root/'cold', files)
        self.assertEqual(scripts.pairs(updated), [('pkg/sub/entry.lua', 3, 'pkg/doWork.luau', 1)])
        self.assertEqual(updated, cold)

    def test_unknown_imports(self):
        """Computed paths, aliases of results and shadowed roots have no static target."""
        files = {
            'Lib.luau': 'return {go = function() end}',
            'Caller.luau': '''local a = require(script.Parent.Lib).get()
local b = require(script.Parent[name])
local c = require(script.Parent.Parent.Lib)
local function run(script)
    local d = require(script.Parent.Lib)
    a.go(); b.go(); c.go(); d.go()
end
local function other(require)
    local e = require(script.Parent.Lib)
    e.go()
end'''}
        graph, meta = scripts.scan(self.root/'unknown', files)
        self.assertEqual(meta['providers']['native-lua']['errors'], 0)
        self.assertFalse(graph['links'])


if __name__ == '__main__':
    scripts.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
