"""Decoder coverage belongs to CLI inventory, independent of graph identity."""

import fcntl
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

from stream import frames, invoke


class InputSummary(unittest.TestCase):
    """Every read runs in a fresh process without access to an earlier stderr stream."""

    def setUp(self):
        """A recognized good input keeps strict decoding failures visible."""
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.src = self.root / 'project'
        self.src.mkdir()
        (self.src / 'ok.py').write_text('def run(): pass\n')
        self.bad = self.src / 'private-name.py'
        self.flags = ['--semantic', '--incremental', '--segmented', '--skip-nontext', '--jobs', '2']

    def build(self, name, *args):
        """Return the actual directory or archive after CLI publication."""
        dest = self.root / name
        invoke(CLI, 'build', self.src, dest, *self.flags, *args)
        return dest

    def check(self, dest, accepted=1, **reasons):
        """Check the exact public shape and the denominator independently of graph nodes."""
        actual = invoke(CLI, 'input-summary', dest)
        skipped = sum(reasons.values())
        self.assertEqual(actual, dict(status='known', inputs=accepted+skipped, accepted=accepted,
                                     skipped=skipped, reasons=reasons))

    def test_rebuild_and_privacy(self):
        """Adding, repeating or dropping a skipped path leaves identical CTARC and CTI."""
        base = self.build('base', '--archive')
        self.check(base)
        self.bad.write_bytes(b'hidden-source\0CANARY-472')
        for name in ('one', 'two'):
            dest = self.build(name, '--archive')
            self.check(dest, binary=1)
            self.assertEqual(base.read_bytes(), dest.read_bytes())
            self.assertEqual(invoke(CLI, 'changed-files', base, dest), {'files': []})
            record = self.root / f'.{name}.ctinputs'
            self.assertEqual(record.stat().st_mode & 0o077, 0)
            for secret in (b'CANARY-472', b'hidden-source', self.bad.name.encode(), bytes(self.src)):
                self.assertNotIn(secret, record.read_bytes())
        self.bad.unlink()
        after = self.build('after', '--archive')
        self.check(after)
        self.assertEqual(after.read_bytes(), base.read_bytes())

    def test_parser_errors_are_accepted_inputs(self):
        """Invalid UTF-8, wide text and binary are distinct from language diagnostics."""
        self.bad.write_bytes(b'abc\0')
        (self.src / 'bad.lua').write_bytes(b'\xff\xfe\x00')
        (self.src / 'bad.cpp').write_bytes(b'\xc1')
        (self.src / 'oops.py').write_text('def missing()\n    return 42\n')
        dest = self.build('snapshot')
        shutil.rmtree(self.src)
        self.check(dest, 2, binary=1, **{'invalid-wide': 1, 'invalid-utf8': 1})
        stats = invoke(CLI, 'stats', dest)
        local = subprocess.check_output([Path(CLI).absolute(), 'input-summary', '.'], cwd=dest)
        self.assertEqual(json.loads(local), invoke(CLI, 'input-summary', dest))
        self.assertEqual(stats['diagnostics']['failedFileCount'], 1)
        self.assertEqual(stats['providers']['native-python'], dict(files=2, errors=1))

    def test_delta_and_correction(self):
        """Retire one skipped input at a time and preserve deleted-file semantics."""
        self.bad.write_bytes(b'a\0')
        (self.src / 'second.py').write_bytes(b'\xf3')
        base = self.build('start')
        same, removed, fixed = (self.root / name for name in ('same', 'removed', 'fixed'))
        invoke(CLI, 'update', base, same, data=b''.join(frames({})))
        self.check(same, binary=1, **{'invalid-utf8': 1})
        deleted = b''.join(frames({self.bad.name: None}))
        delta = invoke(CLI, 'update', same, removed, data=deleted)
        self.assertEqual(delta['deleted'], 0)
        self.check(removed, **{'invalid-utf8': 1})
        self.assertEqual(invoke(CLI, 'changed-files', base, removed)['files'], [])
        for entry in base.iterdir():
            self.assertEqual(entry.read_bytes(), (removed / entry.name).read_bytes())
        invoke(CLI, 'update', removed, fixed, data=deleted, fail=True)
        self.assertFalse(fixed.exists())
        body = 'def valid(): pass\n'
        invoke(CLI, 'update', removed, fixed, data=b''.join(frames({'second.py': body})))
        self.check(fixed, 2)
        self.assertEqual(invoke(CLI, 'changed-files', removed, fixed)['files'], ['second.py'])
        self.bad.unlink()
        (self.src / 'second.py').write_text(body)
        clean = self.build('clean')
        for entry in clean.iterdir():
            self.assertEqual(entry.read_bytes(), (fixed / entry.name).read_bytes())

    def test_archive_roundtrip(self):
        """Pin the summary on pack, failed and valid updates, vacuum, compact and unpack."""
        self.bad.write_bytes(b'a\0')
        folder = self.build('folder')
        archive, compact, restore = (self.root / name for name in ('packed', 'compact', 'restored'))
        invoke(CLI, 'pack', folder, archive)
        self.check(archive, binary=1)
        previous = archive.read_bytes()
        for delta in ({'ok.py': 'x\0'}, {self.bad.name: None, 'absent.py': None}):
            invoke(CLI, 'archive-update', archive, data=b''.join(frames(delta)), fail=True)
            self.check(archive, binary=1)
            self.assertEqual(archive.read_bytes(), previous)
        invoke(CLI, 'archive-update', archive, data=b''.join(frames({self.bad.name: None})))
        self.assertEqual(archive.read_bytes(), previous)
        self.check(archive)
        invoke(CLI, 'archive-update', archive, '--autovacuum',
               data=b''.join(frames({'add.py': 'def another(): pass'})))
        self.check(archive, 2)
        invoke(CLI, 'VACUUM', 'FULL', archive)
        self.check(archive, 2)
        invoke(CLI, 'archive-compact', archive, compact)
        self.check(compact, 2)
        invoke(CLI, 'unpack', compact, restore)
        self.check(restore, 2)

    def test_old_damaged_and_stale(self):
        """Missing, corrupt and mismatched inventories cannot claim any known counts."""
        self.bad.write_bytes(b'\0')
        archive = self.build('packed', '--archive')
        old = self.root / 'old'
        shutil.copyfile(archive, old)
        unknown = {'status': 'unknown'}
        self.assertEqual(invoke(CLI, 'input-summary', old), unknown)
        invoke(CLI, 'archive-update', old, data=b''.join(frames({'add.py': 'def old(): pass'})))
        self.assertEqual(invoke(CLI, 'input-summary', old), unknown)
        record = self.root / '.packed.ctinputs'
        saved = record.read_bytes()
        for damaged in (saved[:-1], saved[:-1] + bytes([saved[-1] ^ 1])):
            record.write_bytes(damaged)
            self.assertEqual(invoke(CLI, 'input-summary', archive), unknown)
        record.write_bytes(saved)
        self.check(archive, binary=1)
        old.replace(archive)
        self.assertEqual(invoke(CLI, 'input-summary', archive), unknown)

    def test_stale_update_after_inventory_only_commit(self):
        """Hold a PUT open while another writer changes only the rejected inputs."""
        self.bad.write_bytes(b'\0')
        archive = self.build('race', '--archive')
        previous = archive.read_bytes()
        with subprocess.Popen([CLI, 'archive-update', archive], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as writer:
            try:
                # More than a pipe buffer proves that the child already read the base revision.
                body = b'#' * (2 << 20)
                writer.stdin.write(f'CTSTREAM1\nPUT 5 {len(body)}\nok.py'.encode() + body)
                writer.stdin.flush()
                self.check(archive, binary=1)
                invoke(CLI, 'archive-update', archive, data=b''.join(frames({self.bad.name: None})))
                out, err = writer.communicate(input=b'END\n', timeout=20)
            finally:
                if writer.poll() is None:
                    writer.kill()
        self.assertEqual(writer.returncode, 1, (out, err))
        self.assertIn(b'stale input inventory', err)
        self.assertEqual(archive.read_bytes(), previous)
        self.check(archive)

    def test_sparse_update_and_unrelated_removal(self):
        """A single page edit keeps all accepted files and unrelated rejections in scope."""
        self.bad.write_bytes(b'\0')
        for n in range(320):
            (self.src / f'f{n:03}.py').write_text(f'def f{n}(): return 0\n')
        archive = self.build('sparse', '--archive')
        self.check(archive, 321, binary=1)
        for change, count in [({'f041.py': 'def f41(): return 1\n'}, 321), ({'f036.py': None}, 320),
                              ({self.bad.name: 'def repaired(): pass\n'}, 321)]:
            invoke(CLI, 'archive-update', archive, data=b''.join(frames(change)))
            self.check(archive, count, **({} if self.bad.name in change else {'binary': 1}))

    def test_same_generation_pack_from_predecessor(self):
        """An unchanged byte stream cannot prove coverage of an older input set."""
        clean = self.build('clean')
        self.bad.write_bytes(b'\0')
        skipped = self.build('skipped')
        dest = self.root / 'snapshot.cta'
        invoke(CLI, 'pack', skipped, dest)
        before = dest.read_bytes()
        self.check(dest, binary=1)
        (self.root / '.clean.ctinputs').unlink()
        self.assertEqual(invoke(CLI, 'pack', clean, dest)['written'], 0)
        self.assertEqual(dest.read_bytes(), before)
        self.assertEqual(invoke(CLI, 'input-summary', dest), {'status': 'unknown'})
        invoke(CLI, 'pack', skipped, dest)
        self.check(dest, binary=1)

    def inventory_pair(self):
        """Build identical logical snapshots which differ only in rejected inputs."""
        clean = self.build('clean')
        self.bad.write_bytes(b'\0')
        dest = self.root / 'output'
        dest.mkdir()
        archive = self.build('output/archive', '--archive')
        self.check(archive, binary=1)
        return clean, archive

    def test_read_only_parent(self):
        """Reject unrecordable inventory-only edits while preserving ordinary archive writes."""
        clean, archive = self.inventory_pair()
        folder = archive.parent
        record = folder / '.archive.ctinputs'
        before = archive.read_bytes(), record.read_bytes()
        folder.chmod(0o500)
        try:
            if os.access(folder, os.W_OK):
                self.skipTest('privileged user bypasses the directory permission check')
            for args, data in [(['pack', clean, archive], b''),
                               (['archive-update', archive], b''.join(frames({self.bad.name: None})))]:
                with self.subTest(operation=args[0]):
                    result = subprocess.run([CLI, *args], input=data, capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertFalse(result.stdout)
                    self.assertIn(b'inventory', result.stderr)
                    self.assertEqual((archive.read_bytes(), record.read_bytes()), before)
                    self.check(archive, binary=1)
            noop = invoke(CLI, 'archive-update', archive, data=b''.join(frames({})))
            self.assertEqual(noop['written'], 0)
            self.check(archive, binary=1)
            update = invoke(CLI, 'archive-update', archive, data=b''.join(frames({'ok.py': 'def bar(): pass'})))
            self.assertGreater(update['written'], 0)
            self.assertEqual(invoke(CLI, 'input-summary', archive), {'status': 'unknown'})
        finally:
            folder.chmod(0o700)

    def test_pack_and_put_share_input_revision(self):
        """Block the archive commit while two writers attempt to use its previous inventory."""
        clean, archive = self.inventory_pair()
        before = archive.read_bytes()
        data = b''.join(frames({'ok.py': 'def bar(): pass\n'}))
        with archive.open('rb') as reader:
            fcntl.flock(reader, fcntl.LOCK_SH)
            pack = subprocess.Popen([CLI, 'pack', clean, archive], stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE)
            time.sleep(.08)
            put = subprocess.Popen([CLI, 'archive-update', archive], stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            try:
                put.stdin.write(data)
                put.stdin.close()
                put.stdin = None
                time.sleep(.15)
                with (archive.parent / '.archive.ctinputs').open('rb') as record:
                    with self.assertRaises(BlockingIOError):
                        fcntl.flock(record, fcntl.LOCK_SH | fcntl.LOCK_NB)
                fcntl.flock(reader, fcntl.LOCK_UN)
                packed, pack_error = pack.communicate(timeout=5)
                updated, update_error = put.communicate(timeout=5)
            finally:
                fcntl.flock(reader, fcntl.LOCK_UN)
                for proc in (pack, put):
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
        self.assertEqual(pack.returncode, 0, pack_error)
        self.assertEqual(json.loads(packed)['written'], 0)
        if put.returncode:
            self.assertEqual(put.returncode, 1, update_error)
            self.assertFalse(updated)
            self.assertEqual(archive.read_bytes(), before)
        else:
            self.assertEqual(json.loads(updated)['generation'], 2)
        self.check(archive)

    def test_no_overwrite(self):
        """Preserve a foreign sidecar or a symlink even when the graph succeeds."""
        other = self.root / 'unrelated'
        other.write_bytes(b'preserve me')
        (self.root / '.directory.ctinputs').symlink_to(other)
        (self.root / '.archive.ctinputs').write_bytes(other.read_bytes())
        for name, flags in [('directory', []), ('archive', ['--archive'])]:
            dest = self.root / name
            result = subprocess.run([CLI, 'build', self.src, dest, *self.flags, *flags],
                                    capture_output=True, check=True)
            self.assertEqual(json.loads(result.stderr), {'inputSummary': 'unknown'})
            self.assertEqual(invoke(CLI, 'input-summary', dest), {'status': 'unknown'})
            self.assertEqual((self.root / f'.{name}.ctinputs').read_bytes(), b'preserve me')
        self.assertTrue((self.root / '.directory.ctinputs').is_symlink())


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
