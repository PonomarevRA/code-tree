"""Native call targets from CPython context managers and Roslyn parser helpers."""
from collections import Counter
from pathlib import Path
import sys
import unittest

import stream


class CompilerCases(unittest.TestCase):
    """Check named sites and compare updates with independent full builds."""
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def check_graph(self, changes, calls, missing=()):
        """Compare caller and callee signatures, unresolved names and multiplicity."""
        self.step(changes)
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        nodes = {node['id']: node for node in graph['nodes']}
        actual = Counter((nodes[e['source']]['signature'], nodes[e['target']]['signature'])
                         for e in graph['links'] if e['relation'] == 'calls')
        self.assertEqual(actual, Counter(calls))
        unresolved = Counter(r['name'] for n in nodes.values() for r in n.get('unresolved', []))
        self.assertEqual(unresolved, Counter(missing))

    def test_contextlib(self):
        """A later explicit import wins over a star import, including an alias."""
        body = '''from _ast import *
from contextlib import contextmanager as cm
class Writer:
    def write(self): pass
    @cm
    def block(self):
        self.write()
        yield
    def visit(self):
        with self.block(): pass
'''
        self.check_graph({'writer.py': body}, [('Writer.visit()', 'Writer.block()'),
                                               ('Writer.block()', 'Writer.write()')])
        self.check_graph({'writer.py': body.replace('class Writer:', 'from other import *\nclass Writer:')},
                         [], ['block', 'write'])

    def test_qualified_contextlib(self):
        """Recognize an async context manager without granting arbitrary decorators access."""
        body = '''import contextlib as lib
class Reader:
    @lib.asynccontextmanager
    async def scope(self): yield
    async def run(self):
        async with self.scope(): pass
'''
        self.check_graph({'reader.py': body}, [('Reader.run()', 'Reader.scope()')])
        for replacement in ('@lib.contextmanager', '@custom\n    @lib.asynccontextmanager',
                            'lib = unknown\n    @lib.asynccontextmanager', '@lib.asynccontextmanager()'):
            self.check_graph({'reader.py': body.replace('@lib.asynccontextmanager', replacement)},
                             [], ['scope'])

    def test_escaped_receiver(self):
        """Distinguish @this from this and suppress static lambda pseudo-invocations."""
        self.flags = ['--incremental']
        body = '''class Worker { public void Run() {} }
class Parser {
    void Run() {}
    void Use(System.Func<int,int> f) {}
    void Visit(Worker @this) {
        @this.Run();
        this.Run();
        Use(static (n) => n);
        static void Forward(Worker @this) { @this.Run(); }
    }
}'''
        self.check_graph({'Parser.cs': body}, [('Parser.Visit(Worker)', 'Worker.Run()'),
                                               ('Parser.Visit(Worker)', 'Parser.Run()'),
                                               ('Parser.Visit(Worker)', 'Parser.Use(System.Func<int,int>)'),
                                               ('Parser.Forward(Worker)', 'Worker.Run()')])
        self.check_graph({'Parser.cs': body.replace('Worker @this', 'dynamic @this')},
                         [('Parser.Visit(dynamic)', 'Parser.Run()'),
                          ('Parser.Visit(dynamic)', 'Parser.Use(System.Func<int,int>)')], ['Run', 'Run'])

    def test_escaped_keywords(self):
        """Keep escaped reserved words distinct while normalizing ordinary names."""
        self.check_graph({'Keywords.cs': '''class Parser {
            void @static() {}
            void Read() {}
            void Parse() { @Read(); @static(); var s = @"@Read()"; }
        }'''}, [('Parser.Parse()', 'Parser.Read()'), ('Parser.Parse()', 'Parser.@static()')])

    def test_siblings(self):
        """Later, recursive and constrained local functions stay within the declaring method."""
        body = '''class Parser {
    void Parse() {
        Walk();
        bool? Walk() => Match(1) || Walk() == true;
        bool Match<T>(T value) where T : struct { return true; }
    }
    void Other() { Match(1); }
}'''
        self.check_graph({'Parser.cs': body}, [('Parser.Parse()', 'Parser.Walk()'),
                                               ('Parser.Walk()', 'Parser.Walk()'),
                                               ('Parser.Walk()', 'Parser.Match<T>(T)')], ['Match'])

    def test_block_scope(self):
        """Differentiate same-signature calls by declaration coordinates across block exits."""
        self.flags = ['--incremental', '--segmented']
        source = """class Parser {
    void Check() {}
    void Parse(bool flag) {
        if (flag) { bool? Check() => true; Check(); }
        Check();
        if (!flag) { Check(); bool? Check() => false; }
    }
}"""
        for body, expected in [(source, [(4, 4), (5, 2), (6, 6)]),
                               (source.replace('bool? Check() => true;', ''), [(4, 2), (5, 2), (6, 6)])]:
            self.step({'Parser.cs': body})
            graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
            lines = {n['id']: n['line'] for n in graph['nodes']}
            sites = [(e['line'], lines[e['target']]) for e in graph['links'] if e['relation'] == 'calls']
            self.assertCountEqual(sites, expected)

    def test_local_boundaries(self):
        """Do not capture nonstatic siblings across static boundaries or leak inner blocks."""
        self.check_graph({'Test.cs': '''class Parser {
            static void Check() {}
            void Parse() {
                void Check() {}
                if (flag) { void Inner() {} }
                static void Visit() { Check(); Inner(); }
                void Shadow(System.Action Check) { Check(); Inner(); }
            }
        }'''}, [], ['Check', 'Check', 'Inner', 'Inner'])


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
