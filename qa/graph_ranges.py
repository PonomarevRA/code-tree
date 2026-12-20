"""Reject a full-graph allocation during archive decoding or verification."""
from pathlib import Path
import sys
import tempfile
import unittest

from stream import frames, invoke


class GraphRanges(unittest.TestCase):
    def test_many_pages(self):
        """Exercise every numeric table and eviction of many different strings."""
        files = {}
        for i in range(256):
            # Irregular identifiers prevent an unrealistically small string pool.
            names = [f'f{(i*129+j)*2654435761 & 0xffffffff:08x}' for j in range(129)]
            rows = [f'int {names[j]}(void){{return {names[j-1]}();}}' for j in range(1,129)]
            files[f'lib/{i:04}.c'] = f'int {names[0]}(void){{return 0;}}\n' + '\n'.join(rows)
        with tempfile.TemporaryDirectory() as folder:
            archive = Path(folder) / 'test.cta'
            invoke(CLI, 'stream', archive, '--archive', '--semantic', '--incremental', '--segmented',
                   data=b''.join(frames(files)))
            result = invoke(PROBE, archive)
            self.assertEqual(result['nodes'], 256*130)  # Includes a translation unit per file.
            self.assertEqual(result['edges'], 256*128)
            self.assertGreater(result['graphBytes'], 262144)
            self.assertLessEqual(result['verifyMax'], 65536)
            self.assertLessEqual(result['openMax'], 65536)


if __name__ == '__main__':
    CLI, PROBE = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
