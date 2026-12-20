"""Local inheritance and interface requirements in source-free snapshots."""
import sys
import unittest

import stream


class Rounds(unittest.TestCase):
    """Replay edits against a fresh graph and index after every change."""

    step = stream.Streaming.step

    def setUp(self):
        """Keep both versions in a private temporary directory."""
        stream.Streaming.setUp(self)

    def graph(self, files):
        """Export the verified graph after an initial stream or delta."""
        self.step(files)
        return stream.invoke(stream.BINARY, 'export', self.snapshot)

    def test_python_visitor(self):
        """CPython's visitor pattern needs both inherited and overridden methods."""
        source = """from _ast import *
class Visitor:
    def visit(self, node): pass
class Transform(Visitor):
    def walk(self, node): self.visit(node)
class Unparser(Transform):
    def visit(self, node): pass
    def traverse(self, node):
        self.visit(node)
        super().visit(node)
"""
        graph = self.graph({'visitors.py': source})
        names = {n['id']: n['signature'] for n in graph['nodes']}
        self.assertEqual([(e['line'], names[e['target']]) for e in graph['links']],
                         [(5, 'Visitor.visit()'), (9, 'Unparser.visit()'), (10, 'Visitor.visit()')])
        changed = source.replace('class Transform(Visitor):', 'class Transform(Visitor):\n    visit = None')
        graph = self.graph({'visitors.py': changed})
        self.assertEqual([e['line'] for e in graph['links']], [10])

    def test_python_ambiguous(self):
        """Do not guess an MRO, dynamic receiver, or shadowed builtin."""
        source = """class A:
    def go(self): pass
class B(A, Other):
    def x(self): super().go(); self.go()
class C(A):
    def y(self, super): super().go()
    def z(self): factory.super().go()
    def w(self):
        def nested(): super().go()
from package import *
class D(A):
    def t(self): self.go()
"""
        self.assertFalse(self.graph({'uncertain.py': source})['links'])

    def test_requirements(self):
        """Default bodies remain separate from adjacent abstract declarations."""
        files = {
            'api.rs': 'trait Api { fn read(&self); fn call(&self) { self.read(); } }',
            'api.kt': 'interface Api { fun read(): Int\nval x: Int get() = read()\nfun call() = read()\nfun last(): Unit }',
            'api.scala': 'trait Api { def read(): Int\ndef call(): Int = read() }',
            'api.php': '<?php interface Api { public function read(): int; }',
        }
        graph = self.graph(files)
        self.assertCountEqual([(n['file'], n['name']) for n in graph['nodes']],
                              [(path, 'read') for path in files] +
                              [(path, 'call') for path in files if path != 'api.php'] +
                              [('api.kt', 'last')])
        names = {n['id']: n['name'] for n in graph['nodes']}
        self.assertTrue(graph['links'])
        for edge in graph['links']:
            self.assertEqual((names[edge['source']], names[edge['target']]), ('call', 'read'))
        graph = self.graph({'api.rs': 'fn read();\nfn call() { read(); }'})
        self.assertEqual([n['name'] for n in graph['nodes'] if n['file'] == 'api.rs'], ['call'])

    def test_lua_returned_table(self):
        """Only the direct fields of a module's final return table are public."""
        files = {
            'lib.lua': 'return { scan = function() end, hidden = { nested = function() end } };',
            'run.lua': "local lib = require 'lib'\nlocal function run() lib.scan(); lib.nested() end",
        }
        graph = self.graph(files)
        self.assertEqual([e['name'] for e in graph['links']], ['scan'])
        graph = self.graph({'lib.lua': 'return ({ scan = function() end }).other'})
        self.assertFalse(graph['links'])

    def test_ruby_writer(self):
        """An adjacent equals in a method name differs from an endless reader."""
        source = """class Box
  def read() = 1
  def value = read()
  def value=(item)
    read()
  end
  def update
    value = 4
    self.value = value
    self.value()
  end
end
"""
        graph = self.graph({'box.rb': source})
        names = {n['id']: n['name'] for n in graph['nodes']}
        self.assertCountEqual([(names[e['source']], names[e['target']]) for e in graph['links']],
                              [('value', 'read'), ('value=', 'read'),
                               ('update', 'value='), ('update', 'value')])

    def test_rust_implementation(self):
        """A trait implementation does not publish methods as inherent methods."""
        source = """struct Item;
trait Api { fn read(&self); fn call(&self); }
impl Api for Item {
    fn read(&self) {}
    fn call(&self) { self.read(); }
}
impl Item { fn read(&self) {} fn use_item(&self) { self.read(); } }
"""
        graph = self.graph({'impl.rs': source})
        names = {n['id']: n['signature'] for n in graph['nodes']}
        self.assertCountEqual([(names[e['source']], names[e['target']]) for e in graph['links']],
                              [('<Item as Api>#call(0)', 'Item#read(0)'),
                               ('Item#use_item(0)', 'Item#read(0)')])
        graph = self.graph({'impl.rs': source.split('impl Item')[0]})
        names = {n['id']: n['signature'] for n in graph['nodes']}
        self.assertEqual([names[e['target']] for e in graph['links']], ['<Item as Api>#read(0)'])

    def test_ruby_assignment_before_complement(self):
        """A spaced complement starts the RHS, whereas =~ reads a value."""
        source = """class Box
  def value() = 'abc'
  def value=(v)
    @value = v
  end
  def update(v)
    self.value = ~v
    self.value =~ /x/
  end
end
"""
        graph = self.graph({'box.rb': source})
        names = {n['id']: n['name'] for n in graph['nodes']}
        self.assertEqual([(e['line'], names[e['target']]) for e in graph['links']],
                         [(7, 'value='), (8, 'value')])
        graph = self.graph({'box.rb': source.replace('= ~v', '=~ /x/')})
        names = {n['id']: n['name'] for n in graph['nodes']}
        self.assertEqual([names[e['target']] for e in graph['links']], ['value', 'value'])

    def test_rust_associated_function(self):
        """A static associated function can shadow Self::read but not self.read."""
        source = """struct Item;
trait Api { fn read(&self); fn call(&self); }
impl Api for Item {
    fn read(&self) {}
    fn call(&self) {
        self.read();
        Self::read();
    }
}
impl Item { fn read() {} }
"""
        graph = self.graph({'impl.rs': source})
        names = {n['id']: n['signature'] for n in graph['nodes']}
        self.assertEqual([(e['line'], names[e['target']]) for e in graph['links']],
                         [(6, '<Item as Api>#read(0)'), (7, 'Item#read(0)')])
        changed = source.replace('fn read()', "fn read<'a>(&'a self)").replace('Self::read();', '')
        graph = self.graph({'impl.rs': changed})
        names = {n['id']: n['signature'] for n in graph['nodes']}
        self.assertEqual([names[e['target']] for e in graph['links']], ['Item#read(0)'])


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
