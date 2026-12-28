"""Black-box contracts for CTARC002 space accounting and atomic maintenance."""
from pathlib import Path
import fcntl
import json
import os
import random
import struct
import sys
import tempfile
import time
import unittest

from segmented import fixture
from stream import frames, invoke


FLAGS = ('--incremental', '--semantic', '--segmented')
MIN_DEAD = 64 * 1024


def inline_space(raw, generation):
    """Count unique stored extents in a small valid archive independently of the CLI."""
    root = struct.unpack_from('<8s7Q', raw, 64 * ((generation - 1) % 2))
    magic, revision, offset, length, _, pages, _, _ = root
    if magic != b'CTARC002' or revision != generation or pages:
        raise ValueError('Expected a committed inline manifest')
    pos = offset
    sizes = {}
    while pos < offset + length:
        _, count = struct.unpack_from('<II', raw, pos)
        pos += 8
        for _ in range(count):
            start, _, _, stored, _ = struct.unpack_from('<QQHHI', raw, pos)
            sizes[start] = stored
            pos += 24
    tail = len(raw) - offset - length
    cursor = 128
    gaps = [tail] if tail else []
    for start, stored in sorted(sizes.items()):
        if start > cursor:
            gaps.append(start - cursor)
        cursor = start + stored
    if offset > cursor:
        gaps.append(offset - cursor)
    return 128 + length + sum(sizes.values()), tail, gaps


