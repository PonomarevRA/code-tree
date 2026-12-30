"""Check single-method inserts against full graphs and immutable page offsets."""
import struct
import sys
import tempfile
import unittest
from pathlib import Path

from stream import frames, invoke


class Insertion(unittest.TestCase):
    """Use real semantic resolution across early and late callers."""

    def setUp(self):
        """Use one isolated graph per case, with sources outside the snapshot."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.path = 'lib/Api.java'
        self.body = ('package lib; public class Api {\n'
                     '  static int keep() { return 1; }\n'
                     '  int existing() { return keep(); }\n}')
        # Cross the 4096-node segmented publication threshold.
        self.files = {f'x/T{i}.java': f'class T{i} {{ int read() {{return {i};}} }}'
                      for i in range(1400)}
        self.files.update({self.path: self.body,
                           'A.java': 'package lib; class A { int run(){return Api.keep();} }',
                           'z.java': 'package lib; class Z { int run(){return Api.keep();} }'})
        self.base = self.build('base', self.body)

    def build(self, name, body):
        """Build an independent reference with reversed input order."""
        path = self.root / name
        data = dict(reversed(list((self.files | {self.path: body}).items())))
        invoke(CLI, 'stream', path, '--incremental', '--semantic', '--infer',
               '--segmented', data=b''.join(frames(data)))
        return path

    def check(self, old, name, body, inserted):
        """Require identical logical calls, reverse lists and source locations."""
        path = self.root / name
        self.activity = invoke(CLI, 'update', old, path, data=b''.join(frames({self.path: body})))
        self.assertTrue(invoke(CLI, 'verify', path)['verified'])
        ref = self.build(name+'-cold', body)
        self.assertTrue(invoke(CLI, 'export', path) == invoke(CLI, 'export', ref))
        for query in ['keep', 'added', 'existing', 'run']:
            a = invoke(CLI, 'symbol', path, query)
            self.assertEqual(a, invoke(CLI, 'symbol', ref, query))
            for node in a['rows']:
                for direction in ('callers', 'callees'):
                    self.assertEqual(invoke(CLI, direction, path, node['id']),
                                     invoke(CLI, direction, ref, node['id']))
        raw = (path/'graph.ctg').read_bytes()
        self.assertEqual(struct.unpack_from('<I', raw, 4)[0], 2567 if inserted else 519)
        if inserted:
            old_bytes = (old/'graph.ctg').read_bytes()
            self.assertTrue(old_bytes[36:] == raw[36:len(old_bytes)])
        return path

    def add(self, code):
        """Insert before all existing methods, shifting both calls and declarations."""
        return self.body.replace('Api {', 'Api {\n  int added() {'+code+'}')

    def test_calls_and_undo(self):
        """Parallel sites retain their order with earlier and later callers."""
        result = self.check(self.base, 'extra', self.add('return keep()+keep();'), True)
        undo = self.check(result, 'undo', self.body, False)
        self.assertTrue(self.activity['selective'])
        if self.activity['graphIO']['cloned']:
            self.assertEqual(self.activity['graphIO']['blocks'], 1)
        self.assertTrue((self.base/'graph.ctg').read_bytes() == (undo/'graph.ctg').read_bytes())

    def test_no_sites_and_another_edit(self):
        """Zero-site insertions must not shift an adjacent nonempty caller."""
        result = self.check(self.base, 'empty', self.add('return 0;'), True)
        self.check(result, 'changed', self.add('return keep();'), False)

    def test_not_inverse(self):
        """Removing one method must not hide changed calls in another method."""
        result = self.check(self.base, 'new', self.add('return keep();'), True)
        self.check(result, 'different', self.body.replace('return keep();', 'return missing();'), False)

    def test_archive(self):
        """A packed generation owns all inserted rows without a parent directory."""
        archive = self.root/'tree.cta'
        invoke(CLI, 'pack', self.base, archive)
        body = self.add('return missing()+keep();')
        invoke(CLI, 'archive-update', archive, data=b''.join(frames({self.path: body})))
        invoke(CLI, 'archive-verify', archive)
        ref = self.build('oracle', body)
        self.assertEqual(invoke(CLI, 'stats', archive), invoke(CLI, 'stats', ref))
        self.assertTrue(invoke(CLI, 'export', archive) == invoke(CLI, 'export', ref))
        invoke(CLI, 'unpack', archive, self.root/'unpacked')
        raw = (self.root/'unpacked/graph.ctg').read_bytes()
        self.assertEqual(struct.unpack_from('<I', raw, 4)[0], 2567)

        invoke(CLI, 'archive-update', archive, data=b''.join(frames({self.path: self.body})))
        invoke(CLI, 'archive-verify', archive)
        self.assertTrue(invoke(CLI, 'export', archive) == invoke(CLI, 'export', self.base))

    def test_invalid_tail(self):
        """Reject truncated, nested or oversized overrides before decoding rows."""
        result = self.check(self.base, 'delta', self.add('return keep();'), True)
        path = result/'graph.ctg'
        original = path.read_bytes()
        for offset, value in [(-104, 2567), (-72, 0xffffffff), (-68, 0xffffffff),
                              (-56, 0xffffffff), (-48, 0xffffffff)]:
            bad = bytearray(original)
            struct.pack_into('<I', bad, offset, value)
            path.write_bytes(bad)
            invoke(CLI, 'verify', result, fail=True)
        path.write_bytes(original[:-1])
        invoke(CLI, 'verify', result, fail=True)


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
