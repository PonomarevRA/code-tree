"""Opt-in mutation tests for AnTT verification of native impact reports."""
from copy import deepcopy
from pathlib import Path
import sys
import unittest

import kernel
from impact import PYTHON, SUITES
from stream import invoke

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'verification'))
import check_impact


def named(report, name):
    """
    Locate exactly one node in the controlled fixtures.

    Return the row with the requested name in report.
    Zero matches or multiple matches raise ValueError.
    """
    row, = [r for r in report['rows'] if r['name'] == name]
    return row


class AnTT(unittest.TestCase):
    """Require a valid proof before making a targeted fault in the same report."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def checked(self, snapshot, *files):
        """
        Collect the public JSON documents and certify the original result.

        Return the certified native report for snapshot and files.
        Cache its inputs for negative tests on the same graph.
        """
        self.files_checked = list(files)
        self.graph = invoke(kernel.CLI, 'export', snapshot)
        options = [arg for path in files for arg in ('--file', path)]
        report = invoke(kernel.CLI, 'impact', snapshot, *options)
        self.assertIsNone(check_impact.verify(ANTT, self.graph, report, self.files_checked))
        return report

    def reject(self, report, error=check_impact.Refused):
        """
        Distinguish a rejected proof from invalid input at the verifier boundary.

        Verify the mutated report. Require the specified error class and
        return its message for assertions on the rejected type.
        """
        with self.assertRaises(error) as rejected:
            check_impact.verify(ANTT, self.graph, report, self.files_checked)
        return str(rejected.exception)

    def test_incremental(self):
        """
        Remove one pair of call sites while retaining a cycle and a fixture dependency.
        """
        self.start(PYTHON, '--semantic', '--segmented')
        before = self.checked(self.current, 'src.py')
        self.edit({'test_graph.py': PYTHON['test_graph.py'].replace('leaf(); leaf()', 'pass')})
        updated = self.checked(self.current, 'src.py')
        self.assertEqual(updated, self.checked(self.root / 'cold1', 'src.py'))
        self.assertEqual(set(before['tests']) - set(updated['tests']), {'test_graph.py:8:5'})

    def test_missing_leaf(self):
        """
        Omit a reachable test from both lists, leaving all remaining via references valid.
        """
        self.start(PYTHON, '--semantic')
        report = self.checked(self.current, 'src.py')
        leaf = named(report, 'test_fixture')
        report['rows'].remove(leaf)
        report['tests'].remove(leaf['id'])
        self.reject(report)

    def test_missing_root(self):
        """
        The empty report cannot prove coverage of an isolated function.
        """
        self.start({'solo.py': 'def solo(): pass'})
        report = self.checked(self.current, 'solo.py')
        self.assertEqual(len(report['rows']), 1)
        report['rows'].clear()
        message = self.reject(report)
        self.assertIn('TypeMismatch', message)
        self.assertIn('Holds (root absent)', message)

    def test_real_but_longer_path(self):
        """
        A valid path through direct() cannot hide the shorter call to loop().
        """
        self.start(PYTHON, '--semantic')
        report = self.checked(self.current, 'src.py')
        route = named(report, 'test_route')
        direct = named(report, 'direct')
        route['via']['target'] = direct['id']
        route['depth'] = direct['depth'] + 1
        self.assertEqual(route['depth'], 2)
        self.assertIn('Holds (closed (found 2) (found 0))', self.reject(report))

    def test_depth_and_discovery(self):
        """
        Check shortest distance and test recognition across Java and C# independently.
        """
        self.start(SUITES, '--semantic')
        report = self.checked(self.current, 'Target.java', 'Target.cs')
        wrong_depth = deepcopy(report)
        named(wrong_depth, 'run')['depth'] += 1
        self.reject(wrong_depth)
        case = named(report, 'Run')
        case['test'] = False
        report['tests'].remove(case['id'])
        self.reject(report)

    def test_duplicate_link(self):
        """
        Even a correct manifest cannot mask an extra copy of the same call site.
        """
        self.start(PYTHON, '--semantic')
        self.checked(self.current, 'src.py')
        forged = deepcopy(self.graph)
        call = next(e for e in forged['links'] if e['relation'] == 'calls')
        forged['links'].append(call)
        with self.assertRaisesRegex(check_impact.Refused, 'TypeMismatch'):
            check_impact.check(ANTT, check_impact.parity(forged, self.graph))

    def test_invalid_evidence(self):
        """
        Reject a forged path, duplicate row and genuine partial traversal.
        """
        self.start(PYTHON, '--semantic')
        report = self.checked(self.current, 'src.py')
        forged = deepcopy(report)
        named(forged, 'direct')['via']['target'] = named(forged, 'other')['id']
        self.reject(forged, ValueError)
        report['rows'].append(report['rows'][0])
        self.reject(report, ValueError)
        partial = invoke(kernel.CLI, 'impact', self.current, '--file', 'src.py', '--budget', '1')
        self.assertEqual(partial['status'], 'budget-exhausted')
        self.reject(partial, ValueError)


if __name__ == '__main__':
    kernel.CLI, ANTT = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
