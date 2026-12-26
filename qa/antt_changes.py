"""Run AnTT against revision pairs, a fresh rebuild and deliberately stale artifacts."""
import json
from pathlib import Path
import subprocess
import sys
import unittest

import kernel
from impact import PYTHON, SUITES
from stream import frames, invoke

VERIFIER = Path(__file__).resolve().parents[1] / 'verification' / 'changes.py'


class RevisionChecks(unittest.TestCase):
    """Exercise the complete verifier path, including the failure exit seen by CI."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start

    def change(self, edits):
        """
        Build the update and a cold snapshot through different ingestion paths.

        Apply edits by path, using None for deletion. Return paths to the
        updated directory and the archive built in reverse input order.
        """
        files = self.files.copy()
        for path, content in edits.items():
            if content is None:
                del files[path]
            else:
                files[path] = content
        updated, cold = self.root / 'updated', self.root / 'cold.cta'
        invoke(kernel.CLI, 'update', self.current, updated, data=b''.join(frames(edits)))
        invoke(kernel.CLI, 'stream', cold, *self.options, '--archive',
               data=b''.join(frames(dict(reversed(list(files.items()))))))
        return updated, cold

    def run_check(self, *args, failure=None, checker=None):
        """
        There must be no success document on any checker or integrity failure.

        Pass args to the verifier with an optional checker override. Return
        its JSON on success or assert the expected failure diagnostic.
        """
        result = subprocess.run([sys.executable, '-B', VERIFIER, '--code-tree', kernel.CLI,
                                 '--antt', checker or ANTT, *args],
                                capture_output=True, text=True, timeout=45)
        if failure:
            self.assertEqual(result.stdout, '')
            self.assertEqual(result.returncode, 1)
            self.assertIn(failure, result.stderr)
            return
        self.assertEqual(result.returncode, 0, result.stderr[:500])
        report = json.loads(result.stdout)
        self.assertEqual(report['status'], 'checked')
        return report

    def test_own_cpp(self):
        """
        Rename a real Code Tree definition in memory and retain its former C++ callers.
        """
        src = VERIFIER.parents[1] / 'src'
        names = ('query.cpp', 'impact.cpp', 'pipeline/metadata.cpp')
        files = {name: (src / name).read_text(encoding='utf8') for name in names}
        self.start(files, '--semantic', '--segmented')
        changed = files['query.cpp'].replace('std::string quote(', 'std::string changedQuote(', 1)
        updated, cold = self.change({'query.cpp': changed})
        report = self.run_check(self.current, updated, '--cold', cold)
        self.assertEqual(report['files'], ['query.cpp'])
        old = {r['name'] for r in report['before']['rows'] if r['depth'] == 1}
        self.assertTrue({'impact', 'metadata'} <= old)
        # Removing quote cuts the direct route. The file still defines
        # edge_relation, reached through the file-local write_hit helper.
        rows = {row['name']: row for row in report['after']['rows']}
        self.assertNotIn('metadata', rows)
        self.assertEqual(rows['impact']['depth'], 2)
        self.assertEqual(rows['impact']['via']['target'], rows['write_hit']['id'])
        self.assertEqual(rows['write_hit']['via']['target'], rows['edge_relation']['id'])

    def test_source_tree_comments(self):
        """
        Append an inert block in memory to each native source. Require the same
        exported graph, byte-identical fresh artifacts and both AnTT certificates.
        """
        source = VERIFIER.parents[1] / 'src'
        files = {path.relative_to(source.parent).as_posix(): path.read_text(encoding='utf8')
                 for path in sorted(source.rglob('*')) if path.suffix in ('.cpp', '.hpp', '.h')}
        self.assertTrue(files)
        self.start(files, '--semantic', '--segmented', '--docs')
        before = self.current
        note = '\n/* Проверка 中文 العربية 😀\nvoid fakeComment(){ quote(); }\n*/\n'
        edits = {key: body + note for key, body in files.items()}
        kernel.Kernel.edit(self, edits)
        old = invoke(kernel.CLI, 'export', before)
        new = invoke(kernel.CLI, 'export', self.current)
        self.assertNotEqual(old['metadata'].pop('manifestFnv64'), new['metadata'].pop('manifestFnv64'))
        self.assertTrue(old == new, 'comment changed the native graph')
        # Validate known local calls as well as equality. Two equally
        # incomplete graphs would otherwise pass the comparison.
        names = {n['id']: n['signature'] for n in new['nodes']}
        links = {(names[e['source']], names[e['target']]) for e in new['links']}
        for target in ('measure(3)', 'repack(2)', 'stamp(2)', 'replace(5)'):
            self.assertIn(('ct.archive.VacuumJob.run(0)', 'ct.archive.' + target), links)
        self.assertIn(('ct.ArchiveView.verify(0)', 'ct.archive.expand_chunk(3)'), links)
        # All sources are roots, so every edge must be visited exactly once.
        budget = len(new['links'])
        report = self.run_check(before, self.current, '--cold', self.root / 'cold1',
                                '--budget', str(budget))
        self.assertEqual(report['before']['visitedEdges'], budget)
        self.assertEqual(report['files'], sorted(files))
        self.assertEqual(report['before'], report['after'])

    def test_multilingual_comments(self):
        """
        Comment changes still count as source edits. Test discovery and paths
        must remain identical on both sides, including fixture dependencies.
        """
        note = 'Русский 中文 😀'
        cases = [
            (PYTHON, 'src.py', '# def ghost(): leaf() ' + note),
            (SUITES, 'Target.cs', '// [Fact] void Ghost() { Target.Go(); } ' + note),
            (SUITES, 'Target.java', '/* @Test void ghost() { Target.go(); } ' + note + ' */'),
        ]
        parent = self.root
        for files, path, edited in cases:
            with self.subTest(path=path):
                self.root = parent / path
                self.root.mkdir()
                control = dict(files)
                control[path] = '\n' + files[path]
                self.start(control, '--semantic', '--docs')
                updated, cold = self.change({path: edited + control[path]})
                report = self.run_check(self.current, updated, '--cold', cold)
                self.assertEqual(report['files'], [path])
                self.assertTrue(report['before']['tests'])
                self.assertEqual(report['before'], report['after'])

    def test_deletion(self):
        """
        Keep old pytest callers visible even after their target file disappears.
        """
        self.start(PYTHON, '--semantic', '--segmented')
        updated, cold = self.change({'src.py': None})
        result = self.run_check(self.current, updated, '--cold', cold)
        self.assertEqual(result['files'], ['src.py'])
        self.assertTrue(result['coldChecked'])
        self.assertEqual(len(result['before']['tests']), 3)
        self.assertEqual(result['after']['missing'], ['src.py'])
        self.assertFalse(result['after']['tests'])

    def test_rebuild(self):
        """
        New Java and C# methods bind previously unresolved callers of both suites.
        """
        removed = ('Target.cs', 'Target.java')
        self.start({p: s for p, s in SUITES.items() if p not in removed}, '--semantic')
        updated, cold = self.change({p: SUITES[p] for p in removed})
        report = self.run_check(self.current, updated, '--cold', cold)
        self.assertEqual(len(report['after']['tests']), 2)
        self.assertFalse(report['before']['tests'])
        self.run_check(self.current, updated, '--cold', self.current, failure='TypeMismatch')

    def test_parallel_sites(self):
        """
        A stale graph with one fewer call to the same symbol must fail parity.
        """
        self.start({'a.c': 'int f(){return 1;} int g(){return f();}'}, '--semantic')
        updated, cold = self.change({'a.c': 'int f(){return 1;} int g(){return f()+f();}'})
        self.run_check(self.current, updated, '--cold', cold)
        self.run_check(self.current, updated, '--cold', self.current, failure='TypeMismatch')

    def test_literal_and_alias(self):
        """
        Equal graph structure is insufficient when the input manifests differ.
        """
        self.start({'a.c': 'int f(){return 1;}'}, '--semantic')
        updated, cold = self.change({'a.c': 'int f(){return 2;}'})
        self.run_check(self.current, updated, '--cold', cold)
        self.run_check(self.current, updated, '--cold', self.current, failure='Holds no')
        self.run_check(self.current, updated, '--cold', updated, failure='independent')

    def test_binding_loss(self):
        """
        A duplicate type removes a call between two otherwise unchanged files.
        """
        self.start({p: s for p, s in SUITES.items() if p.endswith('.java')}, '--semantic')
        updated, cold = self.change({'dup/Target.java': SUITES['Target.java']})
        report = self.run_check(self.current, updated, '--cold', cold)
        self.assertEqual(report['files'], ['dup/Target.java'])
        self.assertEqual(report['bindingFiles'], ['Suite.java'])
        self.assertIn('Suite.java:3:16', report['after']['tests'])

    def test_unchanged_and_failures(self):
        """
        Empty changes still run the checker. An incomplete traversal cannot pass.
        """
        self.start(PYTHON, '--semantic')
        updated, cold = self.change({'src.py': PYTHON['src.py'] + '\n'})
        report = self.run_check(updated, cold)
        self.assertEqual(report['files'], [])
        self.assertEqual(report['before']['rows'], [])
        self.run_check(updated, cold, checker=self.root / 'missing', failure='not found')
        self.run_check(self.current, updated, '--budget', '1', failure='incomplete impact')


if __name__ == '__main__':
    kernel.CLI, ANTT = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
