"""Check native worker isolation, ordering and stream failures."""
import sys
import tempfile
import unittest
from pathlib import Path
from stream import frames, invoke


class Workers(unittest.TestCase):
    def setUp(self):
        """Each test owns its publication parent."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def test_canonical(self):
        """Exercise pending lanes, deep delimiters, settings and single-file barriers."""
        files = {'tsconfig.json': '{"compilerOptions":{"baseUrl":"."}}'}
        for i in range(90):
            files[f'{i}.ts'] = f'export function f{i}(){{return '+('('*50)+'2'+(')'*50)+';}'
            files[f'{i}.cs'] = f'class A{i} {{ int Run() {{ return {i}; }} }}'
            if i == 20:
                files['big.c'] = 'int large(void){return 2;}'+' '*300000
        data = b''.join(frames(files))
        reference = {}
        for count in (1, 2, 4, 8):
            dest = self.root/str(count)
            invoke(CLI, 'stream', dest, '--jobs', str(count), '--incremental', '--semantic', data=data)
            result = {p.name:p.read_bytes() for p in dest.iterdir()}
            if reference:
                self.assertEqual(result, reference)
            reference = result

    def test_abort(self):
        """Reject duplicate pending keys, incomplete frames and out-of-range budgets atomically."""
        part = b''.join(frames({'a.py':'pass'}))
        duplicate = part[:-4]+part[10:]
        for jobs, payload in [(2,duplicate), (4,part[:-3]), (0,part), (9,part)]:
            dest = self.root/'bad'
            invoke(CLI, 'stream', dest, '--jobs', str(jobs), data=payload, fail=True)
            self.assertFalse(dest.exists())


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
