"""Archive preflight must be able to reject corruption under a concurrent reader."""
import fcntl
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest

from stream import frames, invoke


class ArchiveLocks(unittest.TestCase):
    def setUp(self):
        """Create a single-root archive with several unique data frames."""
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.folder = Path(work.name) / 'base'
        self.archive = Path(work.name) / 'source.cta'
        data = b''.join(frames({'main.py': 'def run(): return 1'}))
        invoke(CLI, 'stream', self.folder, data=data)
        (self.folder / 'docs.ndjson').write_bytes(random.Random(1).randbytes(100000))
        result = invoke(CLI, 'pack', self.folder, self.archive)
        self.assertGreater(result['chunks'], 5)

    def test_last_chunk(self):
        """A corrupt last frame must fail without waiting for an exclusive lock."""
        archive = bytearray(self.archive.read_bytes())
        _, generation, offset, length, _, pages, _, _ = struct.unpack_from('<8s7Q', archive)
        self.assertEqual((generation, pages), (1, 0))
        last, = struct.unpack_from('<Q', archive, offset + length - 24)
        archive[last] ^= 1
        self.archive.write_bytes(archive)
        with self.archive.open('rb') as reader:
            fcntl.flock(reader, fcntl.LOCK_SH)
            command = [CLI, 'pack', self.folder, self.archive]
            result = subprocess.run(command, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b'checksum mismatch', result.stderr)
        self.assertEqual(self.archive.read_bytes(), archive)

    def test_interleaving(self):
        """Exercise publication races and explicit release on independent descriptors."""
        subprocess.run([HELPER, self.archive], check=True, timeout=15)
        self.assertEqual(invoke(CLI, 'archive-verify', self.archive)['generation'], 1)

    def test_extra_component_before_lock(self):
        """
        An undeclared file must fail before waiting for the destination lock.
        """
        source = self.folder.parent / 'indexed'
        invoke(CLI, 'stream', source, '--index', data=b''.join(frames({'a.py': 'x = 1'})))
        (source / 'docs.ndjson').write_bytes(b'')
        original = self.archive.read_bytes()
        with self.archive.open('rb') as reader:
            fcntl.flock(reader, fcntl.LOCK_EX)
            result = subprocess.run([CLI, 'pack', source, self.archive], capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b'docs.ndjson', result.stderr)
        self.assertEqual(self.archive.read_bytes(), original)

    def test_input_replaced_while_waiting(self):
        """
        Replace all paths after validation. Repacking the original pinned bytes
        stays a no-op both with indexed documentation and with a standalone file.
        """
        root = self.folder.parent
        for i, flags in enumerate((('--docs',), ('--incremental', '--segmented', '--docs'))):
            with self.subTest(flags=flags):
                folder = root / f'input-{i}'
                other = root / f'other-{i}'
                target = root / f'target-{i}.cta'
                for path, name in ((folder, 'alpha'), (other, 'bravo')):
                    source = {'x.py': f'def {name}():\n    """{name}."""\n    pass'}
                    invoke(CLI, 'stream', path, '--semantic', *flags, data=b''.join(frames(source)))
                self.assertNotEqual((folder / 'docs.ndjson').read_bytes(), (other / 'docs.ndjson').read_bytes())
                invoke(CLI, 'pack', folder, target)
                original = target.read_bytes()
                subprocess.run([HELPER, target, folder, other], check=True, timeout=15)
                self.assertEqual(invoke(CLI, 'archive-verify', target)['generation'], 1)
                self.assertEqual(target.read_bytes(), original)


if __name__ == '__main__':
    CLI, HELPER = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
