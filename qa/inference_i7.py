"""End-to-end contracts for structural discovery, receiver binding and calibration."""
from pathlib import Path
import sys
import tempfile
import unittest
from stream import frames, invoke


class Evidence(unittest.TestCase):
    def setUp(self):
        """Work with immutable snapshots and exercise the public CLI."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def build(self, files):
        """Include a persisted profile and secondary indexes in every case."""
        path = self.root / 'base'
        invoke(CLI, 'stream', path, '--probabilistic', '--incremental', '--segmented',
               data=b''.join(frames(files)))
        return path

    def test_unknown_pair(self):
        """Learn a new pair across files, then withdraw it after one deletion."""
        first = 'craft pick(x) dawn\n  emit x\ndusk'
        second = 'craft save(x) dawn\n  emit pick(x)\ndusk'
        files = {'first.opaqueq': first, 'second.opaqueq': second, 'other.zx': second,
                 'skip.opaqueq': 'craft skip(x) dawn\n  emit pick(x)\nother'}
        path = self.build(files)
        groups = invoke(CLI, 'profile', path)['profiles']
        group = next(g for g in groups if g['language'] == 'opaqueq')
        self.assertEqual([(r['pattern'], r['support']) for r in group['rules']
                          if r['pattern']=='pair dawn dusk'], [('pair dawn dusk', 2)])
        self.assertEqual([e['name'] for e in group['links']], ['pick'])
        self.assertTrue(group['links'][0]['crossFile'])
        self.assertFalse(invoke(CLI, 'export', path)['links'])
        delta = self.root / 'next'
        invoke(CLI, 'update', path, delta, data=b''.join(frames({'first.opaqueq': None})))
        self.assertTrue(invoke(CLI, 'verify', delta)['verified'])
        for group in invoke(CLI, 'profile', delta)['profiles']:
            self.assertFalse(group['nodes'])
            self.assertFalse(group['links'])

    def test_receiver(self):
        """A method on another owner and a shadowed receiver are both excluded."""
        text = ('func (p *A) work(x int) int { return x }\n'
                'func (p *B) work(x int) int { return x }\n'
                'func (p *A) send(x int) int { return p.work(x) }\n'
                'func (p *B) send(x int) int { return p.work(x) }\n'
                'func (p *C) send(x int) int { return p.work(x) }\n'
                'func (p *A) bad(x int) { other.work(x) }')
        path = self.build({'m.xxx': text})
        links = invoke(CLI, 'profile', path)['profiles'][0]['links']
        self.assertEqual([(e['line'],e['targetLine']) for e in links], [(3,1),(4,2)])

    def test_calibration(self):
        """Pool non-monotone bins, respect thresholds, and preserve structural scores."""
        path = self.build({'m.xxx': 'fn leaf(x){ return x; } fn run(){ leaf(1); }'})
        label = self.root/'test.cal'
        label.write_text('CTCAL1\n0.1 1\n0.65 0\n')
        args = ('profile', path, '--calibration', label)
        edge = invoke(CLI, *args)['profiles'][0]['links'][0]
        self.assertEqual(edge['confidence'], .5)
        raw = invoke(CLI, 'profile', path)['profiles'][0]['links'][0]
        self.assertEqual(raw['confidence'], edge['structuralConfidence'])
        self.assertFalse(invoke(CLI, *args, '--min-confidence', '.51')['profiles'][0]['links'])
        for bad in ['', 'CTCAL1\n', 'CTCAL1\n0.5 2', 'CTCAL1\nnan 0', 'CTCAL1\n1.5 1']:
            label.write_text(bad)
            invoke(CLI, *args, fail=True)

    def test_comments(self):
        """A postfix decrement keeps the rest of a condition, a full comment stays opaque."""
        text = ('fn work(x) { return x; }\nfn run(n) { while(n-- > 0) { work(n); }\n'
                '  -- work(999)\n  value = %[bad (]; }')
        path = self.build({'mod.opaqueq': text})
        self.assertEqual([e['line'] for e in invoke(CLI, 'export', path)['links']], [2])

    def test_python_grouping(self):
        """Group a callable without treating factory(callback)() as a callback invocation."""
        text = ('def inc(n): return n + 1\ndef make(n): return n\n'
                'def run(x):\n    (inc)(x)\n    make(inc)(x)\n    return (inc)(x)')
        path = self.build({'sample.py': text})
        graph = invoke(CLI, 'export', path)
        names = {n['id']:n['name'] for n in graph['nodes']}
        self.assertEqual(sorted((e['line'], names[e['target']]) for e in graph['links']),
                         [(4, 'inc'), (5, 'make'), (6, 'inc')])


if __name__ == '__main__':
    CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
