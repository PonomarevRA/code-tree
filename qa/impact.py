"""Check reverse impact against full exports, immutable updates and packed graphs."""
import sys
import unittest

import kernel
from stream import invoke


PYTHON = {
    'src.py': '''def leaf(): return loop()
def loop(): return leaf()
def other(): pass
''',
    'test_graph.py': '''import pytest
from src import leaf, loop
@pytest.fixture
def data(): return loop()
def test_fixture(data): pass
def direct(): return leaf()
def test_route(): direct(); loop()
def test_dupe(): leaf(); leaf()
def test_no(): pass
''',
}

SUITES = {
    'Suite.java': '''import org.junit.jupiter.api.*;
class Suite {
    @Test void run() { check(); }
    void check() { Target.go(); }
    @Test void skip() {}
}''',
    'Target.java': 'class Target { static void go() {} }',
    'Suite.cs': '''using Xunit;
class Suite {
    [Fact] public void Run() { Check(); }
    public void Check() { Target.Go(); }
    [Theory] void Skip() {}
}''',
    'Target.cs': 'class Target { public static void Go() {} }',
}


def distances(links, seeds):
    """
    Relax exported links until stable, independent of reverse pages and queue order.

    Return shortest distances to seeds across forward links. A cycle
    cannot prolong the loop once all labels have reached their minima.
    """
    depth = dict.fromkeys(seeds, 0)
    while True:
        changed = False
        for edge in links:
            if edge['relation'] in ('test_case', 'test_hook', 'test_fixture'):
                continue
            caller, callee = edge['source'], edge['target']
            if callee not in depth:
                continue
            distance = depth[callee] + 1
            if caller not in depth or distance < depth[caller]:
                depth[caller] = distance
                changed = True
        if not changed:
            return depth


