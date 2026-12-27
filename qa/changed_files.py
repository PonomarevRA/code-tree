"""Black-box checks for source deltas extracted from two native indexes."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from grammar_integration import ANTLR, BISON, SAMPLE
from stream import frames, invoke

FLAGS = ('--incremental', '--semantic')


class ChangedFiles(unittest.TestCase):
    def setUp(self):
        """
        Keep every snapshot and archive local to one test.
        """
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.root = Path(root.name)

    def build(self, name, files, *flags):
        """
        Build one snapshot directly from frames, with no source tree on disk.

        Write files to snapshot name using the requested flags. Return its path.
        """
        target = self.root / name
        invoke(CLI, 'stream', target, *flags, data=b''.join(frames(files)))
        return target

    def compare(self, left, right, expected):
        """
        The sorted union of affected paths must be identical in either direction.

        Check left against right and the reverse, using expected as the path set.
        """
        for before, after in ((left, right), (right, left)):
            result = invoke(CLI, 'changed-files', before, after)
            self.assertEqual(result, {'files': sorted(expected)})

    def reject(self, left, right, message=None):
        """
        Incompatible snapshots must fail without emitting a partial result.

        Require comparison of left and right to fail and optionally match message.
        """
        result = subprocess.run([CLI, 'changed-files', left, right], capture_output=True, timeout=40)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, b'')
        if message:
            self.assertIn(message, result.stderr)

    def test_source_delta(self):
        """
        A literal-only edit must count even when the declarations are unchanged.
        """
        files = {'lib/a.c': 'int a(){return 1;}', 'lib/b.c': 'int b(){return 2;}',
                 'lib/c.c': 'int c(){return 3;}', 'lib/z.c': 'int z(){return 5;}'}
        before = self.build('base', files, *FLAGS)
        after = self.root / 'delta'
        changes = {'lib/a.c': None, 'lib/b.c': 'int b(){return 9;}',
                   'lib/c.c': files['lib/c.c'], 'lib/d.c': '', '末.c': 'int last();'}
        invoke(CLI, 'update', before, after, data=b''.join(frames(changes)))
        self.compare(before, after, ['lib/a.c', 'lib/b.c', 'lib/d.c', '末.c'])

    def test_zero_nodes(self):
        """
        Deleting the last file changes a zero-node index despite identical vertex sets.
        """
        before = self.build('base', {'empty.py': ''}, '--incremental')
        after = self.root / 'empty'
        invoke(CLI, 'update', before, after, data=b''.join(frames({'empty.py': None})))
        self.compare(before, after, ['empty.py'])
        self.compare(after, after, [])

    def test_archive_and_page_boundaries(self):
        """
        Pin two different generations and compare across directory page restarts.
        """
        files = {f'src/common/prefix/{i:03}.c': f'/// Note {i}\nint f{i}(){{return {i};}}'
                 for i in range(130)}
        directory = self.build('dir', files, *FLAGS)
        left = self.build('a.cta', files, *FLAGS, '--archive', '--docs', '--segmented')
        right = self.build('b.cta', files, *FLAGS, '--archive')
        self.compare(directory, left, [])
        self.compare(left, right, [])
        changes = {'src/common/prefix/063.c': None, 'src/common/prefix/064.c': '// changed',
                   'src/common/prefix/128.c': 'int f128(){return 42;}'}
        invoke(CLI, 'archive-update', right, data=b''.join(frames(changes)))
        self.compare(left, right, changes)
        self.compare(directory, right, changes)
        self.compare(right, right, [])

    def test_config_change(self):
        """
        Project settings can affect a source whose bytes did not change.
        """
        source = '#ifdef ENABLED\nvoid active(){}\n#endif'
        before = self.build('before', {'CMakeLists.txt': 'add_compile_definitions(ENABLED)',
                                       'a.c': source}, *FLAGS)
        after = self.build('after', {'CMakeLists.txt': 'include_directories(ENABLED)',
                                     'a.c': source}, *FLAGS)
        self.compare(before, after, ['CMakeLists.txt', 'a.c'])

    def test_grammar_profiles(self):
        """
        Compare normalized grammar rules independently of paths and storage.
        """
        files = {'a.nova': SAMPLE}
        profiles = {'Flow.g4': ANTLR, 'Flow.y': BISON,
                    'Different.g4': ANTLR.replace('forge', 'different')}
        snapshots = {}
        for name, grammar in profiles.items():
            path = self.root / name
            path.write_text(grammar)
            options = (*FLAGS, '--grammar', '.nova=' + str(path))
            directory = self.build(name + '.dir', files, *options)
            archive = self.build(name + '.cta', files, *options, '--archive', '--segmented')
            snapshots[name] = (directory, archive)
        for before in snapshots['Flow.g4']:
            for equivalent in snapshots['Flow.y']:
                self.compare(before, equivalent, [])
            for changed in snapshots['Different.g4']:
                with self.subTest(before=before.name, changed=changed.name):
                    self.reject(before, changed, b'language registry')
                    self.reject(changed, before, b'language registry')

    def test_missing_registry(self):
        """
        A registered but unused grammar still changes the analysis profile.
        """
        files = {'same.py': 'def same(): pass'}
        path = self.root / 'Flow.g4'
        path.write_text(ANTLR)
        plain = self.build('plain', files, *FLAGS)
        extended = self.build('extended', files, *FLAGS, '--grammar', '.nova=' + str(path))
        self.reject(plain, extended, b'language registry')
        self.reject(extended, plain, b'language registry')

    def test_incompatible(self):
        """
        Missing indexes and incompatible language options cannot prove a clean diff.
        """
        files = {'x.py': 'def x(): pass'}
        base = self.build('base', files, *FLAGS)
        for name, flags in [('plain', ()), ('basic', ('--index',)),
                            ('packed', ('--archive',))]:
            other = self.build(name, files, *flags)
            self.reject(base, other, b'--incremental')
        self.reject(base, self.build('different', files, '--incremental'))
        self.reject(base, self.build('defines', files, *FLAGS, '--define', 'ENABLED'))

    def test_invalid_index(self):
        """
        A damaged directory must never silently report unchanged inputs.
        """
        files = {'x.py': 'def x(): pass'}
        before = self.build('base', files, *FLAGS)
        after = self.build('damaged', files, *FLAGS)
        symbols = after / 'symbols.cts'
        data = bytearray(symbols.read_bytes())
        data[-1] ^= 1
        symbols.write_bytes(data)
        self.reject(before, after)


if __name__ == '__main__':
    CLI, = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
