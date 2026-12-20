"""Exercise direct prefix-directory seeks, expansion and CTFACT page roots."""
from pathlib import Path
import sys
import tempfile
import unittest

from cache_check import INDEX, rows
from stream import frames, invoke


class PageChecks(unittest.TestCase):
    def setUp(self):
        """Keep a single project and multi-page, multibyte common path prefixes."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.serial = 0
        self.files = {'CMakeLists.txt': 'add_compile_definitions(A)\n'}
        for n in range(513):
            self.files[f'папка/dir/{n:04}.c'] = f'#ifdef A\nint f{n}(){{return {n};}}\n#endif\n'
        self.base = self.root/'initial'
        self.build(self.base)

    def test_deferred_settings(self):
        """A repeated source skips settings. A second source must see its CMake definition."""
        first = 'папка/dir/0002.c'
        second = 'папка/dir/0510.c'
        data = b''.join(frames({first:self.files[first]}))
        row = invoke(CLI, 'update', self.base, self.root/'repeat', data=data)
        self.assertEqual((row['parsed'],row['summaryFiles']), (0,0))
        self.change({first:self.files[first], second:self.files[second].replace('510;', '42;')})

    def build(self, destination):
        """Always regenerate the oracle using the public streaming interface."""
        invoke(CLI,'stream',destination,'--incremental','--semantic',data=b''.join(frames(self.files)))

    def change(self, batch):
        """Require byte-identical cold results, including leaves, roots and sidecars."""
        self.serial += 1
        target, cold = self.root/f'delta{self.serial}', self.root/f'cold{self.serial}'
        result = invoke(CLI,'update',self.base,target,data=b''.join(frames(batch)))
        for name, body in batch.items():
            if body is None:
                del self.files[name]
            else:
                self.files[name] = body
        self.build(cold)
        for item in cold.iterdir():
            self.assertTrue(item.read_bytes()==(target/item.name).read_bytes(),item.name)
        self.base = target
        return result

    def test_seek_boundaries(self):
        """Both page ends and the final partial group inherit the first group's project."""
        for n in (1,63,64,128,513):
            name = sorted(self.files)[n]
            body = self.files[name]
            result = self.change({name:body.replace('return ', 'return 1 + ')})
            self.assertTrue(result['fastUpdate'])
            self.assertEqual(result['decodedFiles'],1)
            self.assertEqual(result['reusedRecords'],len(self.files)-1)
            self.assertEqual(self.change({name:self.files[name]})['decodedFiles'],0)
        self.assertEqual(len(list(rows(self.base))),len(self.files))

    def test_expand(self):
        """A second PUT or change of structure must restore the entire file set."""
        first,last = sorted(self.files)[64],sorted(self.files)[-1]
        self.change({first:self.files[first]+'\n',last:self.files[last]+'\n'})
        self.change({first:self.files[first]+'int extra(){return f1();}\n'})
        self.change({'a.c':'int added(){return extra();}'})
        self.change({last:None})

    def test_integrity(self):
        """An untouched leaf, an anchor and the table length all fail before publication."""
        path = self.base/'facts.cti'
        data = path.read_bytes()
        self.assertEqual(data[4:10], INDEX)
        self.assertEqual(data[10] & 0x70, 0x10)
        table = len(data)-16-int.from_bytes(data[-16:-8],'little')
        for pos in (40,table//2,table+10,-9,-1):
            bad = bytearray(data)
            bad[pos] ^= 1
            path.write_bytes(bad)
            name = sorted(self.files)[-1]
            invoke(CLI,'update',self.base,self.root/'bad',
                   data=b''.join(frames({name:self.files[name]})),fail=True)
            self.assertFalse((self.root/'bad').exists())


if __name__=='__main__':
    CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
