"""C# 11/12 lexical contracts. Optional --compile invokes the installed Roslyn compiler."""
from collections import Counter
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from cache_check import rows
import stream


C11 = '''using System;
file class Leaf { public void Go() {} }
file class Sample {
    public required Leaf[] Items { get; init; }
    static void Bytes(ReadOnlySpan<byte> data) {}
    static void Bytes(string data) {}
    static void Bytes(byte[] data) {}
    void Run(Leaf[] xs) {
        Bytes("PRIVATE_MARKER"u8);
        Bytes("""raw Bytes(false)"""U8);
        Bytes("text");
        if (xs is [var first, ..]) { first.Go(); }
        if (Items is [.., Leaf last]) last.Go();
    }
}'''

PRIMARY = '''namespace Demo;
public class Service { public void Execute() {} }
public class Other { public void Execute() {} }
public class Worker(Service service, int retries = 1) {
    public void Run() { if (retries > 0) service.Execute(); }
    public void Shadow(Other service) { service.Execute(); }
}
public readonly struct Job(Service service) {
    public void Run() => service.Execute();
}
public record Request(Service Value);
public class Factory {
    public void Start(Service s) {
        var w = new Worker(s);
        var j = new Job(s);
        var r = new Request(s);
        r.Value.Execute();
    }
}'''

COLLECTIONS = '''using System;
using System.Collections.Generic;
class Collections {
    static void Choose(int[] values) {}
    static void Choose(string[] values) {}
    static void Choose(string value) {}
    static void Pack(List<int> values) {}
    static void Pack(double value) {}
    static void Count(ReadOnlySpan<int> values) {}
    static void Count(string value) {}
    static void Run(int[] rest) {
        Choose([1, 2, 3]);
        Choose(["a", "b"]);
        Choose([0, ..rest]);
        Pack([42]);
        Count([1, 2]);
    }
}'''


def compile_sources():
    """Compile positive fixtures with explicit versions, no project evaluation or package restore."""
    dotnet = shutil.which('dotnet')
    sdk = subprocess.check_output([dotnet, '--version'], text=True).strip()
    root = Path(dotnet).resolve().parent
    compiler = root / 'sdk' / sdk / 'Roslyn' / 'bincore' / 'csc.dll'
    refs = sorted((root / 'packs' / 'Microsoft.NETCore.App.Ref').glob('8.0.*/ref/net8.0'))
    with tempfile.TemporaryDirectory() as directory:
        for version, body in [('11', C11), ('12', PRIMARY), ('12', COLLECTIONS)]:
            path = Path(directory) / 'Sample.cs'
            path.write_text(body)
            subprocess.run([dotnet, compiler, '-nologo', '-target:library', '-nostdlib+',
                            '-langversion:' + version, '-out:' + str(path.with_suffix('.dll')),
                            *['-r:' + str(dll) for dll in sorted(refs[-1].glob('*.dll'))],
                            path], check=True, timeout=30)


