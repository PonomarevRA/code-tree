"""Check one-file snapshot storage, including transactional and source-free updates."""
from pathlib import Path
import struct
import subprocess
import json
import time
import os
import sys
import tempfile
import unittest

from archive_io import digest
from segmented import fixture
from stream import frames, invoke


class Archive(unittest.TestCase):
    def setUp(self):
        """Keep the container outside its input and all unpack destinations."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.base = self.root / 'base'
        self.archive = self.root / 'snapshot.cta'

    def build(self, destination, files, *options):
        """Provide independent reference bytes through the ordinary stream command."""
        invoke(CLI, 'stream', destination, '--incremental', '--semantic', '--segmented',
               *options, data=b''.join(frames(files)))
        self.assertTrue(invoke(CLI, 'verify', destination)['verified'])

    def check_restore(self, expected, name, generation):
        """Require a complete byte-identical snapshot including optional sidecars."""
        dest = self.root / name
        sizes = {p.name: p.stat().st_size for p in expected.iterdir()}
        info = invoke(CLI, 'archive-verify', self.archive)
        result = invoke(CLI, 'unpack', self.archive, dest)
        self.assertEqual(result['restoredBytes'], sum(sizes.values()))
        for stats in (info, result):
            self.assertEqual(stats['generation'], generation)
            self.assertEqual(stats['files'], len(sizes))
            self.assertEqual(stats['bytes'], sum(sizes.values()))
        self.assertEqual(set(sizes), {p.name for p in dest.iterdir()})
        for artifact in sizes:
            self.assertTrue((dest / artifact).read_bytes() == (expected / artifact).read_bytes(), artifact)
        self.assertTrue(invoke(CLI, 'verify', dest)['verified'])
        return dest

    def test_changed_chunks(self):
        """Changing a distant call target must grow the archive by less than a fresh snapshot."""
        files = fixture(1536, 1)
        self.build(self.base, files)
        initial = invoke(CLI, 'pack', self.base, self.archive)
        self.assertGreater(initial['chunks'], initial['files'])
        self.assertGreater(initial['written'], 0)
        before = self.archive.stat()
        change = {'z.c': files['z.c'].replace('00000', '01535')}
        updated = invoke(CLI, 'archive-update', self.archive, data=b''.join(frames(change)))
        after = self.archive.stat()
        self.assertEqual(before.st_ino, after.st_ino)
        self.assertEqual(updated['restoredBytes'], 0)
        self.assertGreater(updated['reused'], 0)
        self.assertLess(updated['reused'], updated['chunks'])
        self.assertGreater(after.st_size, before.st_size)
        self.assertLess(after.st_size - before.st_size, updated['bytes'])
        self.assertGreater(updated['written'], 0)
        self.assertLess(updated['written'], updated['bytes'])
        cold = self.root / 'cold'
        self.build(cold, files | change)
        self.check_restore(cold, 'updated', initial['generation'] + 1)

    def test_directory_pages(self):
        """Large manifests must reuse data, handle no-ops and reject a corrupt page."""
        files = fixture(8192, 1)
        self.build(self.base, files)
        info = invoke(CLI, 'pack', self.base, self.archive)
        initial = self.archive.read_bytes()
        root = struct.unpack_from('<8s7Q', initial)
        self.assertEqual(root[0], b'CTARC002')
        self.assertGreater(root[5], 4096)
        self.assertLess(root[3], root[5])
        self.assertEqual(invoke(CLI, 'pack', self.base, self.archive)['written'], 0)
        self.assertEqual(self.archive.read_bytes(), initial)
        offset, = struct.unpack_from('<Q', initial, root[2])
        damaged = bytearray(initial)
        damaged[offset] ^= 1
        bad = self.root/'corrupt.cta'
        bad.write_bytes(damaged)
        invoke(CLI, 'archive-verify', bad, fail=True)
        invoke(CLI, 'unpack', bad, self.root/'broken', fail=True)
        self.assertFalse((self.root/'broken').exists())
        delta = {'z.c': files['z.c'].replace('00000', '07000')}
        change = invoke(CLI, 'archive-update', self.archive, data=b''.join(frames(delta)))
        self.assertGreater(change['reused'], 0)
        cold = self.root/'large'
        self.build(cold, files | delta)
        self.check_restore(cold, 'large-restored', info['generation']+1)

    def test_direct_and_compact(self):
        """A compact archive retains only the live revision and leaves its input intact."""
        files = fixture(90, 2)
        options = ['--archive', '--incremental', '--semantic', '--segmented']
        data = b''.join(frames(files))
        first = invoke(CLI, 'stream', self.archive, *options, data=data)
        invoke(CLI, 'stream', self.archive, *options, data=data, fail=True)
        changed = {'z.c': files['z.c'].replace('00000', '00001')}
        invoke(CLI, 'archive-update', self.archive, data=b''.join(frames(changed)))
        old = self.archive
        original = old.read_bytes()
        self.archive = self.root / 'compact.cta'
        invoke(CLI, 'archive-compact', old, self.archive)
        invoke(CLI, 'archive-compact', old, self.archive, fail=True)
        self.assertEqual(old.read_bytes(), original)
        self.assertLess(self.archive.stat().st_size, len(original))
        self.build(self.base, files | changed)
        self.check_restore(self.base, 'restored', first['generation'])

    def test_mapped_queries(self):
        """No command may depend on a writable temporary extraction directory."""
        files = {'a.zzq': 'fn f(){ f(); }'}
        self.build(self.base, files, '--probabilistic', '--docs')
        invoke(CLI, 'pack', self.base, self.archive)
        env = dict(os.environ, TMPDIR=str(self.root/'missing'), CT_ARCHIVE_CACHE_BYTES='0')
        for cmd in ('stats', 'export', 'verify', 'profile'):
            expected = invoke(CLI, cmd, self.base)
            result = subprocess.run([CLI, cmd, self.archive], env=env, capture_output=True, check=True)
            self.assertEqual(expected, json.loads(result.stdout))
        changed = {'a.zzq': 'fn g(){ g(); }'}
        # This checks direct archive access without extraction. Leave space
        # for the tiny update's derived records when TMPDIR is unavailable.
        env['CT_SCRATCH_BYTES'] = '65536'
        delta = subprocess.run([CLI, 'archive-update', self.archive], env=env,
                               input=b''.join(frames(changed)), capture_output=True, check=True)
        self.assertEqual(json.loads(delta.stdout)['restoredBytes'], 0)
        cold = self.root / 'cold'
        self.build(cold, changed, '--probabilistic', '--docs')
        self.check_restore(cold, 'direct', 2)

    def test_background(self):
        """A job must publish a complete independent generation and leave its source intact."""
        self.build(self.base, fixture(300, 2))
        invoke(CLI, 'pack', self.base, self.archive)
        target = self.root / 'new.cta'
        child = subprocess.run([CLI, 'archive-compact', self.archive, target, '--background'],
                               check=True, capture_output=True, preexec_fn=lambda: os.close(0))
        info = json.loads(child.stdout)
        self.assertEqual(info['generation'], 1)
        status = self.root / 'new.cta.status'
        for _ in range(200):
            if status.read_text():
                break
            time.sleep(.05)
        self.assertEqual(status.read_text(), 'completed\n')
        self.assertEqual(invoke(CLI, 'export', self.archive), invoke(CLI, 'export', target))
        invoke(CLI, 'archive-compact', self.archive, target, '--background', fail=True)

    def test_noop_and_failure(self):
        """Identical data and incomplete deltas preserve every byte of the live archive."""
        self.build(self.base, {'a.py': 'def run(): return 7'})
        first = invoke(CLI, 'pack', self.base, self.archive)
        original = self.archive.read_bytes()
        for stats in (invoke(CLI, 'pack', self.base, self.archive),
                      invoke(CLI, 'archive-update', self.archive, data=b''.join(frames({})))):
            self.assertEqual(stats['written'], 0)
            self.assertEqual(stats['generation'], first['generation'])
        invoke(CLI, 'archive-update', self.archive, data=b'CTSTREAM1\nPUT 4 9\na.pyx', fail=True)
        self.assertEqual(original, self.archive.read_bytes())
        restored = self.check_restore(self.base, 'restored', first['generation'])
        marker = restored / 'keep'
        marker.write_text('unchanged')
        invoke(CLI, 'unpack', self.archive, restored, fail=True)
        self.assertEqual(marker.read_text(), 'unchanged')

    def assert_pack_rejected(self, folder):
        """
        Reject an inconsistent folder before creating a destination directory
        or writing any byte of the live archive.
        """
        fresh = self.root / 'new' / 'invalid.cta'
        original = self.archive.read_bytes()
        invoke(CLI, 'pack', folder, fresh, fail=True)
        self.assertFalse(fresh.parent.exists())
        invoke(CLI, 'pack', folder, self.archive, fail=True)
        self.assertEqual(self.archive.read_bytes(), original)

    def test_mixed_index_rejected_before_publication(self):
        """
        Refuse foreign index artifacts on create and repack, leaving the old
        generation byte-identical and ready for a no-op update.
        """
        other = self.root / 'other'
        self.build(self.base, {'x.py': 'def alpha():\n    """First."""\n    return 1'}, '--docs')
        self.build(other, {'x.py': 'def bravo():\n    """Other."""\n    return 1'}, '--docs')
        initial = invoke(CLI, 'pack', self.base, self.archive)
        original = self.archive.read_bytes()
        expected = invoke(CLI, 'export', self.base)
        for name in ('facts.cti', 'symbols.cts', 'bindings.ctb', 'docs.ndjson'):
            with self.subTest(artifact=name):
                path = self.base / name
                saved = path.read_bytes()
                foreign = (other / name).read_bytes()
                self.assertNotEqual(saved, foreign)
                path.write_bytes(foreign)
                try:
                    self.assert_pack_rejected(self.base)
                finally:
                    path.write_bytes(saved)
                self.assertEqual(self.archive.read_bytes(), original)
                self.assertEqual(invoke(CLI, 'export', self.archive), expected)
                update = invoke(CLI, 'archive-update', self.archive, data=b''.join(frames({})))
                self.assertEqual((update['generation'], update['written']), (initial['generation'], 0))
                self.assertEqual(self.archive.read_bytes(), original)
        replaced = invoke(CLI, 'pack', other, self.archive)
        self.check_restore(other, 'valid', replaced['generation'])

    def test_undeclared_index_files(self):
        """
        Reject even valid sidecars that the source index does not declare.
        A failed replacement must leave the previous index usable for updates.
        """
        self.build(self.base, {'x.py': 'def bravo():\n    """Other."""\n    return 2'}, '--docs')
        initial = invoke(CLI, 'pack', self.base, self.archive)
        original = self.archive.read_bytes()
        source = b''.join(frames({'x.py': 'def alpha(): return 1'}))
        cases = [
            ((), ('symbols.cts', 'bindings.ctb')),
            (('--index',), ('symbols.cts', 'bindings.ctb', 'docs.ndjson')),
            (('--incremental',), ('docs.ndjson',)),
            (('--incremental', '--segmented'), ('docs.ndjson',)),
        ]
        for i, (flags, extras) in enumerate(cases):
            folder = self.root / f'candidate-{i}'
            invoke(CLI, 'stream', folder, '--semantic', *flags, data=source)
            for name in extras:
                with self.subTest(flags=flags, extra=name):
                    path = folder / name
                    self.assertFalse(path.exists())
                    path.write_bytes((self.base / name).read_bytes())
                    try:
                        self.assert_pack_rejected(folder)
                    finally:
                        path.unlink()
        update = invoke(CLI, 'archive-update', self.archive, data=b''.join(frames({})))
        self.assertEqual((update['generation'], update['written']), (initial['generation'], 0))
        self.assertEqual(self.archive.read_bytes(), original)

    def test_missing_index_files(self):
        """
        Removing any declared component must fail before creating or replacing a target.
        """
        self.build(self.base, {'x.py': 'def alpha(): return 1'}, '--docs')
        invoke(CLI, 'pack', self.base, self.archive)
        for name in ('facts.cti', 'symbols.cts', 'bindings.ctb', 'docs.ndjson'):
            with self.subTest(missing=name):
                path = self.base / name
                backup = path.rename(self.root / name)
                try:
                    self.assert_pack_rejected(self.base)
                finally:
                    backup.rename(path)

    def test_graph_only_pack(self):
        """
        A graph without an index remains readable across creation and replacement.
        """
        for generation, name in enumerate(('alpha', 'bravo', 'charlie'), 1):
            folder = self.root / name
            source = {'x.py': f'def {name}():\n    """A comment."""\n    pass'}
            flags = ('--docs',) if generation == 2 else ()
            invoke(CLI, 'stream', folder, *flags, data=b''.join(frames(source)))
            result = invoke(CLI, 'pack', folder, self.archive)
            self.assertEqual((result['generation'], result['files']), (generation, 1 + len(flags)))
            self.check_restore(folder, f'restored-{name}', generation)

    def test_repack(self):
        """A second pack publishes the new artifact set and drops removed sidecars."""
        self.build(self.base, {'lib.zzq': 'fn run(x) { return x; }'}, '--probabilistic')
        self.assertTrue((self.base / 'profile.ctp').is_file())
        first = invoke(CLI, 'pack', self.base, self.archive)
        plain = self.root / 'plain'
        self.build(plain, {'lib.py': 'def run(x): return x'})
        second = invoke(CLI, 'pack', plain, self.archive)
        self.assertEqual(second['generation'], first['generation'] + 1)
        self.check_restore(plain, 'plain-restore', second['generation'])

    def assert_rejected(self, image, *, foreign_root):
        """Refusal must preserve every byte, both generations and the destination path."""
        self.archive.write_bytes(image)
        before = self.archive.stat()
        output = self.root / 'forbidden'
        actions = [
            ('archive-verify', self.archive), ('verify', self.archive), ('stats', self.archive),
            ('pack', self.base, self.archive), ('archive-update', self.archive),
            ('archive-vacuum', self.archive), ('archive-compact', self.archive, output),
            ('unpack', self.archive, output),
        ]
        if foreign_root:
            # Raw ranges and metadata-only maintenance inspect just the container.
            actions.extend([('archive-read', self.archive, 'graph.ctg', 0, 1),
                            ('archive-space', self.archive), ('archive-vacuum', self.archive, '--auto')])
        for args in actions:
            with self.subTest(command=args[0]):
                invoke(CLI, *map(str, args), data=b''.join(frames({'new.py': 'def f(): pass'})), fail=True)
                self.assertFalse(output.exists())
                self.assertEqual(self.archive.read_bytes(), image)
                after = self.archive.stat()
                self.assertEqual((after.st_ino, after.st_mtime_ns), (before.st_ino, before.st_mtime_ns))

    def test_foreign_roots(self):
        """A checksum-valid older root must never select the other generation silently."""
        self.build(self.base, fixture(2, 1))
        invoke(CLI, 'pack', self.base, self.archive)
        invoke(CLI, 'archive-update', self.archive, data=b''.join(frames({'new.py': 'def g(): pass'})))
        original = self.archive.read_bytes()
        for slots in [(0, 64), (0,), (64,)]:
            with self.subTest(slots=slots):
                image = bytearray(original)
                for slot in slots:
                    self.assertEqual(image[slot:slot + 8], b'CTARC002')
                    image[slot:slot + 8] = b'CTARC001'
                    struct.pack_into('<Q', image, slot + 56, digest(image[slot:slot + 56]))
                self.assert_rejected(image, foreign_root=True)

    def test_foreign_graph_in_current_archive(self):
        """A correct container checksum does not authorize a pre-release graph."""
        self.build(self.base, fixture(2, 1))
        graph = bytearray((self.base / 'graph.ctg').read_bytes())
        self.assertLessEqual(len(graph), 16384)
        for version in range(2, 7):
            with self.subTest(version=version):
                struct.pack_into('<I', graph, 4, version)
                directory = struct.pack('<IIQQHHI', 0, 1, 128, digest(graph), len(graph), len(graph), 0)
                root = struct.pack('<8s6Q', b'CTARC002', 1, 128 + len(graph), len(directory),
                                   digest(directory), 0, 0)
                image = root + struct.pack('<Q', digest(root)) + bytes(64) + graph + directory
                self.assert_rejected(image, foreign_root=False)

    def test_interrupted_publication(self):
        """Ignore an unpublished append or torn second root, then allow another publish."""
        self.build(self.base, fixture(50, 1))
        first = invoke(CLI, 'pack', self.base, self.archive)
        original = self.archive.read_bytes()
        other = self.root / 'other'
        self.build(other, fixture(60, 1))
        invoke(CLI, 'pack', other, self.archive)
        full = self.archive.read_bytes()
        # CTARC002 has two 64-byte root slots. Simulate a stop before and midway
        # through publishing the new pointer, with the appended data already durable.
        self.assertTrue(original.startswith(b'CTARC002'))
        for prefix in (64, 96):
            self.archive.write_bytes(full[:prefix] + original[prefix:128] + full[128:])
            self.check_restore(self.base, f'recovered-{prefix}', first['generation'])
        invoke(CLI, 'pack', other, self.archive)
        self.check_restore(other, 'republished', first['generation'] + 1)

    def test_corruption(self):
        """Both verification and extraction must reject a damaged initial generation."""
        self.build(self.base, fixture(40, 2))
        invoke(CLI, 'pack', self.base, self.archive)
        data = bytearray(self.archive.read_bytes())
        data[len(data) // 2] ^= 0x40
        for index, payload in enumerate([data, data[:64]]):
            damaged = self.root / f'bad-{index}'
            damaged.write_bytes(payload)
            dest = self.root / f'dest-{index}'
            invoke(CLI, 'archive-verify', damaged, fail=True)
            invoke(CLI, 'unpack', damaged, dest, fail=True)
            self.assertFalse(dest.exists())

    def test_unexpected_inputs(self):
        """Only regular snapshot files may be packed, including when their names are valid."""
        self.build(self.base, {'a.py': 'def run(): return 7'})
        extra = self.base / 'source.py'
        extra.write_text('ignored = 42')
        invoke(CLI, 'pack', self.base, self.archive, fail=True)
        self.assertFalse(self.archive.exists())
        extra.unlink()
        graph = self.base / 'graph.ctg'
        original = graph.rename(self.root / 'outside')
        graph.symlink_to(original)
        invoke(CLI, 'pack', self.base, self.archive, fail=True)
        self.assertFalse(self.archive.exists())

    def test_archive_profile(self):
        """An archived profile rebinds an unchanged caller after a target-only update."""
        files = {'lib.zzq': 'spark twice(x)\n    return x + x\n',
                 'use.zzq': 'spark run(x)\n    return twice(x) // PRIVATE_ARCHIVE_SENTINEL\n'}
        self.build(self.base, files, '--probabilistic')
        first = invoke(CLI, 'pack', self.base, self.archive)
        self.assertNotIn(b'PRIVATE_ARCHIVE_SENTINEL', self.archive.read_bytes())
        self.assertEqual(invoke(CLI, 'profile', self.archive), invoke(CLI, 'profile', self.base))
        before = invoke(CLI, 'profile', self.base)['profiles'][0]
        self.assertEqual([e['name'] for e in before['links']], ['twice'])
        change = {'lib.zzq': files['lib.zzq'].replace('twice', 'triple')}
        invoke(CLI, 'archive-update', self.archive, data=b''.join(frames(change)))
        cold = self.root / 'cold'
        self.build(cold, files | change, '--probabilistic')
        restored = self.check_restore(cold, 'updated', first['generation'] + 1)
        self.assertEqual(invoke(CLI, 'profile', self.archive), invoke(CLI, 'profile', restored))
        self.assertEqual(invoke(CLI, 'export', self.archive), invoke(CLI, 'export', restored))
        after = invoke(CLI, 'profile', restored)['profiles'][0]
        self.assertEqual(after['links'], [])


if __name__ == '__main__':
    CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
