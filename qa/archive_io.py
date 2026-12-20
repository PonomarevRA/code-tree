"""Measure writes across undo/redo and isolate damage to inactive chunks."""
import json
import os
from pathlib import Path
import subprocess
import struct
import sys
import tempfile
import unittest

from segmented import fixture
from stream import frames, invoke


def digest(data):
    """Recompute CTARC002 checksums so tests reach the extent checks."""
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


class ArchiveIO(unittest.TestCase):
    def build(self, count):
        """Start with one caller targeting the first of many local symbols."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / 's.cta'
        files = fixture(count, 1)
        invoke(CLI, 'stream', self.path, '--archive', '--incremental', '--semantic',
               '--segmented', data=b''.join(frames(files)))
        self.original = files['z.c']
        self.edit = self.original.replace('00000', f'{count-1:05}')

    def update(self, call):
        """Send a single source file, including for identical notifications."""
        return invoke(CLI, 'archive-update', self.path, data=b''.join(frames({'z.c': call})))

    def test_undo_redo(self):
        """After the first change, only the root and its table need writes."""
        for count in (100, 8192):
            with self.subTest(count=count):
                self.build(count)
                initial = self.path.read_bytes()
                first = struct.unpack_from('<8s7Q', initial)
                self.assertEqual(bool(first[5]), count == 8192)
                self.assertEqual(self.update(self.edit)['generation'], 2)
                edited = self.path.read_bytes()
                second = struct.unpack_from('<8s7Q', edited, 64)
                before = self.path.stat()
                same = self.update(self.edit)
                self.assertEqual((same['generation'], same['written']), (2, 0))
                self.assertEqual(self.path.stat().st_mtime_ns, before.st_mtime_ns)
                self.assertEqual(self.path.read_bytes(), edited)
                for generation in range(3, 7):
                    odd = generation % 2
                    expected = first if odd else second
                    result = self.update(self.original if odd else self.edit)
                    self.assertEqual(result['generation'], generation)
                    self.assertEqual(result['reused'], result['chunks'])
                    self.assertEqual(result['written'], 64 + expected[3])
                    image = self.path.read_bytes()
                    root = struct.unpack_from('<8s7Q', image, 0 if odd else 64)
                    self.assertEqual(root[3:7], expected[3:7])
                    self.assertEqual(invoke(CLI, 'archive-space', self.path)['tailBytes'], 0)
                    self.assertEqual(invoke(CLI, 'archive-verify', self.path)['generation'], generation)
                invoke(CLI, 'archive-vacuum', self.path)
                self.update(self.original)
                invoke(CLI, 'archive-verify', self.path)

    def test_overflow_without_tmpdir(self):
        """A failed spill must preserve the entire archive, including both roots."""
        self.build(100)
        old = self.path.read_bytes()
        env = dict(os.environ, CT_SCRATCH_BYTES='0', CT_SCRATCH_STATS='1',
                   TMPDIR=str(self.path.parent/'missing'))
        result = subprocess.run([CLI, 'archive-update', self.path], env=env, timeout=30,
                                input=b''.join(frames({'z.c': self.edit})), capture_output=True)
        if result.returncode == 0:
            # Some C libraries use a system directory regardless of TMPDIR.
            records = [json.loads(line) for line in result.stderr.splitlines() if line.startswith(b'{')]
            self.assertTrue(any(record.get('written', 0) for record in records))
        else:
            self.assertEqual(result.returncode, 1)
            self.assertIn(b'scratch file unavailable', result.stderr)
            self.assertEqual(self.path.read_bytes(), old)
            self.assertEqual(invoke(CLI, 'archive-verify', self.path)['generation'], 1)
            self.update(self.edit)
        self.assertEqual(invoke(CLI, 'archive-verify', self.path)['generation'], 2)

    def test_invalid_page_hints(self):
        """Bad offsets, sizes and missing page descriptors cannot spoil an undo."""
        self.build(8192)
        expected = invoke(CLI, 'stats', self.path)
        self.update(self.edit)
        image = self.path.read_bytes()
        old = struct.unpack_from('<8s7Q', image)
        offset, length = old[2:4]
        self.assertTrue(old[5] and length > 24)
        for kind in ('offset', 'size', 'short'):
            with self.subTest(kind=kind):
                data = bytearray(image)
                size = length
                if kind == 'offset':
                    struct.pack_into('<Q', data, offset, (1 << 64) - 1)
                elif kind == 'size':
                    struct.pack_into('<H', data, offset + 16, 0)
                else:
                    size = 24
                    struct.pack_into('<Q', data, 24, size)
                struct.pack_into('<Q', data, 32, digest(data[offset:offset+size]))
                struct.pack_into('<Q', data, 56, digest(data[:56]))
                self.path.write_bytes(data)
                self.update(self.original)
                self.assertEqual(invoke(CLI, 'archive-verify', self.path)['generation'], 3)
                self.assertEqual(invoke(CLI, 'stats', self.path), expected)

    def test_damaged_history(self):
        """A corrupt hint must fall back to freshly encoding the same data."""
        self.build(100)
        self.update(self.edit)
        image = self.path.read_bytes()
        old = struct.unpack_from('<8s7Q', image)
        offset, length = old[2:4]
        frame, = struct.unpack_from('<Q', image, offset + 8)
        for kind in ('frame', 'table', 'extent', 'root'):
            with self.subTest(kind=kind):
                data = bytearray(image)
                if kind == 'frame':
                    data[frame] ^= 1
                elif kind == 'table':
                    data[offset] ^= 1
                elif kind == 'extent':
                    struct.pack_into('<Q', data, offset + 8, (1 << 64) - 1)
                    struct.pack_into('<Q', data, 32, digest(data[offset:offset+length]))
                else:
                    struct.pack_into('<Q', data, 16, (1 << 64) - 1)
                struct.pack_into('<Q', data, 56, digest(data[:56]))
                self.path.write_bytes(data)
                self.assertEqual(invoke(CLI, 'archive-verify', self.path)['generation'], 2)
                result = self.update(self.original)
                self.assertGreater(result['written'], 64 + length)
                self.assertEqual(invoke(CLI, 'archive-verify', self.path)['generation'], 3)
                self.assertEqual(invoke(CLI, 'archive-space', self.path)['tailBytes'], 0)


if __name__ == '__main__':
    CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
