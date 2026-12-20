"""Check Starknet storage and TON message relationships across native updates."""
import sys
import unittest

import stream


CAIRO = '''#[starknet::contract]
pub mod Ledger {
    #[storage]
    struct Storage {
        balance: Map<ContractAddress, u256>,
        count: u64,
    }
    #[derive(Drop, starknet::Event)]
    struct Paid { amount: u256 }
    #[constructor]
    fn constructor(ref self: ContractState) { self.count.write(0); }
    #[abi(embed_v0)]
    impl Public of super::IPublic<ContractState> {
        fn pay(ref self: ContractState, who: ContractAddress) {
            let old = self.balance.entry(who).read();
            self.balance.entry(who).write(old + 1);
            self.bump();
            self.emit(Paid { amount: old });
            // self.count.write(1);
            let label = "self.bump()";
            foreign.bump();
        }
    }
    fn bump(ref self: ContractState) {
        self.count.write(self.count.read() + 1);
    }
}
'''
SCHEMA = 'message(0x1234) Transfer { amount: Int as uint64; }'
DEST = '''import "./shared";
contract Wallet {
    credit: Int;
    init() { self.credit = 0; }
    receive(m: Transfer) { self.credit += m.amount; }
    receive("UNPUBLISHED") {}
    receive(v: Slice) {}
}'''
ORIGIN = '''import "./shared.tact";
import "./wallet";
contract Controller {
    receive() { self.forward(); }
    fun forward() {
        let init = initOf Wallet();
        send(SendParameters {
            to: contractAddress(init),
            body: Transfer { amount: 3 }.toCell(),
            value: 1000,
        });
    }
}'''


class ChainReaders(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Compare every edit with an independently ordered cold build."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--incremental', '--segmented', '--infer']

    def graph(self, files, provider):
        """Return exact source sites without duplicating the node lookup."""
        self.step(files)
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(graph['metadata']['providers'], {
            'native-' + provider: {'files': len(self.files), 'errors': 0}})
        self.nodes = {n['id']: n for n in graph['nodes']}
        self.assertFalse(any('UNPUBLISHED' in n['signature'] for n in self.nodes.values()))
        self.edges = [(self.nodes[e['source']]['name'], e['relation'], self.nodes[e['target']]['name'],
                       e['line']) for e in graph['links'] if e['relation'] != 'contains']

    def test_cairo(self):
        """An impl may refer to later functions and storage paths inside a map."""
        self.graph({'a.cairo': CAIRO}, 'cairo')
        self.assertCountEqual(self.edges, [
            ('constructor', 'writes', 'count', 11), ('pay', 'reads', 'balance', 15),
            ('pay', 'writes', 'balance', 16), ('pay', 'calls', 'bump', 17),
            ('pay', 'emits', 'Paid', 18), ('bump', 'writes', 'count', 25),
            ('bump', 'reads', 'count', 25)])
        self.graph({'a.cairo': CAIRO.replace('#[storage]', '')}, 'cairo')
        self.assertFalse(any(edge[1] in ('reads', 'writes') for edge in self.edges))

    def test_isolation(self):
        """No module-level guesses or connections between same-named state fields."""
        source = 'mod Pretend { struct Storage { fake: u32 } }\n' + CAIRO
        source += '#[starknet::contract] mod Other { fn reset() { self.count.write(1); } }'
        self.graph({'a.cairo': source}, 'cairo')
        self.assertFalse(any(n['name'] == 'fake' for n in self.nodes.values()))
        self.assertFalse(any(edge[0] == 'reset' for edge in self.edges))

    def test_tact(self):
        """Deleting an imported schema withdraws both endpoints without touching storage."""
        self.graph({'shared.tact': SCHEMA, 'wallet.tact': DEST, 'source.tact': ORIGIN,
                    'unrelated.tact': SCHEMA}, 'tact')
        self.assertCountEqual([e for e in self.edges if e[1] != 'includes'], [
            ('init', 'writes', 'credit', 4), ('receive', 'reads', 'credit', 5),
            ('receive', 'writes', 'credit', 5), ('receive', 'receives', 'Transfer', 5),
            ('receive', 'calls', 'forward', 4), ('forward', 'instantiates', 'Wallet', 6),
            ('forward', 'sends', 'Transfer', 9)])
        self.graph({'shared.tact': None}, 'tact')
        self.assertFalse(any(e[1] in ('receives', 'sends') for e in self.edges))
        self.graph({'shared.tact': SCHEMA}, 'tact')
        self.assertEqual(sum(e[1] in ('receives', 'sends') for e in self.edges), 2)

    def test_tact_dynamic(self):
        """A dynamic address and conflicting imports cannot select a contract or schema."""
        source = '''import "./a";
import "./b";
contract Source {
  receive() {
    message(MessageParameters{to: sender(), body: Transfer{}.toCell(), value: 100});
    // initOf Wallet(); }{
    let text = "initOf Wallet()";
  }
}'''
        self.graph({'src.tact': source, 'a.tact': SCHEMA, 'b.tact': SCHEMA}, 'tact')
        self.assertFalse(any(e[1] in ('instantiates', 'sends') for e in self.edges))
        self.graph({'b.tact': None}, 'tact')
        self.assertIn(('receive', 'sends', 'Transfer', 5), self.edges)
        self.assertFalse(any(e[1] == 'instantiates' for e in self.edges))

    def test_tact_cells(self):
        """Payloads with no schema produce sites, never leaked string literals."""
        source = '''contract Test {
  receive(text: String) {
    emit("UNPUBLISHED".asComment());
    send(SendParameters{to: sender(), body: beginCell().endCell(), value: 0});
    message(MessageParameters{to: sender(), body: "UNPUBLISHED".asComment(), value: 0});
  }
}'''
        self.graph({'a.tact': source}, 'tact')
        self.assertCountEqual(self.edges, [('receive', 'emits', 'emit', 3),
            ('receive', 'sends', 'send', 4), ('receive', 'sends', 'message', 5)])

    def test_func(self):
        """Suppress nested comments and bind only directly included opcodes."""
        source = '''#include "ops.fc";
() recv_internal(int value, cell msg, slice body) impure {
    int op = body~load_uint(32);
    ;; send_raw_message(msg, 0); }
    {- {- fake() -} forward(msg); -}
    if (op == op::transfer) { forward(msg); }
}
() forward(cell msg) impure inline { send_raw_message(msg, 0); }
'''
        self.graph({'app/main.func': source, 'app/ops.fc': 'const int op::transfer = 0x42;'}, 'func')
        self.assertCountEqual(self.edges, [
            ('app/main.func', 'includes', 'app/ops.fc', 1),
            ('recv_internal', 'receives', 'transfer', 6), ('recv_internal', 'calls', 'forward', 6),
            ('forward', 'sends', 'send_raw_message', 8)])
        self.graph({'app/ops.fc': 'const int op::debit = 3;'}, 'func')
        self.assertFalse(any(e[1] == 'receives' for e in self.edges))

    def test_invalid(self):
        """A failed scan must publish no partial declarations."""
        self.step({'a.cairo': CAIRO + '/*', 'b.tact': SCHEMA + '}', 'c.fc': '() main() {} {- '})
        data = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertFalse([n for n in data['nodes'] if n['kind'] != 'module'])
        self.assertEqual(sum(v['errors'] for v in data['metadata']['providers'].values()), 3)


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