class Modern(unittest.TestCase):
    """Compare binding targets by signature, preserving call-site multiplicity."""
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def calls(self):
        """Read public graph edges after the stream helper has verified snapshot parity."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        nodes = {node['id']: node for node in graph['nodes']}
        return Counter((nodes[e['source']]['signature'], nodes[e['target']]['signature'])
                       for e in graph['links'] if e['relation'] == 'calls')

    def test_csharp_11(self):
        """Select span overloads for UTF-8 data and type positive list-pattern captures."""
        self.step({'Example.cs': C11})
        self.assertEqual(self.calls(), {
            ('Sample.Run(Leaf[])', 'Sample.Bytes(ReadOnlySpan<byte>)'): 2,
            ('Sample.Run(Leaf[])', 'Sample.Bytes(string)'): 1,
            ('Sample.Run(Leaf[])', 'Leaf.Go()'): 2,
        })
        for row in rows(self.snapshot):
            self.assertNotIn(b'PRIVATE_MARKER', row)

    def test_pattern_boundaries(self):
        """Do not carry an element type into the else branch or treat a slice as one item."""
        self.step({'Scope.cs': '''class Leaf { public void Go() {} }
            class A {
                void Test(Leaf[] xs) {
                    if (xs is [var a, .. var tail]) { a.Go(); tail.Go(); }
                    else { a.Go(); }
                    a.Go();
                    if (xs is not [var b]) { b.Go(); }
                }
            }'''})
        self.assertEqual(self.calls(), {('A.Test(Leaf[])', 'Leaf.Go()'): 1})

    def test_utf8_negative(self):
        """UTF-8 literals cannot select array and writable Span overloads."""
        self.step({'Utf.cs': '''class Utf {
            void ArrayOnly(byte[] bytes) {}
            void Writable(Span<byte> bytes) {}
            void Run() { ArrayOnly("a"u8); Writable("b"u8); }
        }'''})
        self.assertFalse(self.calls())

    def test_primary(self):
        """Primary class and struct parameters stay lexical. Positional records expose properties."""
        self.step({'Demo.cs': PRIMARY})
        self.assertEqual(self.calls(), {
            ('Demo.Worker.Run()', 'Demo.Service.Execute()'): 1,
            ('Demo.Worker.Shadow(Other)', 'Demo.Other.Execute()'): 1,
            ('Demo.Job.Run()', 'Demo.Service.Execute()'): 1,
            ('Demo.Factory.Start(Service)', 'Demo.Worker.Worker(Service, int)'): 1,
            ('Demo.Factory.Start(Service)', 'Demo.Job.Job(Service)'): 1,
            ('Demo.Factory.Start(Service)', 'Demo.Request.Request(Service)'): 1,
            ('Demo.Factory.Start(Service)', 'Demo.Service.Execute()'): 1,
        })

    def test_primary_scope(self):
        """Explicit this, other objects and static methods cannot see a plain primary parameter."""
        self.step({'Test.cs': '''class A { public void Go() {} }
            class Worker(A a) {
                void Inside() { a.Go(); this.a.Go(); }
                static void Outside() { a.Go(); }
            }
            class Use { void Run(Worker w) { w.a.Go(); } }'''})
        self.assertEqual(self.calls(), {('Worker.Inside()', 'A.Go()'): 1})

    def test_primary_delta(self):
        """Changing a constructor and record property must rebind an unchanged caller."""
        self.flags = ['--incremental', '--segmented']
        self.step({'Use.cs': '''class Use {
            void Run(A a, Box b) { var item = new Box(a); b.Value.Go(); }
        }''', 'Lib.cs': '''class A { public void Go() {} }
            class B { public void Go() {} } record Box(A Value);'''})
        self.assertEqual(self.calls(), {('Use.Run(A, Box)', 'Box.Box(A)'): 1,
                                        ('Use.Run(A, Box)', 'A.Go()'): 1})
        self.step({'Lib.cs': self.files['Lib.cs'].replace('Box(A', 'Box(B')})
        self.assertEqual(self.calls(), {('Use.Run(A, Box)', 'B.Go()'): 1})

    def test_nested_primary(self):
        """Follow the nested converter construction pattern in Roslyn Binder_Conversions.cs."""
        self.step({'Binder.cs': '''namespace Demo;
            class Binder {
                private readonly struct Converter(Binder owner) {
                    public void Convert() {}
                }
                void Run() { var c = new Converter(this); c.Convert(); }
            }
            class Converter { public Converter(Binder owner) {} public void Convert() {} }
            '''})
        self.assertEqual(self.calls(), {
            ('Demo.Binder.Run()', 'Demo.Binder.Converter.Converter(Binder)'): 1,
            ('Demo.Binder.Run()', 'Demo.Binder.Converter.Convert()'): 1,
        })

    def test_collection_targets(self):
        """Match homogeneous elements and typed spreads to a supported collection candidate."""
        self.step({'Collections.cs': COLLECTIONS})
        self.assertEqual(self.calls(), {
            ('Collections.Run(int[])', 'Collections.Choose(int[])'): 2,
            ('Collections.Run(int[])', 'Collections.Choose(string[])'): 1,
            ('Collections.Run(int[])', 'Collections.Pack(List<int>)'): 1,
            ('Collections.Run(int[])', 'Collections.Count(ReadOnlySpan<int>)'): 1,
        })

    def test_collection_ambiguity(self):
        """Retain ambiguity for empty collections and reject impossible scalar conversions."""
        self.step({'Cases.cs': '''class Cases {
            void Pick(int[] values) {}
            void Pick(string[] values) {}
            void Scalar(int value) {}
            void Run() { Pick([]); Scalar([1]); }
        }'''})
        self.assertFalse(self.calls())


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv[1]).resolve()
    if '--compile' in sys.argv:
        compile_sources()
    unittest.main(argv=sys.argv[:1])
