"""Exercise immutable edge-page reuse on both local patches and streamed remaps."""
import json
import os
from pathlib import Path
from random import Random
import struct
import subprocess
import sys
import tempfile
import unittest

from blocks import check_io
from segmented import fixture
from stream import frames, invoke


REDIRECTED = 0x400


def overflow_offset(data):
    """Follow all five primary directories to the end of the string pool."""
    _, version, _, nodes, edges, sites, strings = struct.unpack_from('<7I', data)
    pos = 36
    for section, rows in enumerate((nodes, sites, edges, nodes)):
        if section == 2 and version & ~REDIRECTED == 519:
            rows, = struct.unpack_from('<I', data, pos)
            pos += 4
        end, = struct.unpack_from('<Q', data, pos + 8 * ((rows + 255) // 256))
        pos = (pos + end + 1023) // 1024 * 1024
    length, = struct.unpack_from('<Q', data, pos + 8 * ((strings + 8191) // 8192))
    return pos + length


def resolve_overflow(data, tables):
    """Check the two sparse directories independently before replacing tombstones."""
    pos = overflow_offset(data)
    for table in tables:
        count, = struct.unpack_from('<I', data, pos)
        pos += 4
        payload = pos + count * 16
        previous, size = -1, 0
        for i in range(count):
            page, length, offset = struct.unpack_from('<IIQ', data, pos + i * 16)
            assert previous < page < len(table) and length and length % 32 == 0 and offset == size
            assert table[page][0] == 255 and not any(table[page][1:])
            table[page] = data[payload+offset:payload+offset+length]
            previous = page
            size += length
        pos = payload + size
        assert all(page[0] != 255 for page in table)
    assert pos == len(data)


def edge_pages(data):
    """Read CTG directories independently, including padding and reserved incoming slots."""
    _, version, _, nodes, edges, sites = struct.unpack_from('<6I', data)
    pos = 36
    tables = []
    for section, rows in enumerate((nodes, sites, edges)):
        if section == 2 and version & ~REDIRECTED == 519:
            rows, = struct.unpack_from('<I', data, pos)
            pos += 4
        count = (rows + 255) // 256
        offsets = struct.unpack_from(f'<{count+1}Q', data, pos)
        if section:
            tables.append([data[pos+a:pos+b] for a, b in zip(offsets, offsets[1:])])
        pos += offsets[-1]
        if version != 7:
            pos = (pos + 1023) // 1024 * 1024
    if version & REDIRECTED:
        resolve_overflow(data, tables)
    return tables


def dirty_pages(old, new):
    """Dropped trailing pages do not contribute bytes to a new directory."""
    return [page for i, page in enumerate(new) if i >= len(old) or old[i] != page]


class EdgeBlocks(unittest.TestCase):
    def setUp(self):
        """Keep the current snapshot and the reference builds in separate directories."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.flags = ('--incremental', '--semantic', '--segmented')
        self.serial = 0

    def build(self, path, files):
        """Build in a different input order from the delta."""
        invoke(CLI, 'stream', path, *self.flags, data=b''.join(frames(dict(reversed(files.items())))))

    def start(self, files):
        """Pin the original revision for an independent undo comparison."""
        self.files = files.copy()
        self.current = self.root/'base'
        self.build(self.current, files)
        self.initial = (self.current/'graph.ctg').read_bytes()

    def edit(self, changes, patched, remap=False):
        """Verify sidecars, graph bytes, physical writes and actual encoded page counts."""
        self.serial += 1
        target = self.root/f'edit{self.serial}'
        cold = self.root/f'cold{self.serial}'
        source = self.current/'graph.ctg'
        before = source.read_bytes()
        result = invoke(CLI, 'update', self.current, target, data=b''.join(frames(changes)))
        self.assertEqual(result['patched'], patched)
        self.assertTrue(invoke(CLI, 'verify', target)['verified'])
        self.assertEqual(before, source.read_bytes())
        self.files.update(changes)
        self.build(cold, self.files)
        self.assertEqual({p.name for p in target.iterdir()}, {p.name for p in cold.iterdir()})
        for item in cold.iterdir():
            if remap and item.name == 'symbols.cts':
                # CT-105 deliberately preserves the dense permutation plus a
                # translation. Query both sides of the changed ordinal range.
                self.assertEqual((target/item.name).read_bytes()[:8], b'CTSYMB05')
                for name in ('target00000', 'target00600', 'target00767', 'another'):
                    self.assertEqual(invoke(CLI, 'symbol', target, name),
                                     invoke(CLI, 'symbol', cold, name))
                continue
            self.assertTrue(item.read_bytes() == (target/item.name).read_bytes(), item.name)
        after = (target/'graph.ctg').read_bytes()
        check_io(before, after, result['graphIO'])
        for field, old, new in zip(('callBlocks', 'reverseBlocks'), edge_pages(before), edge_pages(after)):
            self.assertEqual(result[field], len(dirty_pages(old, new)), field)
        self.current = target
        return result

    def test_transfer(self):
        """Shift ownership across an empty caller, then move to a distant target and undo."""
        files = fixture(2050, 1)
        files['z.c'] = ('int run(void){return target00000();}\nint spacer(void){return 0;}\n'
                        'int other(void){return 1;}\n')
        self.start(files)
        moved = files['z.c'].replace('target00000()', '0').replace('return 1;', 'return target00000();')
        result = self.edit({'z.c': moved}, True)
        self.assertEqual((result['callBlocks'], result['reverseBlocks']), (1, 0))
        self.edit({'z.c': files['z.c']}, True)
        result = self.edit({'z.c': moved.replace('00000', '02049')}, True)
        self.assertEqual((result['callBlocks'], result['reverseBlocks']), (1, 2))
        self.edit({'z.c': files['z.c']}, True)
        self.assertEqual(self.initial, (self.current/'graph.ctg').read_bytes())

    def test_streamed_changes(self):
        """Growing a file or introducing unknown names must leave the local patch path."""
        files = fixture(1024, 1)
        self.start(files)
        change = files['z.c'].replace('return 1;', 'return target01023();')
        result = self.edit({'z.c': change}, False)
        self.assertEqual((result['callBlocks'], result['reverseBlocks']), (1, 1))
        self.edit({'z.c': files['z.c'].replace('target00000', 'unknown_name')}, False)
        self.edit({'z.c': files['z.c']}, False)
        self.assertEqual(self.initial, (self.current/'graph.ctg').read_bytes())

    def test_remap_archive(self):
        """Borrow real archive ranges while an inserted declaration changes ordinals."""
        files = fixture(768, 1)
        self.start(files)
        archive = self.root/'base.cta'
        invoke(CLI, 'pack', self.current, archive)
        path = 'lib/00600.c'
        added = 'int another(void){return target00000();}\n' + files[path]
        for body in (added, files[path]):
            change = {path: body}
            self.edit(change, False, remap=True)
            invoke(CLI, 'archive-update', archive, data=b''.join(frames(change)))
            invoke(CLI, 'archive-verify', archive)
            restored = self.root/f'restored{self.serial}'
            invoke(CLI, 'unpack', archive, restored)
            for item in self.current.iterdir():
                self.assertTrue(item.read_bytes() == (restored/item.name).read_bytes(), item.name)
        self.assertEqual(self.initial, (self.current/'graph.ctg').read_bytes())

    def test_damaged_base(self):
        """Do not publish a replacement when a candidate page fails graph validation."""
        files = fixture(64, 1)
        self.start(files)
        data = bytearray(self.initial)
        offset = data.index(edge_pages(self.initial)[0][0])
        data[offset + 1] ^= 1
        (self.current/'graph.ctg').write_bytes(data)
        destination = self.root/'damaged'
        delta = {'z.c': files['z.c'] + 'int extra(void){return 0;}'}
        invoke(CLI, 'update', self.current, destination, data=b''.join(frames(delta)), fail=True)
        self.assertFalse(destination.exists())

    def test_interleaved_spill(self):
        """A spilled batch can be split around borrowed spans at either end or in the middle."""
        random = Random(123)
        head = ''.join(f'def f{i}(): return {i}\n' for i in range(256)) + 'def run():\n'
        files = {}
        for i in range(12):
            calls = ''.join(f'    f{random.randrange(256)}()\n' for _ in range(4096))
            files[f'p{i:02d}.py'] = head + calls
        self.start(files)
        changes = {name: body.replace('    f', '     f') for name, body in files.items()
                   if int(name[1:3]) not in (0, 4, 9, 11)}
        changes['p11.py'] = files['p11.py'] + '    f1()\n'
        target = self.root/'spill'
        env = dict(os.environ, CT_SCRATCH_BYTES='0', CT_SCRATCH_STATS='1')
        child = subprocess.run([CLI, 'update', self.current, target], env=env,
                               input=b''.join(frames(changes)), capture_output=True, check=True, timeout=40)
        self.assertFalse(json.loads(child.stdout)['patched'])
        after = (target/'graph.ctg').read_bytes()
        old = edge_pages(self.initial)[0]
        new = edge_pages(after)[0]
        dirty = dirty_pages(old, new)
        self.assertLess(len(dirty), len(new))
        records = [json.loads(line) for line in child.stderr.splitlines() if line.startswith(b'{')]
        calls, = [r for r in records if r.get('scratch') == 'calls']
        self.assertGreater(calls['written'], 0)
        self.assertEqual(calls['written'], calls['read'])
        self.assertLessEqual(calls['written'], sum(map(len, dirty)))
        self.edit(changes, False)
        self.assertTrue(after == (self.current/'graph.ctg').read_bytes())


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
