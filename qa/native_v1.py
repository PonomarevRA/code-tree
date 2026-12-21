"""Targeted call and SQL contracts for native providers in the first release."""
from pathlib import Path
import sys
import unittest

import kernel
from stream import invoke

GROUPED = {
    'run.py': 'def leaf(): pass\ndef run(): return ((leaf))()',
    'run.lua': 'local function leaf() end\nlocal function run() return (leaf)() end',
    'run.R': 'leaf <- function() { 1 }\nrun <- function() { (leaf)() }',
    'run.swift': 'func leaf() {}\nfunc run() { (leaf)() }',
    'run.rs': 'fn leaf(){} fn run(){(leaf)();}',
    'run.dart': 'int leaf() => 1; int run() {return (leaf)();}',
}
RECEIVERS = {
    's.cs': 'class A {public void leaf(){} static void run(A x){x!.leaf();} }',
    's.rs': 'struct A {} impl A { fn leaf(&self){} } fn run(x: &A){x.leaf();}',
    's.kt': 'class A { fun leaf(){} }\nfun run(x: A?){x!!.leaf()}',
    's.php': '<?php class A { public function leaf(){} } function run(?A $x){ $x?->leaf(); }',
    's.swift': 'struct A { func leaf() {} }\nfunc run(_ x: A?){x!.leaf()}',
    's.dart': 'class A { void leaf(){} } void run(A? x){x!.leaf();}',
    's.scala': 'class A { def leaf() = 1 }\nobject B { def run(x: A) = x.leaf() }',
    's.groovy': 'class A { def leaf() {} }\nclass B { def run(A x) { x?.leaf() } }',
}


class NativeV1(unittest.TestCase):
    """Compare every incremental revision to a byte-identical full build."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def check_calls(self, expected):
        """Count only genuine calls to the expected declaration in the same file."""
        g = invoke(kernel.CLI, 'export', self.current)
        nodes = {n['id']: n for n in g['nodes']}
        self.assertTrue(all(not p['errors'] for p in g['metadata']['providers'].values()))
        found = []
        for link in g['links']:
            source = nodes[link['source']]
            target = nodes[link['target']]
            if link['relation'] == 'calls' and target['name'] == 'leaf':
                self.assertEqual(source['file'], target['file'])
                self.assertEqual(source['name'], 'run')
                found.append(source['file'])
        self.assertCountEqual(found, list(expected))

    def test_grouped(self):
        """A parenthesized name is callable, a function argument has no such guarantee."""
        self.start(GROUPED, '--segmented', '--semantic')
        self.check_calls(GROUPED)
        self.edit({k: v.replace('(leaf)', 'factory(leaf)') for k, v in GROUPED.items()})
        self.check_calls([])
        self.edit(GROUPED)
        self.check_calls(GROUPED)

    def test_receivers(self):
        """A typed parameter cannot bind to a method on a different nominal type."""
        self.start(RECEIVERS, '--segmented', '--semantic')
        self.check_calls(RECEIVERS)
        self.edit({k: v.replace(' A ', ' Other ') for k, v in RECEIVERS.items()})
        self.check_calls([])
        self.edit({k: v.replace('x', 'unknown', 1) for k, v in RECEIVERS.items()})
        self.check_calls([])
        self.edit(RECEIVERS)
        self.check_calls(RECEIVERS)

    def test_python_attributes(self):
        """Grouping keeps the instance as receiver. Call results stay dynamic."""
        source = 'class A:\n def leaf(self): pass\n def run(self): return ((self.leaf))()'
        self.start({'a.py': source}, '--semantic')
        self.check_calls(['a.py'])
        self.edit({'a.py': source.replace('((self.leaf))','factory(self.leaf)')})
        self.check_calls([])

    def test_python_module_calls(self):
        """Bind import-time sites to the module, preserve order, and rebind after changes."""
        caller = ('from startup import configure\n'
                  'configure()\n'
                  'if enabled:\n'
                  '    configure()\n'
                  'def entry(): return later()\n'
                  'later()\n'
                  'def later(): pass\n'
                  'later()\n'
                  'class Shell:\n'
                  '    configure()\n'
                  'deferred = lambda: configure()\n')
        self.start({'main.py': caller, 'startup.py': 'def configure(): pass\n'}, '--semantic', '--segmented')

        def call_facts(graph):
            nodes = {node['id']: node for node in graph['nodes']}
            self.assertEqual(sum(node['kind'] == 'module' and node['file'] == 'main.py'
                                 for node in nodes.values()), 1)
            return [(nodes[edge['source']]['name'], nodes[edge['target']]['name'], edge['line'])
                    for edge in graph['links'] if edge['relation'] == 'calls']

        first = invoke(kernel.CLI, 'export', self.current)
        self.assertTrue(first['metadata']['pythonModuleCalls'])
        self.assertEqual(first['metadata']['unresolved'], 1)
        self.assertCountEqual(call_facts(first), [
            ('main.py', 'configure', 2), ('main.py', 'configure', 4),
            ('entry', 'later', 5), ('main.py', 'later', 8),
        ])
        self.edit({'startup.py': 'def missing(): pass\n'})
        second = invoke(kernel.CLI, 'export', self.current)
        self.assertEqual(second['metadata']['unresolved'], 3)
        self.assertCountEqual(call_facts(second), [('entry', 'later', 5), ('main.py', 'later', 8)])
        self.edit({'startup.py': 'def configure(): pass\n'})
        self.assertEqual(invoke(kernel.CLI, 'export', self.current), first)

    def test_sql_modifiers(self):
        """Recover both relation and function, excluding the SQL syntax words."""
        sources = {'q.sql': 'SELECT * FROM ONLY (app.ref), LATERAL app.fetch();',
                   'schema.sql': 'CREATE TABLE app.ref (id int); CREATE FUNCTION app.fetch() '
                                 'RETURNS int AS $$ SELECT 1; $$ LANGUAGE SQL;'}
        self.start(sources, '--semantic')
        g = invoke(kernel.CLI, 'export', self.current)
        self.assertCountEqual([(e['relation'], e['name']) for e in g['links']],
                              [('reads', 'app.ref'), ('calls', 'app.fetch')])
        self.assertEqual(g['metadata']['unresolved'], 0)
        self.edit({'schema.sql': None})
        self.assertEqual(invoke(kernel.CLI, 'export', self.current)['links'], [])


if __name__ == '__main__':
    kernel.CLI = Path(sys.argv.pop(1)).resolve()
    unittest.main()
