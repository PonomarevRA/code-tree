"""Range reads, compressed page cache limits, callback writes and pinned compaction."""
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest

from stream import frames, invoke


def graph_fixture(version):
    """Generate independent fixtures for obsolete revisions and current layouts."""
    def checksum(data):
        """Reproduce the graph's FNV-1a checksums independently of the native code."""
        value = 2166136261
        for byte in data:
            value = ((value ^ byte) * 16777619) & 0xffffffff
        return value

    meta = b'{"label":"' + b'M' * 17000 + b'"}'
    prefix = struct.pack('<I', 100000) + b'x' * 100000
    record = struct.pack('<I', len(meta)) + meta
    size = len(prefix) + len(record)
    body = bytearray()
    if version == 2:
        body.extend(prefix + record)
    else:
        for table in range(4):
            if table == 2 and version in (6, 519):
                body.extend(bytes(4))
            body.extend(struct.pack('<Q', 8))
            if version in (4, 5, 6, 263, 519):
                body.extend(bytes(-(36 + len(body)) % 1024))
        pages = (size + 8191) // 8192
        offsets = []
        encoded = bytearray()
        for page in range(pages):
            offsets.append((pages + 1) * 8 + len(encoded))
            if page == 0:
                encoded.extend(bytes(3) + prefix)
            if page == len(prefix) // 8192:
                encoded.extend(struct.pack('<HB', len(prefix) % 8192, 0) + record)
        offsets.append((pages + 1) * 8 + len(encoded))
        body.extend(struct.pack(f'<{len(offsets)}Q', *offsets) + encoded)
    return struct.pack('<9I', 0x31475443, version, len(prefix), 0, 0, 0, size,
                       checksum(meta), checksum(body)) + body


