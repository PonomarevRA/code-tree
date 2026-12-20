"""Smart contract providers, including a real solc 0.8.30 Standard JSON result."""
import json
from pathlib import Path
import sys
import unittest

import stream
from cache_check import rows
from stream import frames, invoke

FIXTURE = Path(__file__).with_name('solc')


def links(graph, signatures=False):
    """Preserve duplicate use sites and distinguish overloads when requested."""
    nodes = {n['id']: n for n in graph['nodes']}
    key = 'signature' if signatures else 'name'
    return [(nodes[e['source']]['name'], e['relation'], nodes[e['target']][key], e['line'], e['column'])
            for e in graph['links']]


class Contracts(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Every native update is also rebuilt in reversed input order."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--incremental', '--segmented', '--infer']

    def graph(self):
        """Check each provider, then inspect the public graph export."""
        data = invoke(stream.BINARY, 'export', self.snapshot)
        self.assertTrue(all(p['errors'] == 0 for p in data['metadata']['providers'].values()))
        return data

    def test_solc(self):
        """Check each non-containment site in a two-file overload and inheritance case."""
        self.snapshot = self.root/'ast'
        invoke(stream.BINARY, 'solc', FIXTURE/'input.json', FIXTURE/'output.json', self.snapshot)
        self.assertTrue(invoke(stream.BINARY, 'verify', self.snapshot)['verified'])
        graph = self.graph()
        self.assertEqual(graph['metadata']['providers'], {'solc-ast': {'files': 2, 'errors': 0}})
        group = invoke(stream.BINARY, 'symbol', self.snapshot, 'choose')
        self.assertCountEqual([r['signature'] for r in group['rows']], ['choose(uint256)', 'choose(address)'])
        self.assertCountEqual([edge for edge in links(graph, True) if edge[1] != 'contains'], [
            ('Vault.sol', 'imports', 'Base.sol', 3, 1), ('Vault', 'inherits', 'Base', 4, 19),
            ('constructor', 'writes', 'paused', 5, 21), ('live', 'reads', 'paused', 7, 32),
            ('pay', 'applies_modifier', 'live()', 6, 53),
            ('pay', 'reads', 'credit', 7, 18), ('pay', 'writes', 'credit', 7, 18),
            ('pay', 'calls', 'choose(uint256)', 7, 33), ('pay', 'reads', 'credit', 8, 24),
            ('pay', 'emits', 'Paid(address,uint256)', 8, 14), ('clear', 'writes', 'credit', 10, 51)])
        owners = {(a, c) for a, b, c, *_ in links(graph) if b == 'contains'}
        self.assertTrue({('Base.sol', 'Base'), ('Base', 'credit'), ('Vault', 'pay')} <= owners)
        affected = invoke(stream.BINARY, 'impact', self.snapshot, '--node', 'Base.sol:4:39')
        self.assertEqual({r['name'] for r in affected['rows'] if r['depth'] == 1}, {'Base', 'pay', 'clear'})
        self.assertNotIn('SPDX-License-Identifier', json.dumps(graph))
        invoke(stream.BINARY, 'solc', FIXTURE/'input.json', FIXTURE/'output.json', self.snapshot, fail=True)
        self.assertEqual(graph, self.graph())

    def test_build_info(self):
        """Standard JSON and a nested compiler envelope yield the same graph."""
        envelope = self.root/'info.json'
        inputs = json.loads((FIXTURE/'input.json').read_text())
        outputs = json.loads((FIXTURE/'output.json').read_text())
        envelope.write_text(json.dumps(dict(input=inputs, output=outputs)))
        invoke(stream.BINARY, 'solc', envelope, self.root/'a')
        invoke(stream.BINARY, 'solc', FIXTURE/'input.json', FIXTURE/'output.json', self.root/'b')
        self.assertEqual((self.root/'a/graph.ctg').read_bytes(), (self.root/'b/graph.ctg').read_bytes())

    def test_reject(self):
        """Bad input must leave no partial graph, including for a stale source map."""
        request = json.loads((FIXTURE/'input.json').read_text())
        result = json.loads((FIXTURE/'output.json').read_text())
        envelope = self.root/'info.json'
        for raw in ['{', '{"input":{},"input":{}}', '['*500 + ']'*500,
                    '{"test":"\\uD800"}', '{"test":1e}', '{}']:
            envelope.write_text(raw)
            invoke(stream.BINARY, 'solc', envelope, self.root/'bad', fail=True)
            self.assertFalse((self.root/'bad').exists())
        for change in ('error', 'missing', 'offset', 'id', 'content'):
            output = json.loads(json.dumps(result))
            file = output['sources']['Vault.sol']
            if change == 'error':
                output['errors'] = [{'severity': 'error'}]
            elif change == 'missing':
                del file['ast']
            elif change == 'offset':
                file['ast']['nodes'][-1]['nameLocation'] = '99999:1:1'
            elif change == 'id':
                file['id'] = output['sources']['Base.sol']['id']
            else:
                request['sources']['Vault.sol']['content'] = 'contract Other {}'
            envelope.write_text(json.dumps(dict(input=request, output=output)))
            invoke(stream.BINARY, 'solc', envelope, self.root/'bad', fail=True)
            self.assertFalse((self.root/'bad').exists())

    def test_solidity(self):
        """Native declarations remain scoped and do not guess overloaded targets."""
        self.flags = []
        self.step({'x.sol': '''contract A {}
contract B is A {
    mapping(address => uint) public balance;
    event Changed(uint x);
    modifier guard() { _; }
    function f() external guard { balance[msg.sender] += get(); emit Changed(balance[msg.sender]); }
    function get() internal returns (uint) { return 1; }
    function f(uint i) external {}
    function invoke() internal { f(); string memory x = "emit Changed(7)"; /* secret42 */ }
}'''})
        graph = self.graph()
        self.assertEqual(set(graph['metadata']['providers']), {'native-solidity'})
        edges = [x[:3] for x in links(graph) if x[1] != 'contains']
        self.assertCountEqual(edges, [('B', 'inherits', 'A'), ('f', 'applies_modifier', 'guard'),
                                      ('f', 'calls', 'get'), ('f', 'emits', 'Changed'),
                                      ('f', 'reads', 'balance'), ('f', 'reads', 'balance'),
                                      ('f', 'writes', 'balance')])
        for data in rows(self.snapshot):
            self.assertNotIn(b'secret42', data)

    def test_vyper(self):
        """Follow local and imported events and distinguish indexed writes from updates."""
        self.step({'token.vy': '''from api import Log as L
balance: HashMap[address, uint256]
event Mint:
    amount: uint256
@internal
def helper():
    pass
@external
def mint():
    self.balance[msg.sender] = 1
    self.balance[msg.sender] += 2
    self.helper()
    log Mint(amount=3)
    log L.Transfer(amount=3)
    # log Mint(amount=4)
''', 'api/Log.vyi': 'event Transfer:\n    amount: uint256\n'})
        graph = self.graph()
        self.assertEqual(set(graph['metadata']['providers']), {'native-vyper'})
        self.assertCountEqual([x[:4] for x in links(graph) if x[1] != 'contains'], [
            ('mint', 'writes', 'balance', 10), ('mint', 'reads', 'balance', 11),
            ('mint', 'writes', 'balance', 11), ('mint', 'calls', 'helper', 12),
            ('mint', 'emits', 'Mint', 13), ('mint', 'emits', 'Transfer', 14)])
        archive = self.root/'token.cta'
        invoke(stream.BINARY, 'pack', self.snapshot, archive)
        change = {'api/Log.vyi': 'event Other:\n    amount: uint256\n'}
        self.step(change)
        invoke(stream.BINARY, 'archive-update', archive, data=b''.join(frames(change)))
        self.assertEqual(self.graph(), invoke(stream.BINARY, 'export', archive))
        self.assertFalse(any(e[2] == 'Transfer' for e in links(self.graph())))

    def test_native_import(self):
        """Imported bases rebind on edit. Tuple writes and arity use the local declaration."""
        base = 'interface Root {}'
        child = """import {Root as Base} from "./api.sol";
struct Item { uint value; address account; }
enum Status { Ready, Done }
uint constant MAX = 7;
function identity(uint x) pure returns (uint) { return x; }
contract Vault is Base {
    mapping(uint => uint) amounts;
    uint index;
    function store() internal {
        (amounts[index], index) = (MAX, 5);
        store(7);
        assembly { let x := index.slot }
    }
}"""
        self.step({'src/api.sol': base, 'src/vault.sol': child})
        graph = self.graph()
        kinds = {(n['name'], n['kind']) for n in graph['nodes']}
        self.assertTrue({('value', 'field'), ('account', 'field'), ('Ready', 'enum-value'),
                         ('Done', 'enum-value'), ('MAX', 'constant'), ('identity', 'function')} <= kinds)
        self.assertCountEqual([x[:3] for x in links(graph) if x[1] != 'contains'],
                              [('Vault', 'inherits', 'Root'), ('store', 'writes', 'amounts'),
                               ('store', 'reads', 'index'), ('store', 'writes', 'index')])
        self.step({'src/api.sol': 'interface Other {}'})
        self.assertNotIn('inherits', {e['relation'] for e in self.graph()['links']})

    def test_malformed(self):
        """An invalid file publishes no partial declarations and can be repaired."""
        self.step({'a.sol': 'contract Hidden { /*', 'b.vy': 'def hidden(:',
                   'c.move': 'module demo::hidden {', 'ok.sol': 'contract Good {}'})
        graph = invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(sum(p['errors'] for p in graph['metadata']['providers'].values()), 3)
        self.assertEqual([n['name'] for n in graph['nodes'] if n['kind'] != 'module'], ['Good'])
        self.step({'a.sol': 'contract Fixed {}', 'b.vy': None, 'c.move': None})
        self.assertIn('Fixed', {n['name'] for n in self.graph()['nodes']})

    def test_move(self):
        """A named event, local generic calls and resource access in a Move module."""
        self.step({'pool.move': '''module example::pool {
    #[event] struct Mint has drop, store { value: u64 }
    struct Pool has key { amount: u64 }
    fun price<T>(): u64 { 1 }
    public entry fun put(addr: address) {
        let n = price<u64>();
        let p = borrow_global<Pool>(addr);
        event::emit(Mint { value: n });
        // event::emit(Mint { value: 0 });
    }
}'''})
        graph = self.graph()
        self.assertEqual(set(graph['metadata']['providers']), {'native-move'})
        self.assertCountEqual([x[:3] for x in links(graph) if x[1] != 'contains'],
                              [('put', 'calls', 'price'), ('put', 'reads', 'Pool'), ('put', 'emits', 'Mint')])


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