class Impact(unittest.TestCase):
    """Exercise the CLI on graphs created without a source tree."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def check_report(self, snapshot, selector, *keys, missing=()):
        """
        Require exact distances, test labels, provenance and no duplicate rows.

        Use selector to interpret keys in snapshot. Require the given missing
        paths and return the complete report for fixture-specific assertions.
        """
        args = [arg for key in keys for arg in (selector, key)]
        result = invoke(kernel.CLI, 'impact', snapshot, *args)
        self.assertEqual(result['status'], 'complete')
        self.assertCountEqual(result['missing'], missing)
        graph = invoke(kernel.CLI, 'export', snapshot)
        nodes = {n['id']: n for n in graph['nodes']}
        field = 'file' if selector == '--file' else 'id'
        seeds = [key for key, node in nodes.items() if node[field] in keys]
        depth = distances(graph['links'], seeds)
        cases = {e['target'] for e in graph['links'] if e['relation'] == 'test_case'}
        links = {(e['source'], e['target'], e['relation']) for e in graph['links']}
        rows = result['rows']
        self.assertCountEqual([r['id'] for r in rows], depth.keys())
        self.assertCountEqual(result['tests'], cases.intersection(depth))
        self.assertEqual(result['visitedEdges'], sum(e['target'] in depth for e in graph['links']))
        for row in rows:
            key = row['id']
            self.assertIs(row['test'], key in cases)
            self.assertEqual(row['depth'], depth[key])
            for label in ('file', 'name', 'kind'):
                self.assertEqual(row[label], nodes[key][label])
            via = row['via']
            if not depth[key]:
                self.assertIsNone(via)
                continue
            self.assertEqual(via['source'], key)
            self.assertEqual(depth[via['target']], depth[key] - 1)
            self.assertIn((key, via['target'], via['relation']), links)
        return result

    def test_cycle_and_parallel_sites(self):
        """
        Keep both call sites in the cost and a single shortest path per caller.
        """
        self.start(PYTHON, '--semantic', '--segmented')
        report = self.check_report(self.current, '--node', 'src.py:1:5')
        self.assertEqual({r['name']: r['depth'] for r in report['rows']}, {
            'leaf': 0, 'loop': 1, 'data': 2, 'test_fixture': 3,
            'direct': 1, 'test_route': 2, 'test_dupe': 1,
        })
        self.assertCountEqual(report['tests'], ['test_graph.py:5:5', 'test_graph.py:7:5',
                                                'test_graph.py:8:5'])
        roots = self.check_report(self.current, '--node', 'src.py:1:5', 'src.py:2:5')
        self.assertEqual(next(r['depth'] for r in roots['rows'] if r['name'] == 'test_route'), 1)

    def test_file_roots(self):
        """
        Trace two distinct frameworks without adding unrelated tests in the same suites.
        """
        self.start(SUITES, '--semantic')
        report = self.check_report(self.current, '--file', 'Target.java', 'Target.cs')
        self.assertCountEqual([r['name'] for r in report['rows'] if r['test']], ['run', 'Run'])
        partial = self.check_report(self.current, '--file', 'Target.java', 'absent.cs',
                                    missing=['absent.cs'])
        self.assertEqual([r['name'] for r in partial['rows'] if r['test']], ['run'])

    def test_paths_without_semantic_markers(self):
        """
        Match whole paths and never infer test status from the function name alone.
        """
        source = 'def f(): pass\ndef test_use(): f()'
        self.start({'a/test_util.py': source, 'b/test_util.py': source})
        result = self.check_report(self.current, '--file', 'a/test_util.py')
        self.assertFalse(result['tests'])
        self.assertCountEqual([r['id'] for r in result['rows']],
                              ['a/test_util.py:1:5', 'a/test_util.py:2:5'])

    def test_two_revisions(self):
        """
        Recover lost test coverage from the original graph after call and file removal.
        """
        self.start(PYTHON, '--semantic', '--segmented')
        before = self.current
        self.edit({'test_graph.py': PYTHON['test_graph.py'].replace('leaf(); leaf()', 'pass')})
        updated = self.current
        self.edit({'src.py': None})
        removed = self.check_report(self.current, '--file', 'src.py', missing=['src.py'])
        self.assertFalse(removed['rows'])
        old = self.check_report(before, '--file', 'src.py')
        new = self.check_report(updated, '--file', 'src.py')
        self.assertEqual(set(old['tests']) - set(new['tests']), {'test_graph.py:8:5'})
        self.assertEqual(len(new['tests']), 2)

    def test_archive(self):
        """
        Read one pinned generation and match the same graph stored as a directory.
        """
        self.start(PYTHON, '--semantic', '--segmented')
        packed = self.root / 'impact.cta'
        invoke(kernel.CLI, 'pack', self.current, packed)
        before = packed.read_bytes()
        report = self.check_report(packed, '--file', 'src.py')
        self.assertEqual(report, invoke(kernel.CLI, 'impact', self.current, '--file', 'src.py'))
        self.assertEqual(packed.read_bytes(), before)

    def test_budget(self):
        """
        Include test discovery links in the limit and report a cut traversal explicitly.
        """
        self.start({'test_limit.py': 'def target(): pass\ndef test_use(): target()'}, '--semantic')
        args = (kernel.CLI, 'impact', self.current, '--node', 'test_limit.py:1:5', '--budget')
        short = invoke(*args, '1')
        self.assertEqual(short['status'], 'budget-exhausted')
        self.assertEqual(short['visitedEdges'], 1)
        exact = invoke(*args, '2')
        self.assertEqual(exact['status'], 'complete')
        self.assertEqual(exact['visitedEdges'], 2)
        self.assertEqual(invoke(*args, '100000'), exact)
        invoke(*args, '100001', fail=True)
        self.assertEqual(exact['tests'], ['test_limit.py:2:5'])

    def test_invalid(self):
        """
        Reject absent IDs and invalid requests without modifying the graph.
        """
        self.start(PYTHON, '--semantic')
        key = 'src.py:1:5'
        before = invoke(kernel.CLI, 'export', self.current)
        for args in [('--node', 'src.py:99:5'), ('--node', key, '--file', 'src.py'),
                     ('--file',), ('--node',), ('--node', key, '--budget', '0'),
                     ('--file', 'src.py', '--budget', 'x')]:
            with self.subTest(args=args):
                invoke(kernel.CLI, 'impact', self.current, *args, fail=True)
        self.assertEqual(invoke(kernel.CLI, 'export', self.current), before)


if __name__ == '__main__':
    kernel.CLI, = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
