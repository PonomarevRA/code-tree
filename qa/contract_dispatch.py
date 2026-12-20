"""Compare native Solidity calls with compiler bindings and test cross-file updates."""
import json
import sys
import unittest

import stream
from contracts import FIXTURE, links
from contracts_reference import facts
from stream import invoke


class Dispatch(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Each update must also agree with an independently built graph."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--incremental', '--segmented', '--infer']

    def graph(self):
        """Do not interpret a rejected file as a negative match."""
        graph = invoke(stream.BINARY, 'export', self.snapshot)
        self.assertFalse(any(p['errors'] for p in graph['metadata']['providers'].values()))
        return graph

    def test_compiled(self):
        """A solc 0.8.30 AST confirms receiver identities, Yul argument spans and arities."""
        path = FIXTURE/'proxy'
        source = json.loads((path/'input.json').read_text())['sources']['Vault.sol']['content']
        self.step({'Vault.sol': source})
        compiled = self.root/'solc'
        invoke(stream.BINARY, 'solc', path/'input.json', path/'output.json', compiled)
        self.assertTrue(invoke(stream.BINARY, 'verify', compiled)['verified'])
        reference = invoke(stream.BINARY, 'export', compiled)
        native = self.graph()
        observed, edges = facts(native)
        declarations, confirmed = facts(reference)
        self.assertEqual(observed, declarations)
        self.assertFalse(edges - confirmed)
        for graph in (native, reference):
            actual = [(a, r, b) for a, r, b, *_ in links(graph)
                      if r in ('delegates_to', 'staticcalls', 'invokes', 'calls')]
            self.assertCountEqual(actual, [('forward','delegates_to','implementation'),
                                           ('relay','delegates_to','destination'),
                                           ('invoke','staticcalls','target'), ('quote','calls','read')])

    def test_receiver_scope(self):
        """A block binding cannot outlive the closing brace or hide a different receiver."""
        self.step({'s.sol': '''interface A { function ping() external; }
interface B { function ping() external; }
contract S {
    A remote;
    function run() external {
        { B remote = B(address(12)); remote.ping(); }
        remote.ping();
    }
}'''})
        graph = self.graph()
        decl = {n['id']: n['line'] for n in graph['nodes']}
        self.assertCountEqual([(e['line'], decl[e['target']]) for e in graph['links']
                               if e['relation']=='calls'], [(6,2), (7,1)])

    def test_external_calls(self):
        """Bind only a matching declaration in the imported unit, including after edits."""
        client = '''import {Vault as V} from "./Vault.sol";
contract App {
    V pending;
    function run(V via, address raw) public {
        via.pay{value: 1}(7);
        V(raw).pay(8);
        pending.pay(9);
        via.pay();
        unrelated.pay(7);
        // pending.pay(10);
        string memory text = "via.pay(11)";
    }
}'''
        interface = 'interface Vault { function pay(uint n) external payable; }'
        self.step({'x/App.sol': client, 'other/Vault.sol': interface})
        self.assertFalse([e for e in self.graph()['links'] if e['relation']=='calls'])
        self.step({'x/Vault.sol': interface})
        calls = [e for e in self.graph()['links'] if e['relation']=='calls']
        self.assertCountEqual([e['line'] for e in calls], [5,6,7])
        self.assertTrue(all(e['target'].startswith('x/Vault.sol:') for e in calls))
        overloaded = interface.replace('}', 'function pay(address who) external; }')
        self.step({'x/Vault.sol': overloaded})
        self.assertFalse([e for e in self.graph()['links'] if e['relation']=='calls'])
        self.step({'x/Vault.sol': None})
        self.assertFalse([e for e in self.graph()['links'] if e['relation']=='calls'])

    def test_indirect(self):
        """An explicit callsite is evidence for an address binding, not a deployed target."""
        self.step({'p.sol': '''contract Relay {
    address implementation;
    fallback() external {
        implementation.delegatecall(msg.data);
        implementation.call{value: 1}(msg.data);
        unknown.delegatecall(msg.data);
        assembly { pop(delegatecall(gas(), sload(0), 0, 0, 0, 0)) }
    }
}'''})
        self.assertCountEqual([x[:3] for x in links(self.graph()) if x[1] in ('delegates_to','invokes')],
                              [('fallback','delegates_to','implementation'),
                               ('fallback','invokes','implementation')])


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
