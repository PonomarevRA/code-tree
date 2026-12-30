"""Check the release contract across snapshot readers, updates and the public SDK."""
import argparse
import ctypes
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cache_check import INDEX
from stream import frames, invoke

FLAGS = ('--incremental', '--semantic', '--segmented', '--docs', '--probabilistic', '--structure=loops')
SOURCE = b''.join(frames({'main.cpp': 'void f(){} void g(){ f(); }'}))
VERSION = {'version': '0.1.5', 'abi': 1, 'index': 'CTI021'}


class Release(unittest.TestCase):
    def setUp(self):
        """Keep rejected publications and their original inputs isolated."""
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.base = self.root / 'base'
        self.dest = self.root / 'dest'
        invoke(CLI, 'stream', self.base, *FLAGS, data=SOURCE)

    def reject(self, *args, error=None):
        """A normal failure must leave neither a destination nor partial output."""
        result = subprocess.run([CLI, *args], input=SOURCE, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 1, args)
        self.assertFalse(result.stdout, args)
        if error:
            self.assertIn(error, result.stderr.decode(), args)
        self.assertFalse(self.dest.exists(), args)

    def test_version(self):
        """Release identity is pinned independently from the SDK macros."""
        self.assertEqual(invoke(CLI, '--version'), VERSION)
        self.assertEqual(INDEX.decode(), VERSION['index'])
        data = (self.base / 'facts.cti').read_bytes()
        self.assertEqual(data[:12], struct.pack('<I6sBB', 8, INDEX, 253, 4))
        self.assertTrue(invoke(CLI, 'verify', self.base)['verified'])
        self.reject('compress', self.base, self.dest, error='unknown command')

    def test_index(self):
        """Both inspection and update reject retired signatures before checksum validation."""
        index = self.base / 'facts.cti'
        data = index.read_bytes()
        signatures = [f'CTIDX{i}'.encode() for i in range(1, 9)]
        signatures += [f'CTI{i:03d}'.encode() for i in range(21)]
        fields = [tag + bytes([253, 4]) for tag in [*signatures, b'CTI00!']]
        fields += [b'CTFACT7+E5+P2+T1', b'CTFACT8+E4+I8+Q2+P2+T3+S1+D']
        for field in fields:
            with self.subTest(field=field):
                index.write_bytes(struct.pack('<I', len(field)) + field + data[12:])
                self.reject('update', self.base, self.dest, error='index version')
                self.reject('changed-files', self.base, self.base, error='index version')
        for flags, mask in [(8, 0), (65, 0), (1, 255), (221, 4), (189, 4), (157, 4)]:
            index.write_bytes(data[:10] + bytes([flags, mask]) + data[12:])
            self.reject('update', self.base, self.dest, error='invalid index features')

    def test_graph(self):
        """No reader may infer an obsolete graph layout from otherwise valid metadata."""
        graph = self.base / 'graph.ctg'
        data = graph.read_bytes()
        for version in [2, 3, 4, 5, 6, 8, 775]:
            with self.subTest(version=version):
                graph.write_bytes(data[:4] + struct.pack('<I', version) + data[8:])
                self.reject('stats', self.base, error='unsupported graph version')
                self.reject('changed-files', self.base, self.base, error='unsupported graph version')
                self.reject('update', self.base, self.dest, error='unsupported graph version')

    def test_previous_release(self):
        """Optional replay uses genuine previous artifacts, including their original checksums."""
        if not OPTIONS.before:
            self.skipTest('supply --before for a pre-release replay')
        old = self.root / 'old'
        archive = self.root / 'old.cta'
        invoke(OPTIONS.before, 'stream', old, *FLAGS, data=SOURCE)
        invoke(OPTIONS.before, 'stream', archive, '--archive', *FLAGS, data=SOURCE)
        files = [archive, *old.iterdir()]
        original = {p: p.read_bytes() for p in files}
        if invoke(OPTIONS.before, '--version').get('index') == VERSION['index']:
            self.check_compatible_release(old, archive)
            self.assertEqual({p: p.read_bytes() for p in files}, original)
            return
        for path in (old, archive):
            self.assertTrue(invoke(OPTIONS.before, 'verify', path)['verified'])
            for command in ('stats', 'verify', 'export'):
                self.reject(command, path, error='rebuild')
            self.reject('changed-files', path, self.base)
            self.reject('changed-files', self.base, path)
        self.reject('pack', old, self.dest)
        self.reject('unpack', archive, self.dest)
        self.reject('update', old, self.dest)
        self.reject('archive-update', archive)
        self.assertEqual({p: p.read_bytes() for p in files}, original)
        self.assertEqual(invoke(OPTIONS.before, 'export', old), invoke(CLI, 'export', self.base))

    def check_compatible_release(self, old, archive):
        """Read both previous formats and compare incremental updates with a clean build."""
        expected = invoke(CLI, 'export', self.base)
        for path in (old, archive):
            self.assertTrue(invoke(OPTIONS.before, 'verify', path)['verified'])
            self.assertTrue(invoke(CLI, 'verify', path)['verified'])
            self.assertEqual(invoke(CLI, 'export', path), expected)
            self.assertEqual(invoke(OPTIONS.before, 'export', path), expected)

        updated_archive = self.root / 'updated.cta'
        updated_archive.write_bytes(archive.read_bytes())
        data = b''.join(frames({'main.cpp': 'void f(){} void other(){ f(); }'}))
        clean = self.root / 'clean'
        invoke(CLI, 'stream', clean, *FLAGS, data=data)
        updated = invoke(CLI, 'export', clean)
        self.assertNotEqual(updated, expected)
        invoke(CLI, 'update', old, self.dest, data=data)
        invoke(CLI, 'archive-update', updated_archive, data=data)
        for path in (self.dest, updated_archive):
            self.assertTrue(invoke(CLI, 'verify', path)['verified'])
            self.assertEqual(invoke(CLI, 'export', path), updated)

    def test_restored_snapshot_readers(self):
        """
        Check CLI lookup and the public C ABI after each supported index layout
        replaces the previous one, including a return to graph-only distribution.
        """
        if not OPTIONS.library:
            self.skipTest('supply --library for the ABI replay')
        import c_api
        api = c_api.load(OPTIONS.library)
        data = b''.join(frames({'x.py': 'def alpha():\n    """Example."""\n    return 1'}))
        archive = self.root / 'layouts.cta'
        layouts = [
            ('--docs',), ('--index',), ('--incremental',), ('--incremental', '--docs'),
            ('--incremental', '--segmented'), ('--incremental', '--segmented', '--docs'), (),
        ]
        for generation, flags in enumerate(layouts, 1):
            with self.subTest(flags=flags):
                source = self.root / f'layout-{generation}'
                restored = self.root / f'restored-{generation}'
                invoke(CLI, 'stream', source, '--semantic', *flags, data=data)
                result = invoke(CLI, 'pack', source, archive)
                self.assertEqual(result['generation'], generation)
                invoke(CLI, 'unpack', archive, restored)
                rows = invoke(CLI, 'search', restored, 'alpha')['rows']
                self.assertEqual([row['name'] for row in rows], ['alpha'])
                if '--incremental' in flags:
                    self.assertEqual(invoke(CLI, 'symbol', restored, 'alpha')['rows'], rows)
                handle = c_api.Handle()
                self.assertEqual(api.ct_open(bytes(restored), ctypes.byref(handle)), 0)
                try:
                    self.assertEqual(api.ct_verify(handle), 0)
                    c_api.find(api, handle, b'alpha')
                finally:
                    api.ct_close(handle)

    def test_sdk(self):
        """Optional ABI check requires failure without publishing a handle to a retired graph."""
        if not OPTIONS.library:
            self.skipTest('supply --library for the ABI replay')
        import c_api
        api = c_api.load(OPTIONS.library)
        handle = c_api.Handle()
        self.assertEqual(api.ct_open(bytes(self.base), ctypes.byref(handle)), 0)
        api.ct_close(handle)
        graph = self.base / 'graph.ctg'
        data = graph.read_bytes()
        graph.write_bytes(data[:4] + struct.pack('<I', 6) + data[8:])
        self.assertLess(api.ct_open(bytes(self.base), ctypes.byref(handle)), 0)
        self.assertIsNone(handle.value)
        self.assertIn(b'rebuild', api.ct_last_error())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary')
    parser.add_argument('--before')
    parser.add_argument('--library')
    OPTIONS = parser.parse_args()
    CLI = OPTIONS.binary
    unittest.main(argv=sys.argv[:1])
