"""Validate ABI identity, runtime instruction boundaries and immutable updates."""
import json
import sys
import unittest

import stream


ADDRESS = '12ab' * 10
CLONE = '363d3d373d3d3d363d73' + ADDRESS + '5af43d82803e903d91602b57fd5bf3'
DISPATCH = '63a9059cbb146009575b00'
TRANSFER = dict(type='function', name='transfer', inputs=[dict(type='address'), dict(type='uint256')])


class Artifacts(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Check every delta against a cold import with shuffled paths."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--incremental', '--segmented', '--infer']

    def export(self, changes, errors=0):
        """Collect exact endpoints for all non-containment edges."""
        self.step(changes)
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        providers = graph['metadata']['providers']
        self.assertEqual(sum(p['errors'] for p in providers.values()), errors)
        self.assertTrue(set(providers) <= {'native-evm-bytecode', 'native-evm-abi'})
        # Semantic snapshots also contain file-level module anchors.
        self.nodes = [n for n in graph['nodes'] if n['kind']!='module']
        names = {n['id']: n['name'] for n in self.nodes}
        self.links = [(names[e['source']], e['relation'], names[e['target']])
                      for e in graph['links'] if e['relation'] != 'contains']

    def test_abi(self):
        """Tuple arrays, overloads and unnamed outputs survive an ABI-only stream."""
        pair = dict(type='tuple[][2]', name='pairs', components=[dict(type='uint'), dict(type='address')])
        entries = [TRANSFER, dict(type='function', name='transfer', inputs=[pair], outputs=[dict(type='bool')]),
                   dict(type='event', name='Paid', inputs=[dict(type='address', name='sender', indexed=True)]),
                   dict(type='error', name='Rejected', inputs=[]), dict(type='constructor', inputs=[]),
                   dict(type='fallback'), dict(type='receive')]
        self.export({'Token.abi': json.dumps(entries)})
        self.assertCountEqual([n['signature'] for n in self.nodes if n['kind'] == 'function'],
                              ['transfer(address,uint256)', 'transfer((uint256,address)[][2])'])
        kinds = {n['kind']: n['name'] for n in self.nodes}
        self.assertEqual(kinds['abi-indexed'], 'sender')
        self.assertEqual(kinds['abi-output'], 'bool')
        self.assertEqual(kinds['event'], 'Paid')
        self.assertEqual(kinds['error'], 'Rejected')
        self.assertTrue({'constructor', 'fallback', 'receive'} <= kinds.keys())
        self.assertEqual(self.links, [])

    def test_mapping(self):
        """Use unique explicit method identifiers. Do not read creation bytecode."""
        methods = {'transfer(address,uint256)': 'a9059cbb'}
        obj = dict(abi=[TRANSFER], evm=dict(methodIdentifiers=methods, bytecode=dict(object=CLONE),
                                          deployedBytecode=dict(object='0x'+DISPATCH)))
        path = 'Token.abi.json'
        self.export({path: json.dumps(obj)})
        self.assertEqual(self.links, [('0xa9059cbb', 'implements', 'transfer')])
        methods['other()'] = '0xA9059CBB'
        self.export({path: json.dumps(obj)})
        self.assertFalse(self.links)
        self.assertIn('evm-selector', {n['kind'] for n in self.nodes})
        obj['evm'].pop('deployedBytecode')
        self.export({path: json.dumps(obj)})
        self.assertFalse(any(n['kind'] == 'evm-selector' for n in self.nodes))

    def test_proxy(self):
        """Only the exact deployed clone gets the special kind and literal target."""
        self.export({'a.bin-runtime': '\n0X'+CLONE.upper()+'\n'})
        self.assertIn('erc1167-proxy', {n['kind'] for n in self.nodes})
        self.assertEqual(self.links, [('DELEGATECALL', 'delegates_to', '0x'+ADDRESS)])
        operation = next(n for n in self.nodes if n['kind']=='evm-call')
        self.assertEqual((operation['line'],operation['column']), (2,65))
        self.export({'a.bin-runtime': CLONE+'00'})
        self.assertNotIn('erc1167-proxy', {n['kind'] for n in self.nodes})
        self.export({'a.bin-runtime': '5af4'})
        self.assertFalse(self.links)
        self.assertEqual({n['name'] for n in self.nodes}, {'a.bin-runtime', 'DELEGATECALL'})

    def test_decode(self):
        """Skip PUSH payloads, invalid dispatcher targets and Solidity metadata."""
        data = '7f' + 'f4'*32 + '63a9059cbb14600a57605b'
        self.export({'a.evm.hex': data, 'b.evm': '00fea164736f6c6342faf40009'})
        self.assertTrue(all(n['kind']=='evm-runtime' for n in self.nodes))
        self.export({'a.evm.hex': '73'+ADDRESS+'5af1'+'73'+ADDRESS+'6101fffa'})
        self.assertCountEqual(self.links, [('CALL','calls','0x'+ADDRESS), ('STATICCALL','staticcalls','0x'+ADDRESS)])

    def test_reject(self):
        """Malformed inputs publish no partial graph, even after a valid prefix."""
        invalid = {'a.evm': 'f460', 'b.evm': '0xf41', 'c.evm': '0xgg', 'd.evm': '0x',
                   'e.abi': '[{"type":"receive","type":"function"}]',
                   'f.abi': json.dumps([TRANSFER, dict(type='event',name='Error',inputs=[dict(type='tuple')])]),
                   'i.abi': json.dumps([dict(type='function', name='f', inputs=[dict(type='uint257')])]),
                   'g.abi': '{"unrelated":true}', 'h.abi': '[{'}
        self.export(invalid, len(invalid))
        self.assertFalse(self.nodes)
        self.export({'a.evm': DISPATCH}, len(invalid)-1)
        self.assertEqual([n['name'] for n in self.nodes if n['kind']=='evm-selector'], ['0xa9059cbb'])


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