class ArchiveRanges(unittest.TestCase):
    def setUp(self):
        """Mix highly compressible chunks and incompressible bytes in one artifact."""
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.snapshot = self.root / 'base'
        self.archive = self.root / 'data.cta'
        self.sidecar = self.snapshot / 'docs.ndjson'
        invoke(CLI, 'stream', self.snapshot,
               data=b''.join(frames({'main.py': 'def main(): return 42'})))
        rng = random.Random(1973)
        self.data = b''.join(bytes([i]) * 16384 for i in range(8)) + rng.randbytes(60000)
        self.sidecar.write_bytes(self.data)
        invoke(CLI, 'pack', self.snapshot, self.archive)

    def read(self, name, offset, size, *, fail=False, cache=16384):
        """No scratch directory exists. Successful reads have to use the archive directly."""
        environment = dict(os.environ, CT_ARCHIVE_CACHE_BYTES=str(cache),
                           TMPDIR=str(self.root / 'missing'))
        result = subprocess.run([CLI, 'archive-read', self.archive, name, str(offset), str(size)],
                                env=environment, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, int(fail), result.stderr)
        return result.stdout

    def test_ranges(self):
        """Cover zero bytes, exact boundaries, partial compressed and raw pages."""
        for offset, count in [(0, 0), (len(self.data), 0), (1, 200), (16383, 7),
                              (4003, 35000), (129000, 30000), (len(self.data)-77, 77)]:
            with self.subTest(offset=offset, count=count):
                result = self.read(self.sidecar.name, offset, count)
                self.assertEqual(result, self.data[offset:offset+count])
        self.assertEqual(self.read(self.sidecar.name, 3077, 8207, cache=0), self.data[3077:11284])
        for item in self.snapshot.iterdir():
            self.assertEqual(self.read(item.name, 0, item.stat().st_size), item.read_bytes())

    def test_invalid_ranges(self):
        """Host paths and wrapping offsets cannot select data beyond an artifact."""
        for name, offset, size in [('unknown', 0, 0), ('../graph.ctg', 0, 5), ('docs.ndjson', -1, 1),
                                   ('docs.ndjson', len(self.data), 1), ('docs.ndjson', 2**64-1, 2),
                                   ('docs.ndjson', 1, 2**64-1)]:
            with self.subTest(name=name, offset=offset, size=size):
                self.assertFalse(self.read(name, offset, size, fail=True))

    def test_corruption_is_local(self):
        """A targeted read checks intersecting chunks. Full verification checks them all."""
        raw = bytearray(self.archive.read_bytes())
        _, _, offset, _, _, pages, _, _ = struct.unpack_from('<8s7Q', raw)
        self.assertEqual(pages, 0)
        # Damage the first data byte in the graph, leaving
        # the validated inline manifest and the sidecar's own frames intact.
        graph_id, count, payload = struct.unpack_from('<IIQ', raw, offset)
        self.assertEqual(graph_id, 0)
        self.assertGreater(count, 0)
        raw[payload] ^= 1
        self.archive.write_bytes(raw)
        self.assertEqual(self.read(self.sidecar.name, 0, 53), self.data[:53])
        self.assertFalse(self.read('graph.ctg', 0, 1, fail=True))
        invoke(CLI, 'archive-verify', self.archive, fail=True)
        invoke(CLI, 'pack', self.snapshot, self.archive, fail=True)
        self.assertEqual(self.archive.read_bytes(), raw)
        compact = self.root / 'compact.cta'
        invoke(CLI, 'archive-compact', self.archive, compact, fail=True)
        self.assertFalse(compact.exists())

    def test_unsupported_graph(self):
        """Reject old revisions, future revisions and unsupported layout combinations."""
        source = self.root / 'invalid'
        source.mkdir()
        path = source / 'graph.ctg'
        target = self.root / 'rejected.cta'
        for version in (0, 1, 2, 3, 4, 5, 6, 8, 0x307, 0x407, 0xffffffff):
            with self.subTest(version=version):
                data = graph_fixture(version)
                path.write_bytes(data)
                for command in ('stats', 'verify', 'export'):
                    invoke(CLI, command, source, fail=True)
                invoke(CLI, 'pack', source, target, fail=True)
                self.assertFalse(target.exists())
                self.assertEqual(path.read_bytes(), data)

    def test_selective_stats(self):
        """Stats can skip an unrelated damaged payload in all three layouts."""
        for version in (7, 263, 519):
            with self.subTest(version=version):
                source = self.root / f'ctg{version}'
                source.mkdir()
                (source / 'graph.ctg').write_bytes(graph_fixture(version))
                target = self.root / f'ctg{version}.cta'
                invoke(CLI, 'pack', source, target)
                expected = invoke(CLI, 'stats', source)
                self.assertEqual(invoke(CLI, 'stats', target), expected)
                raw = bytearray(target.read_bytes())
                root = struct.unpack_from('<8s7Q', raw)
                self.assertEqual(root[5], 0)
                # The second extent is inside the first long string. It cannot
                # overlap the offset directory, padding or metadata record.
                second, = struct.unpack_from('<Q', raw, root[2] + 8 + 24)
                raw[second] ^= 1
                target.write_bytes(raw)
                self.assertEqual(invoke(CLI, 'stats', target), expected)
                invoke(CLI, 'verify', target, fail=True)

    def test_compaction_sharing(self):
        """Identical extents in two files still share one physical payload after compaction."""
        # The last docs chunk matches the graph. Compaction must retain this
        # cross-file alias as well as the 255 repeated full-size chunks.
        graph = (self.snapshot / 'graph.ctg').read_bytes()
        self.sidecar.write_bytes(b'Z' * (256 * 16384) + graph)
        invoke(CLI, 'pack', self.snapshot, self.archive)
        target = self.root / 'compact.cta'
        result = invoke(CLI, 'archive-compact', self.archive, target)
        self.assertEqual(result['reused'], 256)
        self.assertLess(target.stat().st_size, 65536)
        self.assertEqual(invoke(CLI, 'archive-verify', target)['generation'], 1)
        after = self.root / 'unpacked'
        invoke(CLI, 'unpack', target, after)
        for artifact in self.snapshot.iterdir():
            self.assertEqual(artifact.read_bytes(), (after / artifact.name).read_bytes())

    def test_native_contracts(self):
        """Exercise concurrency, cache accounting and writer rollback through C++."""
        subprocess.run([NATIVE, self.archive, self.sidecar], check=True, timeout=40)
        # After a failed callback, an ordinary writer can still use this file.
        self.assertEqual(invoke(CLI, 'pack', self.snapshot, self.archive)['generation'], 3)
        self.assertEqual(invoke(CLI, 'archive-verify', self.archive)['generation'], 3)
        unpacked = self.root / 'restored'
        invoke(CLI, 'unpack', self.archive, unpacked)
        self.assertEqual((unpacked / self.sidecar.name).read_bytes(), self.data)


if __name__ == '__main__':
    CLI, NATIVE = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
