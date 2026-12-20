"""Keep strict streaming and path checks separate from optional directory diagnostics."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from stream import invoke


class DirectoryEncoding(unittest.TestCase):
    """Exercise invalid input at the real CLI boundary."""

    def setUp(self):
        """A good file makes partial output visible when strict validation fails."""
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.source = self.root / 'src'
        self.source.mkdir()
        (self.source / 'ok.lua').write_text('local function valid() end\n')
        self.output = self.root / 'map'

    def test_strict(self):
        """Identify the bad path and keep the destination absent."""
        (self.source / 'mixed.lua').write_bytes(b'local s = "\xf3u"')
        result = subprocess.run([CLI, 'build', self.source, self.output], capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b'"mixed.lua": invalid UTF-8', result.stderr)
        self.assertFalse(self.output.exists())

    def test_report(self):
        """Only valid sources contribute facts, including wide text with a BOM."""
        good = self.root / 'good'
        (self.source / 'wide.lua').write_bytes('local function wide() end'.encode('utf-16'))
        flags = ['--semantic', '--jobs', '2', '--incremental']
        invoke(CLI, 'build', self.source, good, *flags)
        bad = {'mixed".lua': b'\xf3u', 'bad.sql': b'abc\0', 'short.lua': b'\xff\xfe\x00'}
        for name, data in bad.items():
            (self.source / name).write_bytes(data)
        result = subprocess.run([CLI, 'build', self.source, self.output, '--skip-nontext', *flags],
                                capture_output=True, check=True)
        rows = [json.loads(line) for line in result.stderr.splitlines()]
        self.assertCountEqual([row['skipped'] for row in rows], bad)
        self.assertTrue(all(row['reason'] for row in rows))
        self.assertEqual(json.loads(result.stdout)['providers']['native-lua']['files'], 2)
        for artifact in good.iterdir():
            self.assertEqual(artifact.read_bytes(), (self.output / artifact.name).read_bytes())

    def test_frames(self):
        """Do not turn a malformed or missing edit into a successful no-op."""
        invalid = b'CTSTREAM1\nPUT 5 1\nx.lua\xfcEND\n'
        invoke(CLI, 'stream', self.output, data=invalid, fail=True)
        invoke(CLI, 'stream', self.output, '--skip-nontext', data=b'CTSTREAM1\nEND\n', fail=True)
        self.assertFalse(self.output.exists())

    def test_path(self):
        """A backslash in a Unix filename still violates the portable path contract."""
        if sys.platform == 'win32':
            self.skipTest('backslash is a directory separator')
        (self.source / 'a\\b.lua').write_bytes(b'\xfc')
        invoke(CLI, 'build', self.source, self.output, '--skip-nontext', fail=True)
        self.assertFalse(self.output.exists())


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
