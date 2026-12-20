"""Compare segmented updates against fresh builds and dense caller queries."""
from pathlib import Path
import struct
import sys
import tempfile
import unittest

from stream import frames, invoke


def reverse_offset(data):
    """Skip the header and both aligned compressed sections using their end offsets."""
    offset = 36
    for count_index in (3, 5):
        count = struct.unpack_from('<I', data, 4*count_index)[0]
        end = struct.unpack_from('<Q', data, offset+8*((count+255)//256))[0]
        offset = (offset+end+1023)//1024*1024
    return offset


def fixture(count, calls):
    """Create populated groups between two targets plus a partial final group."""
    files = {f'lib/{i:05}.c': f'int target{i:05}(void){{return {i};}}\n'
                             f'int local{i:05}(void){{return target{i:05}();}}\n'
             for i in range(count)}
    files['z.c'] = 'int run(void){' + 'target00000();'*calls + 'return 1;}'
    return files


class Segmented(unittest.TestCase):
    def setUp(self):
        """Keep all revisions isolated, including failed corruption checks."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def build(self, folder, files, segmented=True):
        """Verify a cold stream and its advertised graph revision."""
        options = ['--incremental', '--semantic']
        if segmented:
            options.append('--segmented')
        invoke(CLI, 'stream', folder, *options, data=b''.join(frames(files)))
        invoke(CLI, 'verify', folder)
        if segmented:
            self.assertEqual(struct.unpack_from('<I', (folder/'graph.ctg').read_bytes(), 4)[0], 519)

    def edit(self, original, files, delta):
        """Require full output parity even if the segment changes capacity class."""
        output = self.root/(original.name+'-next')
        cold = self.root/(original.name+'-cold')
        result = invoke(CLI, 'update', original, output, data=b''.join(frames(delta)))
        invoke(CLI, 'verify', output)
        files.update(delta)
        self.build(cold, files)
        for item in cold.iterdir():
            self.assertTrue((output/item.name).read_bytes() == item.read_bytes(), item.name)
        return output, result

    def test_distant(self):
        """Moving a call between distant groups only touches the endpoint pages."""
        files = fixture(2050, 1)
        base = self.root/'base'
        self.build(base, files)
        initial = files['z.c']
        changed = {'z.c': initial.replace('00000', '02049')}
        after, result = self.edit(base, files, changed)
        dense = self.root/'dense'
        self.build(dense, files, False)
        self.assertEqual(invoke(CLI, 'export', after), invoke(CLI, 'export', dense))
        for key in ('lib/00000.c:1:5', 'lib/02049.c:1:5'):
            self.assertEqual(invoke(CLI, 'callers', after, key), invoke(CLI, 'callers', dense, key))
        back, reverse = self.edit(after, files, {'z.c': initial})
        self.assertEqual((base/'graph.ctg').read_bytes(), (back/'graph.ctg').read_bytes())
        for edit in (result, reverse):
            self.assertTrue(edit['patched'])
            self.assertEqual(edit['nodeBlocks'], 2)
            self.assertGreater(edit['reverseBlocks'], 0)
            self.assertLessEqual(edit['reverseBlocks'], 4)

    def test_capacity_change(self):
        """Moving many parallel sites must fall back without exposing partial edits."""
        files = fixture(360, 65)
        base = self.root/'base'
        self.build(base, files)
        changed = {'z.c': files['z.c'].replace('00000', '00359')}
        output, result = self.edit(base, files, changed)
        self.assertFalse(result['patched'])
        callers = invoke(CLI, 'callers', output, 'lib/00359.c:1:5', '--limit', '128')
        self.assertEqual(len(callers['rows']), 66)

    def test_invalid_slot_count(self):
        """Reject impossible physical dimensions even on a metadata-only read."""
        for index, files in enumerate(({'empty.c': ''}, {'one.c': 'int a(){return 1;}'})):
            base = self.root/str(index)
            self.build(base, files)
            path = base/'graph.ctg'
            data = bytearray(path.read_bytes())
            struct.pack_into('<I', data, reverse_offset(data), 1)
            path.write_bytes(data)
            invoke(CLI, 'stats', base, fail=True)


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