class Vacuum(unittest.TestCase):
    def setUp(self):
        """Give each test a private directory for the archive and cold snapshots."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.archive = self.root / 'snapshot.cta'

    def create(self, files):
        """Build a fresh archive directly from the supplied source frames."""
        invoke(CLI, 'stream', self.archive, '--archive', *FLAGS, data=b''.join(frames(files)))

    def update(self, changes, *flags):
        """Apply source-free changes and return the publication report."""
        return invoke(CLI, 'archive-update', self.archive, *flags, data=b''.join(frames(changes)))

    def space(self, generation):
        """Check occupied, obsolete and unpublished byte counts against raw extents."""
        live, tail, gaps = inline_space(self.archive.read_bytes(), generation)
        total = self.archive.stat().st_size
        info = invoke(CLI, 'archive-space', self.archive)
        self.assertEqual(info['generation'], generation)
        self.assertEqual(info['fileBytes'], total)
        self.assertEqual(info['liveBytes'], live)
        self.assertEqual(info['deadBytes'], total - live)
        self.assertEqual(info['tailBytes'], tail)
        self.assertEqual(info['gaps'], len(gaps))
        self.assertEqual(info['largestGapBytes'], max(gaps, default=0))
        self.assertIs(info['recommended'], total - live >= MIN_DEAD and (total - live) * 4 >= total)
        return info

    def vacuum(self, generation, compacted, *flags):
        """Reconcile the vacuum report with physical sizes and the selected root."""
        before = self.archive.stat().st_size
        result = invoke(CLI, 'archive-vacuum', self.archive, *flags)
        after = self.archive.stat().st_size
        self.assertIs(result['compacted'], compacted)
        self.assertIs(result['skipped'], not compacted)
        self.assertEqual(result['generation'], generation)
        self.assertEqual(result['beforeBytes'], before)
        self.assertEqual(result['afterBytes'], after)
        self.assertEqual(result['reclaimedBytes'], before - after)
        self.assertEqual(invoke(CLI, 'archive-verify', self.archive)['generation'], generation)
        if compacted:
            self.assertLess(after, before)

    def compare_cold(self, files):
        """Compare the graph and every index to a fresh build in reversed source order."""
        cold = self.root / 'cold'
        unpacked = self.root / 'unpacked'
        invoke(CLI, 'stream', cold, *FLAGS, data=b''.join(frames(dict(reversed(files.items())))))
        invoke(CLI, 'unpack', self.archive, unpacked)
        self.assertEqual({p.name for p in cold.iterdir()}, {p.name for p in unpacked.iterdir()})
        for path in cold.iterdir():
            self.assertEqual(path.read_bytes(), (unpacked / path.name).read_bytes(), path.name)

    def wait_status(self, status):
        """Wait for the newline after a complete worker record, never parse a prefix."""
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            data = status.read_bytes()
            if data.endswith(b'\n'):
                return json.loads(data)
            time.sleep(0.01)
        self.fail('vacuum did not publish a terminal report')

    def test_background(self):
        """A reader blocks publication without delaying the PID or changing old bytes."""
        files = fixture(36, 1)
        self.create(files)
        files['z.c'] = 'int run(void){return 7;}'
        self.update({'z.c': files['z.c']})
        before = self.space(2)
        status = self.root / 'job.json'
        with self.archive.open('rb') as reader:
            fcntl.flock(reader, fcntl.LOCK_SH)
            start = invoke(CLI, 'VACUUM', '(VERBOSE, ANALYZE)', self.archive, '--background', status)
            self.assertGreater(start['pid'], 0)
            self.assertEqual(start['generation'], 2)
            self.assertEqual(status.read_bytes(), b'')
            self.assertEqual(reader.read(), self.archive.read_bytes())
        report = self.wait_status(status)
        self.assertEqual(report['state'], 'completed')
        self.assertEqual(report['result']['before'], before)
        self.assertEqual(report['result']['after'], self.space(3))
        self.assertTrue(report['result']['compacted'])
        self.compare_cold(files)

        skip = self.root / 'skip.json'
        invoke(CLI, 'VACUUM', self.archive, '--background', skip)
        self.assertTrue(self.wait_status(skip)['result']['skipped'])
        rewrite = self.root / 'full.json'
        invoke(CLI, 'VACUUM', 'FULL', self.archive, '--background', rewrite)
        self.assertEqual(self.wait_status(rewrite)['result']['generation'], 4)
        self.assertEqual(invoke(CLI, 'archive-verify', self.archive)['generation'], 4)

    def test_background_replaced_inode(self):
        """A same-generation replacement cannot be overwritten by an older worker."""
        self.create(fixture(8, 1))
        status = self.root / 'job.json'
        replacement = self.root / 'other.cta'
        invoke(CLI, 'stream', replacement, '--archive', *FLAGS, data=b''.join(frames(fixture(12, 1))))
        original = replacement.read_bytes()
        with self.archive.open('rb') as reader:
            # Keep the worker out of its critical section until the path has changed.
            fcntl.flock(reader, fcntl.LOCK_SH)
            start = invoke(CLI, 'VACUUM', 'FULL', self.archive, '--background', status)
            self.assertEqual(start['generation'], 1)
            replacement.replace(self.archive)
        report = self.wait_status(status)
        self.assertEqual(report['state'], 'failed')
        self.assertTrue(report['error'])
        self.assertEqual(self.archive.read_bytes(), original)

    def test_background_errors(self):
        """Reserve the status exclusively. A corrupt payload fails in the child."""
        self.create(fixture(8, 1))
        status = self.root / 'job.json'
        status.write_bytes(b'previous')
        invoke(CLI, 'VACUUM', 'FULL', self.archive, '--background', status, fail=True)
        self.assertEqual(status.read_bytes(), b'previous')
        invoke(CLI, 'VACUUM', self.archive, '--background', fail=True)
        invoke(CLI, 'VACUUM', self.archive, '--background', self.archive, fail=True)
        damaged = bytearray(self.archive.read_bytes())
        damaged[128] ^= 1
        self.archive.write_bytes(damaged)
        target = self.root / 'failure.json'
        invoke(CLI, 'VACUUM', self.archive, '--background', target)
        report = self.wait_status(target)
        self.assertEqual(report['state'], 'failed')
        self.assertTrue(report['error'])
        self.assertEqual(self.archive.read_bytes(), damaged)

    def test_direct_vacuum_and_analyze(self):
        """Plain VACUUM ignores the automatic threshold. ANALYZE and a clean pass do no writes."""
        self.create(fixture(8, 1))
        self.update({'z.c': 'int run(void){return 9;}'})
        before = self.space(2)
        self.assertGreater(before['deadBytes'], 0)
        self.assertFalse(before['recommended'])
        original = self.archive.read_bytes()
        self.assertEqual(invoke(CLI, 'AnAlYzE', self.archive), before)
        self.assertEqual(self.archive.read_bytes(), original)
        result = invoke(CLI, 'VACUUM', self.archive)
        self.assertIs(result['compacted'], True)
        self.assertEqual(result['generation'], 3)
        self.assertEqual(result['reclaimedBytes'], before['deadBytes'])
        self.assertEqual(self.space(3)['deadBytes'], 0)
        clean = self.archive.read_bytes()
        skipped = invoke(CLI, 'vacuum', self.archive)
        self.assertIs(skipped['skipped'], True)
        self.assertEqual(skipped['generation'], 3)
        self.assertEqual(self.archive.read_bytes(), clean)

    def test_direct_full(self):
        """FULL deliberately republishes a clean archive while keeping its logical contents."""
        files = fixture(14, 1)
        self.create(files)
        with self.archive.open('rb') as old:
            result = invoke(CLI, 'VACUUM', 'FULL', self.archive)
            self.assertNotEqual(self.archive.stat().st_ino, os.fstat(old.fileno()).st_ino)
        self.assertIs(result['compacted'], True)
        self.assertIs(result['skipped'], False)
        self.assertEqual(result['reclaimedBytes'], 0)
        self.assertEqual(result['generation'], 2)
        self.assertEqual(self.space(2)['deadBytes'], 0)
        self.compare_cold(files)

    def test_direct_diagnostics(self):
        """Both option syntaxes expose the exact before and after measurements."""
        self.create(fixture(19, 1))
        self.update({'z.c': 'int run(void){return 7;}'})
        before = self.space(2)
        result = invoke(CLI, 'vAcUuM', 'VerBoSe', 'Analyze', self.archive)
        self.assertEqual(result['before'], before)
        after = self.space(3)
        self.assertEqual(result['after'], after)
        self.assertEqual(after['deadBytes'], 0)
        forced = invoke(CLI, 'vacuum', '(FuLL, VERBOSE, aNaLyZe)', self.archive)
        self.assertEqual(forced['before'], after)
        self.assertEqual(forced['after'], self.space(4))
        self.assertIs(forced['compacted'], True)
        verbose = invoke(CLI, 'VACUUM', 'VERBOSE', self.archive)
        self.assertEqual(verbose['before'], forced['after'])
        self.assertNotIn('after', verbose)
        analyzed = invoke(CLI, 'VACUUM', 'ANALYZE', self.archive)
        self.assertEqual(analyzed['after'], forced['after'])
        self.assertNotIn('before', analyzed)

    def test_invalid_direct_options(self):
        """Reject unknown and duplicate options before touching even a dirty archive."""
        self.create(fixture(6, 1))
        self.update({'z.c': 'int run(void){return 3;}'})
        original = self.archive.read_bytes()
        invalid = [('FULL', 'missing'), ('FULL', 'full'), ('VERBOSE', 'verbose'),
                   ('ANALYZE', 'analyze'), ('(FULL, full)',), ('(FULL, BOGUS)',),
                   ('(VERBOSE,)',), ('(FULL,,ANALYZE)',), ('(FULL',), ('()',)]
        for options in invalid:
            with self.subTest(options=options):
                invoke(CLI, 'VACUUM', *options, self.archive, fail=True)
                self.assertEqual(self.archive.read_bytes(), original)
        invoke(CLI, 'ANALYZE', 'FULL', self.archive, fail=True)
        self.assertEqual(self.archive.read_bytes(), original)

    def test_rewrite_with_open_reader(self):
        """A pinned descriptor keeps the old bytes. Subsequent updates use the next generation."""
        files = fixture(48, 2)
        self.create(files)
        self.assertEqual(self.space(1)['deadBytes'], 0)
        changed = {'z.c': files['z.c'].replace('00000', '00012')}
        self.update(changed)
        info = self.space(2)
        self.assertGreater(info['deadBytes'], 0)
        self.assertFalse(info['recommended'])
        raw = self.archive.read_bytes()
        self.vacuum(2, False, '--auto')
        self.assertEqual(raw, self.archive.read_bytes())
        self.archive.chmod(0o640)
        with self.archive.open('rb') as old:
            self.vacuum(3, True)
            self.assertEqual(raw, old.read())
        self.assertEqual(self.archive.stat().st_mode & 0o777, 0o640)
        self.assertEqual(self.space(3)['deadBytes'], 0)
        edit = {'lib/00012.c': None}
        self.assertEqual(self.update(edit)['generation'], 4)
        files.update(changed)
        del files['lib/00012.c']
        self.compare_cold(files)

    def test_clean_shared_pages(self):
        """Repeated data and a paged directory are counted only once on a fresh pack."""
        base = self.root / 'base'
        invoke(CLI, 'stream', base, data=b''.join(frames(fixture(1, 1))))
        # Share the final docs chunk with graph.ctg in addition to the 255 repeats.
        graph = (base / 'graph.ctg').read_bytes()
        (base / 'docs.ndjson').write_bytes(b'Z' * (256 * 16384) + graph)
        packed = invoke(CLI, 'pack', base, self.archive)
        self.assertEqual(packed['reused'], 256)
        raw = self.archive.read_bytes()
        self.assertGreater(struct.unpack_from('<8s7Q', raw)[5], 4096)
        info = invoke(CLI, 'archive-space', self.archive)
        self.assertGreater(info['sharedBytes'], 0)
        self.assertEqual(128 + info['payloadBytes'] + info['directoryBytes'], len(raw))
        self.assertEqual(info['liveBytes'], len(raw))
        self.assertEqual(info['deadBytes'], 0)
        self.vacuum(1, False)
        self.assertEqual(raw, self.archive.read_bytes())
        (base / 'docs.ndjson').write_bytes(b'Y' * (128 * 16384))
        invoke(CLI, 'pack', base, self.archive)
        self.vacuum(3, True)
        self.assertEqual(invoke(CLI, 'archive-space', self.archive)['deadBytes'], 0)
        restored = self.root / 'restored'
        invoke(CLI, 'unpack', self.archive, restored)
        for path in base.iterdir():
            self.assertEqual(path.read_bytes(), (restored / path.name).read_bytes())

    def test_thresholds(self):
        """Isolate the byte floor and fractional threshold with an unpublished tail."""
        base = self.root / 'base'
        invoke(CLI, 'stream', base, data=b''.join(frames(fixture(1, 1))))
        for large in (False, True):
            self.archive = self.root / f'threshold-{large}.cta'
            if large:
                (base / 'docs.ndjson').write_bytes(random.Random(173).randbytes(300000))
            invoke(CLI, 'pack', base, self.archive)
            size = self.archive.stat().st_size
            threshold = max(MIN_DEAD, (size + 2) // 3)
            self.assertEqual(threshold > MIN_DEAD, large)
            with self.archive.open('ab') as out:
                out.write(bytes(threshold - 1))
            self.assertFalse(self.space(1)['recommended'])
            self.vacuum(1, False, '--auto')
            with self.archive.open('ab') as out:
                out.write(b'X')
            self.assertTrue(self.space(1)['recommended'])
            self.vacuum(2, True, '--auto')
            self.assertEqual(self.space(2)['fileBytes'], size)

    def deletion_fixture(self):
        """Create enough live data for deletion to cross both policy thresholds."""
        files = fixture(1200, 1)
        self.create(files)
        keep = {name: files[name] for name in ('z.c', 'lib/00000.c')}
        removed = {name: None for name in files if name not in keep}
        return keep, removed

    def test_update_policy(self):
        """Auto maintenance is opt-in and must follow a successful update, including deletes."""
        keep, removed = self.deletion_fixture()
        original = self.archive.read_bytes()
        self.update(removed)
        self.assertTrue(self.space(2)['recommended'])
        before = self.archive.read_bytes()
        invoke(CLI, 'archive-update', self.archive, '--autovacuum', data=b'broken', fail=True)
        self.assertEqual(before, self.archive.read_bytes())
        self.archive.write_bytes(original)
        result = self.update(removed, '--autovacuum')
        self.assertEqual(result['generation'], 3)
        self.assertEqual(result['vacuum']['generation'], 3)
        self.assertIs(result['vacuum']['compacted'], True)
        self.assertEqual(self.space(3)['deadBytes'], 0)
        self.compare_cold(keep)
        result = self.update({'z.c': 'int run(void){return 2;}'}, '--autovacuum')
        self.assertEqual(result['generation'], 4)
        self.assertIs(result['vacuum']['skipped'], True)

    def test_maintenance_failure(self):
        """An append can commit in a directory that forbids staging a replacement."""
        keep, removed = self.deletion_fixture()
        self.root.chmod(0o500)
        try:
            if os.access(self.root, os.W_OK):
                self.skipTest('Current account bypasses directory write permissions')
            result = self.update(removed, '--autovacuum')
        finally:
            self.root.chmod(0o700)
        self.assertEqual(result['generation'], 2)
        self.assertTrue(result['vacuum']['error'])
        self.assertTrue(self.space(2)['recommended'])
        self.compare_cold(keep)
        self.vacuum(3, True, '--auto')

    def test_rewrite_fallback(self):
        """A damaged new root still exposes the same logical revision after vacuum."""
        files = fixture(24, 1)
        self.create(files)
        edit = {'z.c': 'int run(void){return 9;}'}
        self.update(edit)
        self.vacuum(3, True)
        raw = bytearray(self.archive.read_bytes())
        raw[63] ^= 1  # Generation three is in the first 64-byte slot.
        self.archive.write_bytes(raw)
        self.assertEqual(invoke(CLI, 'archive-verify', self.archive)['generation'], 2)
        self.compare_cold(files | edit)

    def test_torn_root(self):
        """A partially published generation must never be resurrected by a rewrite."""
        files = fixture(12, 1)
        self.create(files)
        raw = self.archive.read_bytes()
        self.update({'z.c': 'int run(void){return 0;}'})
        data = self.archive.read_bytes()
        self.archive.write_bytes(data[:96] + raw[96:128] + data[128:])
        self.assertEqual(self.space(1)['tailBytes'], len(data) - len(raw))
        self.vacuum(2, True)
        self.compare_cold(files)

    def test_corrupt_source(self):
        """Space skips payload checks. Vacuum must reject corruption before any publication."""
        self.create(fixture(2, 1))
        raw = bytearray(self.archive.read_bytes())
        offset = struct.unpack_from('<8s7Q', raw)[2]
        for position in (128, offset):
            damaged = raw + b'unpublished'
            damaged[position] ^= 1
            self.archive.write_bytes(damaged)
            if position == 128:
                self.space(1)
            else:
                invoke(CLI, 'archive-space', self.archive, fail=True)
            invoke(CLI, 'archive-vacuum', self.archive, fail=True)
            self.assertEqual(self.archive.read_bytes(), damaged)

    def test_overlapping_extents(self):
        """Reject overlapping frames even if the root and directory are intact."""
        def checksum(data):
            """Compute CTARC002 FNV-1a to make the synthetic directory readable."""
            value = 14695981039346656037
            for byte in data:
                value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
            return value

        for start in (128, 129):
            # Two distinct, individually valid payloads share a start or partially overlap.
            directory = bytearray()
            for index, offset, data in [(0, 128, b'abcd'), (1, start, b'abcde'[start-128:])]:
                directory.extend(struct.pack('<IIQQHHI', index, 1, offset, checksum(data), len(data), len(data), 0))
            prefix = struct.pack('<8s6Q', b'CTARC002', 1, 133, len(directory), checksum(directory), 0, 0)
            raw = prefix + struct.pack('<Q', checksum(prefix)) + bytes(64) + b'abcde' + directory
            self.archive.write_bytes(raw)
            invoke(CLI, 'archive-space', self.archive, fail=True)
            invoke(CLI, 'archive-vacuum', self.archive, fail=True)
            self.assertEqual(self.archive.read_bytes(), raw)

    def test_parent_alias(self):
        """Allow a directory alias like macOS /tmp, retaining leaf protections."""
        self.create(fixture(3, 1))
        self.update({'z.c': 'int run(void){return 5;}'})
        parent = self.root / 'alias'
        parent.symlink_to(self.root, target_is_directory=True)
        result = invoke(CLI, 'archive-vacuum', parent/self.archive.name)
        self.assertTrue(result['compacted'])
        self.assertEqual(result['directorySyncError'], 0)
        self.assertEqual(invoke(CLI, 'archive-verify', self.archive)['generation'], 3)

    def test_forwarding(self):
        """Compare page reuse across isolated changes, shifted cuts, growth and shrink."""
        files = fixture(1024, 1)
        self.create(files)
        noop = self.update({})
        self.assertEqual(noop['forwarded'], noop['chunks'])
        self.assertGreater(noop['forwarded'], 8)
        change = {'z.c': files['z.c'].replace('00000', '00900')}
        result = self.update(change)
        self.assertGreater(result['forwarded'], 0)
        self.assertLessEqual(result['forwarded'], result['reused'])
        files.update(change)
        self.compare_cold(files)
        growth = {f'lib/add{i}.c': f'int added{i}(void){{return {i};}}' for i in range(300)}
        self.update(growth)
        self.update({path: None for path in growth})
        target = self.root / 'roundtrip'
        invoke(CLI, 'unpack', self.archive, target)
        for path in target.iterdir():
            self.assertEqual(path.read_bytes(), (self.root/'cold'/path.name).read_bytes())

    def test_unsafe_paths(self):
        """Never replace symlinks, special files or one name of a hard-linked archive."""
        self.create(fixture(3, 1))
        self.update({'z.c': 'int run(void){return 5;}'})
        before = self.archive.read_bytes()
        alias = self.root / 'alias'
        alias.symlink_to(self.archive)
        for target in (alias, self.root, self.root / 'missing'):
            invoke(CLI, 'archive-vacuum', target, fail=True)
        self.assertTrue(alias.is_symlink())
        hardlink = self.root / 'linked.cta'
        os.link(self.archive, hardlink)
        invoke(CLI, 'archive-vacuum', self.archive, fail=True)
        self.assertTrue(hardlink.samefile(self.archive))
        self.assertEqual(self.archive.read_bytes(), before)


if __name__ == '__main__':
    CLI = sys.argv[1]
    unittest.main(argv=[sys.argv[0], *sys.argv[2:]])
