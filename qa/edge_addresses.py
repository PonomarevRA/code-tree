"""Prove stable physical edge addresses across resizing, migration and undo."""
from pathlib import Path
from random import Random
import struct
import sys
import tempfile
import unittest

from blocks import check_io
from edge_blocks import REDIRECTED, dirty_pages, edge_pages, overflow_offset
from segmented import reverse_offset
from stream import frames, invoke


def unit(page, permutation=0, seed=195):
    """One full page per file. A permutation changes sites while preserving all degrees."""
    targets = list(range(256))
    if permutation == 256:
        Random(seed).shuffle(targets)
    elif permutation:
        targets[:permutation] = [(17 * i) % permutation for i in range(permutation)]
    source = []
    for row, target in enumerate(targets):
        first = page * 256
        source.append(f'int t{first+row:05}(void){{return 1;}}\n'
                      f'int c{first+row:05}(void){{return t{first+target:05}();}}\n')
    return ''.join(source)


def addresses(graph):
    """Extract absolute offsets from both directories, including their end sentinels."""
    _, version, _, nodes, edges, sites = struct.unpack_from('<6I', graph)
    size, = struct.unpack_from('<Q', graph, 36 + 8 * ((nodes + 255) // 256))
    calls = (36 + size + 1023) // 1024 * 1024
    reverse = reverse_offset(graph)
    if version & ~REDIRECTED == 519:
        edges, = struct.unpack_from('<I', graph, reverse)
        reverse += 4
    for start, count in ((calls, sites), (reverse, edges)):
        offsets = struct.unpack_from(f'<{(count+255)//256+1}Q', graph, start)
        yield [start + offset for offset in offsets]


class Addresses(unittest.TestCase):
    def setUp(self):
        """Exercise several complete groups plus a partial incoming group."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.files = {f'lib/{i:03}.c': unit(i) for i in range(48)}
        self.options = ['--incremental', '--semantic', '--segmented']

    def build(self, name, files, binary=None):
        """Build a complete graph without access to any previous generation."""
        path = self.root / name
        invoke(binary or CLI, 'stream', path, *self.options, data=b''.join(frames(files)))
        return path

    def update(self, base, name, changes, patched=True, fast=False, *, overflow=False, previous=None):
        """Compare exact cold bytes for canonical layouts and full exports for redirects."""
        before = (base / 'graph.ctg').read_bytes()
        target = self.root / name
        record = invoke(CLI, 'update', base, target, data=b''.join(frames(changes)))
        self.assertEqual(record['patched'], patched)
        self.assertEqual(record['fastUpdate'], fast)
        self.assertTrue(invoke(CLI, 'verify', target)['verified'])
        cold = self.build(name + '-cold', (previous or self.files) | changes)
        after = (target / 'graph.ctg').read_bytes()
        version, = struct.unpack_from('<I', after, 4)
        self.assertEqual(bool(version & REDIRECTED), overflow)
        if overflow:
            self.assertEqual(invoke(CLI, 'export', target), invoke(CLI, 'export', cold))
        else:
            self.assertTrue(after == (cold / 'graph.ctg').read_bytes())
        self.assertTrue(before == (base / 'graph.ctg').read_bytes())
        check_io(before, after, record['graphIO'])
        for field, old, new in zip(('callBlocks', 'reverseBlocks'), edge_pages(before), edge_pages(after)):
            self.assertEqual(record[field], len(dirty_pages(old, new)), field)
        return target

    def test_grow_and_shrink(self):
        """Demand an actual size change on both first pages and stable later groups."""
        base = self.build('base', self.files)
        edited = self.update(base, 'edited', {'lib/000.c': unit(0, 50)})
        old = (base / 'graph.ctg').read_bytes()
        new = (edited / 'graph.ctg').read_bytes()
        for a, b in zip(addresses(old), addresses(new)):
            self.assertEqual(a[0], b[0])
            self.assertGreater(b[1], a[1])
            self.assertGreater(len(a), 32)
            self.assertEqual(a[16:], b[16:])
            self.assertTrue(old[a[16]:a[-1]] == new[b[16]:b[-1]])
        restored = self.update(edited, 'restored', {'lib/000.c': unit(0)})
        self.assertTrue(old == (restored / 'graph.ctg').read_bytes())

    def test_overflow_and_stream(self):
        """Cross a size class, then change the site count to exercise the streamed writer."""
        self.options.remove('--segmented')
        base = self.build('dense', self.files)
        edits = {'lib/000.c': unit(0, 256), 'lib/015.c': unit(15, 50)}
        changed = self.update(base, 'overflow', edits, overflow=True)
        original = (base / 'graph.ctg').read_bytes()
        redirected = (changed / 'graph.ctg').read_bytes()
        self.assertEqual(list(addresses(original)), list(addresses(redirected)))
        for starts in addresses(original):
            self.assertEqual(original[starts[16]:starts[-1]], redirected[starts[16]:starts[-1]])
        extra = {'lib/047.c': unit(47).replace('return t12287();', 'return t12287()+t12286();')}
        self.update(changed, 'streamed', extra, patched=False, previous=self.files | edits)
        self.update(base, 'streamed-base', edits | extra, patched=False)

    def test_complete_group_overflow(self):
        """Protect subsequent groups even when all sixteen leading pages overflow."""
        self.options.remove('--segmented')
        base = self.build('base', self.files)
        changes = {f'lib/{i:03}.c': unit(i, 256) for i in range(16)}
        changed = self.update(base, 'changed', changes, overflow=True)
        before = (base / 'graph.ctg').read_bytes()
        after = (changed / 'graph.ctg').read_bytes()
        self.assertEqual(list(addresses(before)), list(addresses(after)))
        for starts in addresses(before):
            self.assertEqual(before[starts[16]:starts[-1]], after[starts[16]:starts[-1]])

    def test_repeat_and_undo(self):
        """Replace, preserve and retire redirects across edits and an archive round trip."""
        base = self.build('base', self.files)
        original = (base / 'graph.ctg').read_bytes()
        archive = self.root / 'live.cta'
        invoke(CLI, 'pack', base, archive)
        changes = [
            {'lib/000.c': unit(0, 256)},
            {'lib/000.c': unit(0, 256, 997), 'lib/017.c': unit(17, 256)},
            {'lib/020.c': unit(20) + '\n// metadata only\n'},
            {'lib/000.c': unit(0)},
            {'lib/017.c': unit(17), 'lib/020.c': unit(20)},
        ]
        files = self.files.copy()
        for i, change in enumerate(changes):
            metadata = i == 2
            base = self.update(base, f'edit{i}', change, previous=files, patched=not metadata,
                               fast=metadata, overflow=i < len(changes)-1)
            files.update(change)
            current = (base / 'graph.ctg').read_bytes()
            self.assertEqual(list(addresses(original)), list(addresses(current)))
            if i == 0:
                starts = next(addresses(original))
                self.assertEqual(len(starts)-2, 47)
                self.assertEqual(original[starts[1]:starts[-1]], current[starts[1]:starts[-1]])
                self.assertEqual(current[starts[0]], 255)
            invoke(CLI, 'archive-update', archive, data=b''.join(frames(change)))
            invoke(CLI, 'archive-verify', archive)
            self.assertEqual(invoke(CLI, 'stats', archive), invoke(CLI, 'stats', base))
            restored = self.root / f'restored{i}'
            invoke(CLI, 'unpack', archive, restored)
            self.assertTrue(current == (restored / 'graph.ctg').read_bytes())
        self.assertTrue(current == original)

    def test_release_whole_group(self):
        """A page can return to the main group even if its individual slot was resized."""
        self.options.remove('--segmented')
        base = self.build('base', self.files)
        small = {'lib/000.c': unit(0, 50)}
        overflow = {'lib/001.c': unit(1, 256)}
        grown = self.update(base, 'small', small)
        large = self.update(grown, 'large', overflow, previous=self.files | small, overflow=True)
        partial = self.update(large, 'partial', {'lib/000.c': unit(0)},
                              previous=self.files | small | overflow, overflow=True)
        restored = self.update(partial, 'undo', {'lib/001.c': unit(1)})
        self.assertTrue((base / 'graph.ctg').read_bytes() == (restored / 'graph.ctg').read_bytes())

    def reject(self, base, damaged):
        """Bypass the outer checksum to exercise the reader's structural checks."""
        check = 2166136261
        for byte in damaged[36:]:
            check = ((check ^ byte) * 16777619) & 0xffffffff
        struct.pack_into('<I', damaged, 32, check)
        (base / 'graph.ctg').write_bytes(damaged)
        invoke(CLI, 'verify', base, fail=True)
        target = self.root / 'rejected'
        changes = {'lib/000.c': unit(0, 50)}
        invoke(CLI, 'update', base, target, data=b''.join(frames(changes)), fail=True)
        self.assertFalse(target.exists())

    def test_damaged_boundary(self):
        """Reject an invalid group tail even with a recomputed body checksum."""
        base = self.build('base', self.files)
        graph = bytearray((base / 'graph.ctg').read_bytes())
        for offsets in addresses(graph):
            damaged = graph.copy()
            damaged[offsets[15]] |= 128
            self.reject(base, damaged)

    def test_damaged_redirects(self):
        """Reject overlapping, truncated, forged, missing or cyclic page addresses."""
        base = self.build('base', self.files)
        edits = {'lib/000.c': unit(0, 256), 'lib/017.c': unit(17, 256)}
        target = self.update(base, 'overflow', edits, overflow=True)
        graph = bytearray((target / 'graph.ctg').read_bytes())
        first = next(addresses(graph))[0]
        index = overflow_offset(graph)
        self.assertEqual(struct.unpack_from('<I', graph, index), (2,))
        for pos, fmt, value in ((index, 'I', 0xffffffff), (index+4, 'I', 1),
                                (index+8, 'I', 0), (index+12, 'Q', 2**64-1),
                                (index+20, 'I', 0), (index+28, 'Q', 0),
                                (first, 'B', 1), (first+1, 'B', 1), (index+36, 'B', 255)):
            with self.subTest(offset=pos):
                damaged = graph.copy()
                struct.pack_into('<'+fmt, damaged, pos, value)
                self.reject(target, damaged)
        self.reject(target, graph[:-1])
        self.reject(target, graph + b'\0')

    def test_legacy(self):
        """Optional second executable checks both reader directions and patch migration."""
        if not LEGACY:
            self.skipTest('pass the previous CLI as a second binary')
        base = self.build('legacy', self.files, LEGACY)
        self.assertTrue(invoke(CLI, 'verify', base)['verified'])
        comments = {'lib/000.c': unit(0) + '\n// metadata only\n'}
        migrated = self.update(base, 'metadata', comments, patched=False, fast=True)
        old = edge_pages((base / 'graph.ctg').read_bytes())
        new = edge_pages((migrated / 'graph.ctg').read_bytes())
        for before, after in zip(old, new):
            # Some pre-redirect writers already aligned groups. Only migrate
            # those produced before the earlier 16-page reserve was introduced.
            unaligned = any(sum(map(len, before[i:i+16])) % 256 != 128
                            for i in range(0, len(before)-15, 16))
            self.assertEqual(bool(dirty_pages(before, after)), unaligned)
        self.update(migrated, 'undo-metadata', {'lib/000.c': unit(0)}, patched=False, fast=True)
        edited = self.update(base, 'migrated', {'lib/000.c': unit(0, 50)})
        self.assertTrue(invoke(LEGACY, 'verify', edited)['verified'])
        overflow = self.update(migrated, 'redirected', {'lib/000.c': unit(0, 256)}, overflow=True)
        invoke(LEGACY, 'verify', overflow, fail=True)
        key = 'lib/000.c:1:5'
        self.assertEqual(invoke(LEGACY, 'callers', edited, key), invoke(CLI, 'callers', edited, key))


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    LEGACY = sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else None
    unittest.main()
