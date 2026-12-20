"""Exercise the tutorial through a public CLI and a separately built plugin."""
from pathlib import Path
import sys
import tempfile
import unittest

from language_plugins import artifacts
from stream import frames, invoke

FLAGS = ('--semantic', '--probabilistic', '--incremental', '--segmented')


class Steps(unittest.TestCase):
    """Keep each test independent of the checkout and previous snapshots."""

    def setUp(self):
        """Use caller-owned destinations, including a path with spaces."""
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.base = self.root / 'first map'

    def build(self, dest, files):
        """Stream a mixture of file types to the real plugin host."""
        return invoke(CLI, 'stream', dest, *FLAGS, *PLUGIN, data=b''.join(frames(files)))

    def test_positions(self):
        """A multibyte comment and CRLF shift byte offsets but preserve line coordinates."""
        sources = {'build.steps': '# задача 🚀\r\ntask build\r\n\tcall check\r\ncall check',
                   'jobs.steps': 'task check', 'empty.steps': '# fn phantom() {}',
                   'other.py': 'def check(): pass\n'}
        meta = self.build(self.base, sources)
        self.assertEqual(meta['providers']['user-steps'], {'files': 3, 'errors': 0})
        self.assertNotIn('native-inferred', meta['providers'])
        graph = invoke(CLI, 'export', self.base)
        self.assertFalse(any(n['file'] == 'empty.steps' for n in graph['nodes']))
        self.assertEqual([(e['source'], e['target'], e['line'], e['column']) for e in graph['links']],
                         [('build.steps:2:6', 'jobs.steps:1:6', 3, 7),
                          ('build.steps:2:6', 'jobs.steps:1:6', 4, 6)])

    def test_rebind(self):
        """An edit to another module can turn a missing call into a resolved edge."""
        files = {'main.steps': 'task run\ncall check\n', 'jobs.steps': 'task other\n'}
        self.assertEqual(self.build(self.base, files)['unresolved'], 1)
        delta = {'jobs.steps': 'task check\n'}
        updated = self.root / 'update'
        invoke(CLI, 'update', self.base, updated, *PLUGIN, data=b''.join(frames(delta)))
        clean = self.root / 'clean'
        self.assertEqual(self.build(clean, files | delta)['edges'], 1)
        self.assertEqual(invoke(CLI, 'export', updated), invoke(CLI, 'export', clean))
        duplicate = self.root / 'duplicate'
        meta = self.build(duplicate, files | delta | {'more.steps': 'task check\n'})
        self.assertEqual((meta['edges'], meta['unresolved']), (0, 1))

    def test_abort(self):
        """A parser failure or missing registration cannot publish partial results."""
        self.build(self.base, {'main.steps': 'task run\n'})
        before = artifacts(self.base)
        dest = self.root / 'rejected'
        for text in ('call first', 'task', 'task x extra', 'task 2', 'task x\ncallx y', 'other name'):
            with self.subTest(text=text):
                data = b''.join(frames({'main.steps': text}))
                invoke(CLI, 'update', self.base, dest, *PLUGIN, data=data, fail=True)
                self.assertFalse(dest.exists())
        invoke(CLI, 'update', self.base, dest, data=b''.join(frames({})), fail=True)
        self.assertFalse(dest.exists())
        self.assertEqual(artifacts(self.base), before)


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    PLUGIN = ('--plugin', sys.argv.pop(1))
    unittest.main()
