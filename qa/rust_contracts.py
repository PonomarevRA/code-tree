"""Check SDK evidence, native Rust preservation and source-free incremental binding."""
import json
import sys
import unittest

import stream

PROGRAM = """use anchor_lang::prelude::*;
#[program]
pub mod vault_program {
    pub fn deposit(ctx: Context<Deposit>, amount: u64) -> Result<()> {
        ctx.accounts.vault.balance += amount;
        let payer = &ctx.accounts.payer;
        let cpi = CpiContext::new(ctx.accounts.system_program.to_account_info(), x);
        system_program::transfer(cpi, amount)?;
        other::cpi::notify(cpi, amount)?;
        helper();
        Ok(())
    }
    fn helper() {}
}
"""
ACCOUNTS = """use anchor_lang::prelude::*;
#[derive(Accounts)]
pub struct Deposit<'info> {
    #[account(mut, seeds = [b"PRIVATE_SEED", payer.key().as_ref()], bump)]
    pub vault: Account<'info, Vault>,
    pub payer: Signer<'info>,
    pub system_program: Program<'info, System>,
}
#[account]
pub struct Vault { pub balance: u64 }
"""


class RustContracts(unittest.TestCase):
    def setUp(self):
        """Use the segmented incremental cache for every project."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--incremental', '--segmented']

    def scan(self, files):
        """Compare every change against a fresh independently ordered snapshot."""
        stream.Streaming.step(self, files)
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(graph['metadata']['providers']['native-rust']['errors'], 0)
        self.assertNotIn('PRIVATE_', json.dumps(graph))
        names = {n['id']: n['name'] for n in graph['nodes']}
        self.kinds = {(n['name'], n['kind']) for n in graph['nodes']}
        return {(names[e['source']], e['relation'], names[e['target']]) for e in graph['links']}

    def test_anchor(self):
        """Connect an instruction to its context and slots only inside its crate."""
        src = 'app/src/accounts.rs'
        other = 'other/src/accounts.rs'
        first = self.scan({'app/src/lib.rs': PROGRAM, other: ACCOUNTS})
        self.assertNotIn(('deposit', 'uses', 'Deposit'), first)
        edges = self.scan({src: ACCOUNTS})
        self.assertTrue({('deposit', 'anchor-instruction'), ('vault', 'pda'), ('Vault', 'account-type')} <= self.kinds)
        expected = {('vault_program', 'contains', 'deposit'), ('deposit', 'uses', 'Deposit'),
                    ('deposit', 'writes', 'vault'), ('deposit', 'reads', 'vault'), ('deposit', 'reads', 'payer'),
                    ('deposit', 'invokes', 'system_program::transfer'), ('deposit', 'invokes', 'other::cpi::notify'),
                    ('deposit', 'calls', 'helper'), ('Deposit', 'contains', 'vault'),
                    ('vault', 'uses', 'Vault'), ('vault', 'reads', 'payer')}
        self.assertFalse(expected - edges, expected - edges)
        self.assertEqual(first, self.scan({src: None}))

    def test_solana(self):
        """Track explicit entry points and derivations without retaining seeds."""
        source = """use solana_program::{entrypoint, pubkey::Pubkey};
entrypoint!(process_instruction);
fn process_instruction(program_id: &Pubkey, accounts: &[AccountInfo], data: &[u8]) {
    let payer = next_account_info(&mut it)?;
    let pair = Pubkey::find_program_address(&[b"PRIVATE_SEED"], program_id);
    invoke_signed(&ix, accounts, &[]);
    solana_program::program::invoke(&ix, accounts);
    object.invoke(x);
    other::invoke(2);
    debug!(invoke(x));
}"""
        edges = self.scan({'lib.rs': source})
        self.assertIn(('process_instruction', 'solana-entrypoint'), self.kinds)
        self.assertIn(('process_instruction', 'uses', 'payer'), edges)
        self.assertIn(('process_instruction', 'derives', 'Pubkey::find_program_address'), edges)
        self.assertEqual({e[2] for e in edges if e[1] == 'invokes'}, {'program::invoke', 'invoke_signed'})

    def test_cosmwasm(self):
        """Track named storage separately from dynamic outbound messages."""
        state = """use cw_storage_plus::Item;
pub const STATE: Item<State> = Item::new("PRIVATE_KEY");"""
        contract = """use cosmwasm_std::{entry_point, DepsMut, WasmMsg};
#[cfg_attr(not(feature = "library"), entry_point)]
pub fn execute(deps: DepsMut, msg: ExecuteMsg) {
    STATE.update(deps.storage, change);
    let message = WasmMsg::Execute { contract_addr: to, msg, funds: vec![] };
}"""
        edges = self.scan({'src/state.rs': state, 'src/contract.rs': contract})
        self.assertIn(('execute', 'cosmwasm-entry-point'), self.kinds)
        self.assertIn(('execute', 'invokes', 'WasmMsg::Execute'), edges)
        self.assertIn(('execute', 'reads', 'STATE'), edges)
        self.assertIn(('execute', 'writes', 'STATE'), edges)
        self.assertNotIn(('execute', 'reads', 'STATE'), self.scan({'src/state.rs': None}))

    def test_near(self):
        """Expose public methods, bind state fields and label the ext call."""
        code = """use near_sdk::near;
#[near(contract_state)]
pub struct Counter { count: u64 }
#[near]
impl Counter {
    pub fn increment(&mut self) {
        self.count += 1;
        ext_ledger::ext(account).with_static_gas(gas).notify();
    }
    #[private]
    pub fn callback(&self) {}
    fn internal(&self) {}
}"""
        edges = self.scan({'src/lib.rs': code})
        self.assertIn(('increment', 'near-method'), self.kinds)
        self.assertIn(('callback', 'near-callback'), self.kinds)
        self.assertNotIn(('internal', 'near-method'), self.kinds)
        self.assertIn(('increment', 'reads', 'count'), edges)
        self.assertIn(('increment', 'writes', 'count'), edges)
        self.assertIn(('increment', 'invokes', 'ext_ledger::notify'), edges)

    def test_plain_rust(self):
        """Comments, strings and common helper names cannot activate an SDK."""
        code = '''// #[derive(Accounts)]
struct Accounts { key: Pubkey }
/* #[program] */
pub mod ordinary {
    pub fn execute(ctx: Context<Accounts>) {
        let s = r#"#[account] pub struct Fake {}"#;
        ctx.accounts.foo = invoke();
    }
    fn invoke() {}
}
'''
        self.assertEqual(self.scan({'lib.rs': code}), {('execute', 'calls', 'invoke')})
        self.assertEqual(self.kinds, {('execute', 'method'), ('invoke', 'method'), ('lib.rs', 'module')})


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
