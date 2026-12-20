"""Check persistent name-page translations against independent dense symbol lookups."""
from pathlib import Path
import struct
import sys
import tempfile
import unittest

from stream import frames, invoke


def build(folder, files):
    """A fresh segmented graph starts with dense name pages."""
    invoke(CLI, 'stream', folder, '--semantic', '--incremental', '--segmented',
           data=b''.join(frames(files)))


def permutation(data, count):
    """Extract only the physical pages and their offsets, excluding revision headers."""
    parts = (count+255)//256
    end = struct.unpack_from('<Q', data, 60+8*parts)[0]
    return data[60:60+end]


class Indirection(unittest.TestCase):
    def setUp(self):
        """Use many identical names and unrelated unique names across page boundaries."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.files = {f'm{i:04}.c': f'int same(void){{return {i};}}\nint u{i}(void){{return {i};}}'
                      for i in range(310)}
        self.current = self.root/'base'
        build(self.current, self.files)
        original = (self.current/'symbols.cts').read_bytes()
        self.count = struct.unpack_from('<I', original, 8+12)[0]
        self.names = permutation(original, self.count)
        self.serial = 0

    def edit(self, changes, overlay=True):
        """Verify exact order, truncation, stale rows and reuse after a chain of updates."""
        self.serial += 1
        output = self.root/f'edit{self.serial}'
        cold = self.root/f'cold{self.serial}'
        invoke(CLI, 'update', self.current, output, data=b''.join(frames(changes)))
        invoke(CLI, 'verify', output)
        for name, text in changes.items():
            if text is None:
                del self.files[name]
            else:
                self.files[name] = text
        build(cold, self.files)
        index = (output/'symbols.cts').read_bytes()
        if overlay:
            self.assertEqual(index[:8], b'CTSYMB05')
            self.assertEqual(permutation(index, self.count), self.names)
        else:
            self.assertEqual(index, (cold/'symbols.cts').read_bytes())
        for name in ('same', 'u0', 'u1', 'u309', 'aa', 'zz', 'missing'):
            for limit in (3, 999) if name == 'same' else (10,):
                args = (name, '--limit', str(limit))
                self.assertEqual(invoke(CLI, 'symbol', output, *args), invoke(CLI, 'symbol', cold, *args))
        self.current = output

    def test_chain(self):
        """Compose insertions, removals and replacements, keeping surviving identities."""
        key = 'm0001.c:1:5'
        identity = invoke(CLI, 'stable', self.current, key)
        self.edit({'a.c': 'int same(void){return 1;}\nint aa(void){return 2;}'})
        self.edit({'a.c': 'int same(void){return 2;}\nint aa(void){return 2;}'})
        self.edit({'m0000.c': None, 'z.c': 'int zz(void){return 0;}'})
        self.edit({'m0309.c': 'int aa(void){return 4;}', 'a.c': None})
        self.assertEqual(invoke(CLI, 'stable', self.current, key), identity)
        self.edit({f'm{i:04}.c': None for i in range(100, 200)}, overlay=False)

    def test_undo(self):
        """Deleting only the inserted rows restores the original dense permutation."""
        self.edit({'first.c': 'int same(void){return 1;}'})
        self.edit({'first.c': None}, overlay=False)

    def test_damage(self):
        """Neither a query nor another update may accept a damaged translation."""
        self.edit({'m0000.c': None})
        index = self.current/'symbols.cts'
        raw = bytearray(index.read_bytes())
        raw[-21] ^= 1
        index.write_bytes(raw)
        invoke(CLI, 'symbol', self.current, 'same', fail=True)
        invoke(CLI, 'update', self.current, self.root/'bad', data=b''.join(frames({})), fail=True)


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
