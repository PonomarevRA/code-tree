"""Run an agent-style CLI consumer against byte, site and row boundaries."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile
import unittest

from stream import frames, invoke


class QueryPages(unittest.TestCase):
    def setUp(self):
        """
        Give each CLI query an immutable private graph and a fresh cursor namespace.
        """
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.graph = Path(work.name) / 'graph'

    def build(self, source, name='x.py'):
        """
        Stream one Python source into a segmented graph and return the public export.
        """
        invoke(CLI, 'stream', self.graph, '--semantic', '--incremental', '--segmented',
               data=b''.join(frames({name: source})))
        return invoke(CLI, 'export', self.graph)

    def fixture(self, count, edges):
        """
        Publish exact directed edges over count nodes through the motifs test helper.
        """
        lines = [str(count)] + [f'{a} {b}' for a, b in edges]
        subprocess.run([CLI.with_name('motifs-fixture'), self.graph], input='\n'.join(lines),
                       text=True, check=True, timeout=15)

    def pages(self, *args, cap=4096, sites=1024):
        """
        Pass back only the advertised token, checking raw stdout before decoding.
        Detect repeated cursors, split UTF-8 and counters that omit unbound sites.
        """
        command = [CLI, *args, '--max-bytes', str(cap), '--max-sites', str(sites)]
        seen = set()
        continuation = []
        while True:
            raw = subprocess.check_output(command + continuation, timeout=15)
            self.assertLessEqual(len(raw), cap)
            self.assertTrue(raw.endswith(b'\n'))
            page = json.loads(raw.decode('utf-8'))
            self.assertLessEqual(page['scanned'], sites)
            self.assertEqual(page['scanned'], page['resolved'] + page['unresolved'])
            self.assertEqual(page['complete'], not page['truncated'])
            self.assertEqual(page['complete'], page['stopReason'] is None)
            yield page
            token = page['nextCursor']
            if token is None:
                return
            self.assertTrue(page['truncated'])
            self.assertNotIn(token, seen)
            seen.add(token)
            continuation = ['--cursor', token]

    def test_nested_agent_replay(self):
        """
        Reassemble all 5,000 unresolved sites with a one-row limit. Each fragment
        carries its original declaration so an agent can merge it by id.
        """
        body = ''.join(f'    external{i}()\n' for i in range(5000))
        graph = self.build(f'def caller():\n{body}def end(): pass\n')
        args = ('search', self.graph, 'caller', '--limit', '1')
        legacy = invoke(CLI, *args)
        self.assertEqual(set(legacy), {'rows', 'truncated'})
        self.assertEqual(legacy['rows'], [graph['nodes'][0]])
        expected = legacy['rows'][0]
        self.assertEqual(len(expected['unresolved']), 5000)
        pages = list(self.pages(*args, cap=16384, sites=300))
        self.assertGreater(len(pages), 1)
        self.assertTrue(pages[-1]['complete'])
        sites = []
        for page in pages:
            self.assertEqual(len(page['rows']), 1)
            row = page['rows'][0]
            self.assertEqual(row['id'], expected['id'])
            self.assertEqual(len(row['unresolved']), page['unresolved'] - page['deferred'])
            sites.extend(row['unresolved'])
        self.assertEqual(sites, expected['unresolved'])
        path = ('path', self.graph, 'x.py:1:5', 'x.py:5002:5', '--budget', '1')
        self.assertEqual(invoke(CLI, *path), {'status': 'no-path', 'examined': 0, 'path': None})
        limited, = self.pages(*path, sites=1)
        self.assertEqual((limited['status'], limited['unresolved'], limited['complete']),
                         ('site-budget-exhausted', 1, False))
        full, = self.pages(*path, sites=5000)
        self.assertEqual((full['status'], full['scanned'], full['complete']), ('no-path', 5000, True))

    def test_utf8_empty_key_and_archive(self):
        """
        An empty key includes every row. Merge split records with resolved calls
        on each side of unresolved calls. Include UTF-8 and JSON escapes in paths.
        """
        graph = self.build('def alpha(): beta(); missing(); beta(); unknown()\ndef beta(): pass\n',
                           'путь/🔎"test.py')
        archive = self.graph.with_suffix('.cta')
        invoke(CLI, 'pack', self.graph, archive)
        pages = list(self.pages('search', archive, '', '--limit', '1', sites=1, cap=650))
        self.assertIn('limit', [p['stopReason'] for p in pages])
        self.assertIn('sites', [p['stopReason'] for p in pages])
        self.assertEqual(sum(p['resolved'] for p in pages), 2)
        rows = {}
        for page in pages:
            for part in page['rows']:
                if part['id'] not in rows:
                    rows[part['id']] = part
                elif 'unresolved' in part:
                    rows[part['id']].setdefault('unresolved', []).extend(part['unresolved'])
        self.assertEqual(list(rows.values()), graph['nodes'])
        miss, = self.pages('search', archive, 'not-present')
        self.assertEqual((miss['rows'], miss['complete'], miss['scanned']), ([], True, 0))

    def test_path_order(self):
        """
        Keep the first parallel witness and the traversal order in all directions.
        Exercise the resolved-edge budget independently of the site budget.
        """
        graph = self.build('def start(): external(); left(); left(); right()\n'
                           'def left(): goal()\ndef right(): goal()\ndef goal(): pass\n'
                           'def side(): goal()\n')
        first, _, _, finish, _, last = graph['links']
        start, goal, side = 'x.py:1:5', 'x.py:4:5', 'x.py:5:5'
        for source, target, direction, expected in [
            (start, goal, 'forward', [first, finish]),
            (goal, start, 'reverse', [finish, first]),
            (start, side, 'both', [first, finish, last]),
        ]:
            args = ('path', self.graph, source, target, '--direction', direction)
            pages = list(self.pages(*args, cap=420))
            self.assertGreater(len(pages), 1)
            self.assertTrue(pages[-1]['complete'])
            self.assertEqual([edge for page in pages for edge in page['path']], expected)
            self.assertEqual(invoke(CLI, *args)['path'], expected)
        args = ('path', self.graph, start, goal)
        cut, = self.pages(*args, sites=4)
        self.assertEqual((cut['status'], cut['path'], cut['examined']), ('site-budget-exhausted', None, 3))
        hit, = self.pages(*args, sites=5)
        self.assertEqual((hit['status'], hit['path'], hit['examined']), ('found', [first, finish], 4))
        for flag, value, status in [('--budget', '3', 'budget-exhausted'), ('--depth', '1', 'depth-exhausted')]:
            page, = self.pages(*args, flag, value)
            self.assertEqual((page['status'], page['complete'], page['path']), (status, False, None))
        same, = self.pages('path', self.graph, start, start, '--depth', '0', sites=1)
        self.assertEqual((same['path'], same['scanned'], same['complete']), ([], 0, True))

    def test_sparse_and_bitmap_paths(self):
        """Cross a bitmap word boundary with duplicate sites and tied routes.
        At 4,097 nodes the bitmap fits the probe allowance from nine probes.
        """
        self.fixture(4097, [(0, 0), (0, 4096), (0, 4096), (0, 64),
                            (4096, 0), (4096, 63), (64, 63)])
        args = ('path', self.graph, 'proof:1:1', 'proof:64:1')
        expected = invoke(CLI, *args)
        self.assertEqual(expected['examined'], 6)
        self.assertEqual([edge['column'] for edge in expected['path']], [3, 7])
        for budget, sites in [(8, 9), (9, 8), (9, 9)]:
            with self.subTest(budget=budget, sites=sites):
                limited = (*args, '--budget', str(budget))
                self.assertEqual(invoke(CLI, *limited), expected)
                page, = self.pages(*limited, sites=sites)
                self.assertEqual(page['path'], expected['path'])
                self.assertEqual((page['scanned'], page['examined']), (6, 6))

    def test_dense_cycles(self):
        """
        The last position of a dense cyclic component is required to prove a miss.
        """
        edges = [(a, b) for a in range(32) for b in range(32) if a != b]
        self.fixture(33, edges)
        args = ('path', self.graph, 'proof:1:1', 'proof:33:1', '--direction', 'both')
        count = 2 * len(edges)
        cut, = self.pages(*args, sites=count - 1)
        exact, = self.pages(*args, sites=count)
        self.assertEqual((cut['status'], cut['scanned']), ('site-budget-exhausted', count - 1))
        self.assertEqual((exact['status'], exact['scanned']), ('no-path', count))

    def test_merged_witnesses(self):
        """
        Preserve both CT-99 theorem witnesses and the independent CLI BFS route.
        """
        self.fixture(9, [(1, 0), (2, 0), (3, 0), (4, 3), (4, 5), (6, 1),
                         (6, 2), (7, 4), (7, 6), (8, 5), (8, 6)])
        report = invoke(CLI, 'motifs', self.graph, '--depth', '3')
        witnesses = report['proofChains']['examples'][0]['examples']
        self.assertEqual([[n['line'] - 1 for n in row] for row in witnesses], [[8, 6, 1, 0], [7, 6, 2, 0]])
        args = ('path', self.graph, 'proof:8:1', 'proof:1:1')
        edges = [edge for page in self.pages(*args, cap=420) for edge in page['path']]
        self.assertEqual(edges, invoke(CLI, *args)['path'])
        self.assertEqual([edge['source'] for edge in edges], ['proof:8:1', 'proof:5:1', 'proof:4:1'])

    def test_exact_byte_boundary(self):
        """
        Count the final LF and cursor at an exact boundary, including a node
        whose resolved sites increase counters without adding nested JSON.
        """
        self.build('def caller(): missing(); target()\ndef target(): pass\n')
        for args in [('search', self.graph, 'caller', '--max-sites', '1'),
                     ('search', self.graph, 'caller', '--max-sites', '2'),
                     ('search', self.graph, '', '--limit', '1', '--max-sites', '2'),
                     ('path', self.graph, 'x.py:1:5', 'x.py:2:5', '--max-sites', '2')]:
            with self.subTest(args=args):
                full = subprocess.check_output([CLI, *args], timeout=10)
                bounded = [CLI, *args, '--max-bytes']
                self.assertEqual(subprocess.check_output([*bounded, str(len(full))], timeout=10), full)
                smaller = subprocess.run([*bounded, str(len(full)-1)], capture_output=True, timeout=10)
                if smaller.returncode:
                    self.assertEqual((smaller.returncode, smaller.stdout), (1, b''))
                    self.assertIn(b'too small', smaller.stderr)
                else:
                    self.assertLess(len(smaller.stdout), len(full))
                    self.assertTrue(json.loads(smaller.stdout)['nextCursor'])

    def test_reject_invalid_and_stale(self):
        """
        Fail atomically for tiny budgets and malformed, changed or replayed requests.
        """
        self.build('def start(): middle()\ndef middle(): goal()\ndef goal(): pass\n')
        search = ('search', self.graph, '')
        path = ('path', self.graph, 'x.py:1:5', 'x.py:3:5')
        for args in (search, path):
            for flags in [('--max-bytes', '1'), ('--max-sites', '0'), ('--max-sites', '-2'),
                          ('--max-bytes', '4294967296'), ('--cursor', ''), ('--cursor', '1:0:0'),
                          ('--max-sites', '3', '--max-sites', '4'), ('--max-bytes',)]:
                result = subprocess.run([CLI, *args, *flags], capture_output=True, timeout=15)
                self.assertEqual((result.returncode, result.stdout), (1, b''))
                if flags == ('--max-bytes', '1'):
                    self.assertIn(b'too small', result.stderr)
        token = invoke(CLI, *search, '--limit', '1', '--max-sites', '2')['nextCursor']
        invoke(CLI, 'search', self.graph, 'middle', '--cursor', token, fail=True)
        invoke(CLI, *path, '--cursor', token, fail=True)
        invoke(CLI, *search, '--cursor', token + '0', fail=True)
        other = self.graph.parent / 'other'
        invoke(CLI, 'stream', other, data=b''.join(frames({'x.py': 'def beta(): pass'})))
        invoke(CLI, 'search', other, '', '--cursor', token, fail=True)


if __name__ == '__main__':
    CLI = Path(sys.argv.pop(1)).resolve()
    unittest.main()
