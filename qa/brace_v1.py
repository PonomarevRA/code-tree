"""Compare grouped receiver bindings across C, C++, Go, Java, JS and TS."""
from collections import Counter
from pathlib import Path
import sys
import unittest

import stream


class BraceLanguages(unittest.TestCase):
    """Replay edits against a reversed-order cold build, including physical sites."""
    step = stream.Streaming.step

    def setUp(self):
        """Keep the native incremental path enabled for every test."""
        stream.Streaming.setUp(self)
        self.flags = ['--incremental', '--segmented']

    def calls(self):
        """Retain source locations and target signatures to expose duplicates."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertFalse(any(v['errors'] for v in graph['metadata']['providers'].values()))
        nodes = {n['id']: n for n in graph['nodes']}
        return Counter((nodes[e['source']]['file'], e['line'], nodes[e['target']]['signature'])
                       for e in graph['links'] if e['relation'] == 'calls')

    def test_receivers(self):
        """Keep typed, static and self bindings through parentheses only."""
        files = {
            'lib.go': 'package demo\ntype Box struct{}\nfunc (b *Box) use(){}',
            'use.go': 'package demo\nfunc run(b *Box){ ((b)).use();\nunknown(b).use() }',
            'Demo.java': 'class Demo { void use(){}\nvoid run(Demo d){ ((d)).use(); (this).use();\nunknown(d).use(); }}',
            'app.js': 'class JS { use(){}\nrun(){ ((this)).use();\nsomething(this).use(); }}',
            'app.ts': 'class TS { use(){}\nrun(box:TS){ (box)?.use();\nunknown(box).use(); }}',
            'app.cpp': 'struct Item { void use(){} };\nvoid run(){ Item box; ((box)).use();\nunknown(box).use(); }',
        }
        self.step(files)
        expected = Counter({('use.go', 2, 'Box.use(0)'): 1,
                            ('Demo.java', 2, 'Demo.use(0)'): 2,
                            ('app.js', 2, 'JS.use(0)'): 1,
                            ('app.ts', 2, 'TS.use(0)'): 1,
                            ('app.cpp', 2, 'Item.use(0)'): 1})
        self.assertEqual(self.calls(), expected)
        self.step({'lib.go': None})
        del expected['use.go', 2, 'Box.use(0)']
        self.assertEqual(self.calls(), expected)

    def test_cpp_parameters(self):
        """File order and local shadowing must not bypass parameter type checks."""
        self.step({'use.cpp': 'namespace ct { void run(const Reader& a, Reader* b) {\n'
                              'a.read(); (b)->read();\n{ auto a=other; a.read(); }\n'
                              'a.read();\nunknown(a).read(); a->read(); b.read(); }}\n'
                              'void outer(ct::Reader& r){ r.read(); }',
                   'other.cpp': 'struct Reader { void read(){} };'})
        self.assertFalse(self.calls())
        self.step({'lib.hpp': 'namespace ct { struct Reader { void read(){} }; }'})
        self.assertEqual(self.calls(), {
            ('use.cpp', 2, 'ct.Reader.read(0)'): 2,
            ('use.cpp', 6, 'ct.Reader.read(0)'): 1,
            ('use.cpp', 4, 'ct.Reader.read(0)'): 1,
        })
        self.step({'lib.hpp': None})
        self.assertFalse(self.calls())

    def test_self(self):
        """Keep explicit calls on real archive handles in the native graph."""
        src = Path(__file__).resolve().parents[1] / 'src'
        self.step({path: (src / path).read_text(encoding='utf8')
                   for path in ('archive_vacuum.cpp', 'archive/io.hpp')})
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        ids = {n['id']: n['signature'] for n in graph['nodes']}
        calls = {ids[e['target']] for e in graph['links'] if ids[e['source']] == 'ct.archive.stamp(2)'}
        self.assertTrue({'ct.archive.Handle.size(0)', 'ct.archive.Handle.sync(0)',
                         'ct.archive.Handle.write(2)'} <= calls)
        self.step({'archive/io.hpp': None})
        self.assertFalse(any('Handle.' in target for _, _, target in self.calls()))

    def test_function_designators(self):
        """A named function survives dereference. A function argument hides it."""
        source = ('int leaf(int arg){return arg;}\n'
                  'int run(){return ((*leaf))(1);}\n'
                  'int shadow(int (*leaf)(int)){return (*leaf)(1);}\n'
                  'int use(){unknown(*leaf)(1); return (*leaf)(1);}\n'
                  'int local(){int (*leaf)(int)=0;return (*leaf)(1);}')
        self.step({'test.c': source, 'test.cpp': source.replace('leaf', 'called')})
        expected = Counter({('test.c', line, 'leaf(1)'): 1 for line in (2, 4)})
        expected.update({('test.cpp', line, 'called(1)'): 1 for line in (2, 4)})
        self.assertEqual(self.calls(), expected)
        self.step({'test.c': source.replace('((*leaf))(1)', '((*leaf))()')})
        del expected['test.c', 2, 'leaf(1)']
        self.assertEqual(self.calls(), expected)


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv[1]).resolve()
    unittest.main(argv=sys.argv[:1])
