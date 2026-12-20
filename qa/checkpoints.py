"""Verify T3 manifest checkpoints independently of the incremental writer."""
from pathlib import Path
import struct
import sys
import tempfile
import unittest

from cache_check import INDEX
from stream import frames, invoke


def fingerprint(data, state=14695981039346656037):
    """Mirror the length-terminated FNV used for paths and source bodies."""
    prime = 1099511628211
    mask = (1 << 64) - 1
    for byte in data:
        state = ((state ^ byte) * prime) & mask
    return ((state ^ len(data)) * prime) & mask


def page_offsets(data):
    """Locate the first frame payload and trailing checkpoint of each T3 group."""
    end = len(data) - 16
    table = end - struct.unpack_from('<Q', data, end)[0]
    count = struct.unpack_from('<I', data, table)[0]
    row = table + 4
    version_size = struct.unpack_from('<I', data)[0]
    if version_size != 8 or data[4:10] != INDEX or data[10] & 0x70 != 0x70:
        raise ValueError('expected a segmented T3 fixture')
    records = 4 + version_size + 8
    if struct.unpack_from('<I', data, records)[0]:
        raise ValueError('fixture must have no compile definitions')
    records += 4
    start = 0
    for _ in range(0, count, 64):
        row += 4 + struct.unpack_from('<I', data, row)[0]
        stop = struct.unpack_from('<Q', data, row)[0]
        checkpoint = row + struct.calcsize('<QQQII')
        yield records + start + 4, checkpoint
        start = stop
        row = checkpoint + 8
    if row != end or records + start != table:
        raise ValueError('unexpected T3 page layout')


class Checkpoints(unittest.TestCase):
    def setUp(self):
        """Exercise three complete groups and a short tail with shared path prefixes."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.files = {f'папка/{i:04}.c':f'int f{i}(){{return {i};}}\n' for i in range(195)}
        self.current = self.root/'base'
        self.build(self.current)

    def build(self, dest):
        """Build a clean oracle from the complete current sources."""
        invoke(CLI, 'stream', dest, '--incremental', '--semantic', '--segmented',
               data=b''.join(frames(self.files)))

    def check_prefixes(self):
        """Check every intermediate state, including the last, against raw source bytes."""
        raw = (self.current/'facts.cti').read_bytes()
        actual = [struct.unpack_from('<Q',raw,pos)[0] for _,pos in page_offsets(raw)]
        expected = []
        state = 14695981039346656037
        for i, path in enumerate(sorted(self.files),1):
            state = fingerprint(path.encode(),state) ^ fingerprint(self.files[path].encode())
            if i%64 == 0 or i == len(self.files):
                expected.append(state)
        self.assertEqual(actual,expected)

    def test_chain(self):
        """Resume after earlier changes and a multi-file update that rebuilds the full catalog."""
        self.check_prefixes()
        names = sorted(self.files)
        for step, positions in enumerate(((64,), (194,), (0,), (63,128), (192,), (127,))):
            changes = {names[i]:self.files[names[i]]+' ' for i in positions}
            dest = self.root/f'edit{step}'
            result = invoke(CLI, 'update', self.current, dest, data=b''.join(frames(changes)))
            self.assertTrue(result['fastUpdate'])
            self.assertEqual(result['decodedFiles'],len(changes))
            self.files.update(changes)
            self.current = dest
            self.check_prefixes()
            cold = self.root/f'cold{step}'
            self.build(cold)
            for artifact in cold.iterdir():
                self.assertTrue(artifact.read_bytes()==(dest/artifact.name).read_bytes(), artifact.name)

    def test_corruption(self):
        """An untouched leaf and every restart state must fail even on a repeated final PUT."""
        source = self.current/'facts.cti'
        raw = source.read_bytes()
        name = max(self.files)
        repeat = b''.join(frames({name:self.files[name]}))
        target = self.root/'bad'
        for group, pair in enumerate(page_offsets(raw)):
            for offset in pair:
                with self.subTest(group=group,offset=offset):
                    bad = bytearray(raw)
                    bad[offset] ^= 1
                    source.write_bytes(bad)
                    invoke(CLI, 'update', self.current, target, data=repeat, fail=True)
                    self.assertFalse(target.exists())


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
