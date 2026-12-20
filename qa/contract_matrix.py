"""Exercise the same mixed contract project in stream, local and archive modes."""
from collections import Counter
from pathlib import Path
import sys
import tempfile
import unittest

import cairo_ton
import evm_artifacts
import rust_contracts
from language_v1 import encoded
from stream import frames, invoke


def project():
    """Share fixtures across all input modes, including typed imports and address bindings."""
    return {
        'a.cairo': cairo_ton.CAIRO,
        'ton/shared.tact': cairo_ton.SCHEMA,
        'ton/wallet.tact': cairo_ton.DEST,
        'ton/origin.tact': cairo_ton.ORIGIN,
        'wallet.fc': '() recv_internal() impure { send_raw_message(body, 1); }',
        'src/lib.rs': rust_contracts.PROGRAM,
        'src/state.rs': rust_contracts.ACCOUNTS,
        'clone.evm': evm_artifacts.CLONE,
        'contract.abi.json': '[{"type":"function","name":"ping","inputs":[]}]',
        'proxy.sol': 'contract P { address impl; fallback() external { impl.delegatecall(msg.data); } }',
    }


def projection(graph):
    """Compare native links with multiplicities, ignoring local-only syntax nodes."""
    nodes = {n['id'] for n in graph['nodes'] if n['provider'] != 'tree-sitter' and n['kind']!='module'}
    return Counter((e['source'], e['target'], e['relation'], e['line'], e['column'])
                   for e in graph['links'] if e['source'] in nodes and e['target'] in nodes)


class Matrix(unittest.TestCase):
    def setUp(self):
        """Prepare a verified baseline with native and fallback modes both enabled."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.files = project()
        self.base = self.root/'base'
        self.flags = ['--semantic', '--incremental', '--segmented', '--infer']
        invoke(CLI, 'stream', self.base, *self.flags, data=b''.join(frames(self.files)))
        self.graph = self.export(self.base)
        self.assertEqual(set(self.graph['metadata']['providers']),
                         {'native-cairo', 'native-tact', 'native-func', 'native-rust',
                          'native-solidity', 'native-evm-abi', 'native-evm-bytecode'})
        self.assertEqual(sum(e['relation']=='delegates_to' for e in self.graph['links']), 2)

    def export(self, path):
        """Reject silently dropped files and corrupt output artifacts."""
        self.assertTrue(invoke(CLI, 'verify', path)['verified'])
        graph = invoke(CLI, 'export', path)
        self.assertFalse(any(p['errors'] for p in graph['metadata']['providers'].values()))
        return graph

    def test_archive(self):
        """Removing a message and an account layout must retire their imported edges."""
        archive = self.root/'all.cta'
        invoke(CLI, 'pack', self.base, archive)
        changes = {'ton/shared.tact': None, 'src/state.rs': None, 'clone.evm': '00'}
        invoke(CLI, 'archive-update', archive, data=b''.join(frames(changes)))
        cold = self.root/'fresh'
        self.files.update(changes)
        source = {k:v for k,v in self.files.items() if v is not None}
        invoke(CLI, 'stream', cold, *self.flags, data=b''.join(frames(source)))
        self.assertEqual(self.export(archive), self.export(cold))

    def test_local(self):
        """Native dispatch must survive local grammar selection and UTF-32 decoding."""
        root = self.root/'src'
        for name, data in encoded(self.files, 'be', 32).items():
            path = root/name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        for command in (CLI, LOCAL):
            path = self.root/Path(command).name
            if command == CLI:
                invoke(command, 'build', root, path, *self.flags)
            else:
                invoke(command, root, path, '--auto', '--infer', '--incremental')
            self.assertEqual(projection(self.export(path)), projection(self.graph))


if __name__ == '__main__':
    CLI, LOCAL = sys.argv[1:3]
    unittest.main(argv=sys.argv[:1])
