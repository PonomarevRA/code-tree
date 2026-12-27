"""Recognize test discovery evidence without running user projects."""
import sys
import unittest
import embedded
import kernel


class Frameworks(unittest.TestCase):
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    graph = embedded.Embedded.graph

    def test_junit(self):
        """Distinguish JUnit markers, setup and ordinary calls from string contents."""
        source = '''import org.junit.jupiter.api.*;
import org.junit.jupiter.params.ParameterizedTest;
class Suite {
  @BeforeEach void init() {}
  @Test void run() { check(); }
  @ParameterizedTest(name="PRIVATE_MARKER") void many(int x) {}
  void check() { String s = "@Test"; }
  // @Test
  void ignored() {}
}'''
        self.start({'Suite.java': source, 'Fake.java': 'class Fake { @Test void fake() {} }'}, '--semantic')
        edges = self.graph()
        self.assertIn(('Suite.java','test_hook','init'), edges)
        self.assertIn(('Suite.java','test_case','many'), edges)
        self.assertIn(('Suite.java','test_case','run'), edges)
        self.assertIn(('run','calls','check'), edges)
        self.assertEqual(sum(k=='test_case' for _,k,_ in edges),2)
        self.edit({'Suite.java':source.replace('@Test void','void')})
        self.assertNotIn(('Suite.java','test_case','run'), self.graph())

    def test_xunit(self):
        """Include qualified attributes and rows while ignoring unrelated attributes."""
        source = '''using Xunit;
class Suite {
  [Fact] public void Single() { Helper(); }
  [Theory, InlineData(1)] public void Rows(int i) {}
  [Xunit.FactAttribute] public void Qualified() {}
  public void Helper() {}
  // [Theory]
  public void NoTest() {}
}'''
        self.start({'Suite.cs':source,'Fake.cs':'class Demo { [Fact] void Wrong(){} }'},'--semantic')
        edges = self.graph()
        self.assertEqual(sorted(t for _,k,t in edges if k=='test_case'),['Qualified','Rows','Single'])
        self.assertIn(('Single','calls','Helper'), edges)
        self.edit({'Suite.cs':source.replace('using Xunit;', '')})
        self.assertEqual([t for _,k,t in self.graph() if k=='test_case'], ['Qualified'])

    def test_pytest(self):
        """Late fixtures, active GPIO devices and nested functions share a file."""
        source = '''import pytest
from machine import Pin
def test_light(led, optional=None):
    led.on()
    def test_nested(): pass
class TestBoard:
    def test_board(self, led): pass
class Helper:
    def test_hidden(self): pass
@pytest.fixture
def led():
    return Pin(25)
'''
        self.start({'test_led.py':source,'library.py':'def test_helper(): pass'},'--semantic')
        edges = self.graph()
        self.assertEqual(sorted(t for _,k,t in edges if k=='test_case'), ['test_board','test_light'])
        self.assertIn(('test_led.py','test_fixture','led'),edges)
        self.assertIn(('test_board','uses_fixture','led'),edges)
        self.assertIn(('test_light','uses_fixture','led'),edges)
        self.assertTrue(any(t=='25' for _,_,t in edges))
        self.edit({'test_led.py':source.replace('@pytest.fixture','')})
        self.assertFalse(any(k=='uses_fixture' for _,k,_ in self.graph()))

    def test_unittest_direct_base(self):
        """Resolve explicit bases without invoking a runner or trusting file names."""
        from stream import invoke
        src = '''import unittest as u
from unittest import TestCase as Base
def live(): pass
class Runner(u.TestCase):
    def test_live(self):
        live()
        def test_nested(): pass
    def helper(self): pass
class Async(Base):
    async def test_async(self): pass
class Other:
    def test_helper(self): pass
class Shadow(TestCase):
    def test_unknown(self): pass
from vendor import TestCase as Base
class Local(Base):
    def test_local(self): pass
u = 0
class FalseCase(u.TestCase):
    def test_shadow(self): pass
'''
        overlap = '''import unittest
class TestReal(unittest.TestCase):
    def test_shared(self): pass
def test_free(): pass
'''
        self.start({'runner.py':src, 'test_overlap.py':overlap}, '--semantic')
        self.graph()
        def tests():
            """Retain the framework and detect duplicate target classifications."""
            return sorted((self.nodes[e['target']]['name'], e['name']) for e in self.edges
                          if e['relation'] == 'test_case')
        self.assertEqual(tests(), [('test_async','unittest.TestCase'),('test_free','pytest'),
                                 ('test_live','unittest.TestCase'),('test_shared','unittest.TestCase')])
        report = invoke(kernel.CLI, 'impact', self.current, '--node', 'runner.py:3:5')
        self.assertEqual(report['tests'], ['runner.py:5:9'])
        self.edit({'runner.py':src.replace('import unittest as u', 'import other as u')})
        self.graph()
        self.assertNotIn(('test_live','unittest.TestCase'), tests())
        self.edit({'runner.py':src})
        self.graph()
        self.assertIn(('test_live','unittest.TestCase'), tests())

    def test_unittest_alias_reassignment(self):
        """Follow simple imports and invalidate every assigned target before the class."""
        src = """from unittest import TestCase as Case
import vendor
Alias = Case = vendor.TestCase
class X(Case):
    def test_vendor_base(self): pass
import unittest as u
u, other = vendor, 1
class Y(u.TestCase):
    def test_vendor_module(self): pass
import unittest; import os
class Direct(unittest.TestCase):
    def test_direct(self): pass
import unittest.case as unit
class AliasCase(unit.TestCase):
    def test_submodule(self): pass
"""
        self.start({'runner.py': src}, '--semantic')
        self.assertCountEqual([t for _,k,t in self.graph() if k=='test_case'], ['test_direct','test_submodule'])
        self.edit({'runner.py': src.replace('u, other = vendor, 1','other = 1')})
        self.assertCountEqual([t for _,k,t in self.graph() if k=='test_case'],
                              ['test_direct','test_submodule','test_vendor_module'])

    def test_ambiguous_markers(self):
        """Respect package scopes, grouped attributes, alias and class fixture resolution."""
        self.start({
            'A.java':'import org.junit.jupiter.api.*; import acme.ParameterizedTest; '
                     'class A { @ParameterizedTest void wrong() {} }',
            'X.cs':'using Xunit; class X { [Trait("T","v"), Fact] void Real() {} }',
            'test_more.py':"""import pytest
@pytest.fixture(name="db")
def database(): pass
def test_db(db): pass
def test_wrong(database): pass
@pytest.fixture
def value(): pass
@pytest.mark.parametrize("value", [1])
def test_values(value): pass
class TestC:
    @pytest.fixture
    def store(self): pass
    def test_store(self,store): pass
"""}, '--semantic')
        edges = self.graph()
        self.assertNotIn(('A.java','test_case','wrong'),edges)
        self.assertIn(('X.cs','test_case','Real'),edges)
        self.assertEqual(sorted((s,t) for s,k,t in edges if k=='uses_fixture'),
                         [('test_db','database'),('test_store','store')])

    def test_net_matching(self):
        """A schematic and PCB match independently, each requires an unambiguous net."""
        circuit = '(kicad_sch (label "LED" (at 0 0 0)))'
        self.start({'hardware/a.kicad_sch': circuit,
                    'hardware/a.kicad_pcb':'(kicad_pcb (net 1 "LED"))',
                    'other/b.kicad_pcb':'(kicad_pcb (net 1 "LED"))',
                    'src/blink.ino':'void loop(){ digitalWrite(LED, HIGH); }'}, '--semantic')
        def nets():
            """Return only matched board files."""
            self.graph()
            return sorted(self.nodes[e['target']]['file'] for e in self.edges if e['relation']=='matches_net')
        self.assertEqual(nets(),['hardware/a.kicad_pcb','hardware/a.kicad_sch'])
        self.edit({'hardware/b.kicad_sch':circuit})
        self.assertEqual(nets(),['hardware/a.kicad_pcb'])
        self.edit({'hardware/a.kicad_pcb':None,'hardware/b.kicad_sch':None})
        self.assertEqual(nets(),['hardware/a.kicad_sch'])

if __name__=='__main__':
    kernel.CLI, = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
