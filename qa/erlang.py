"""Check the native Erlang provider through public stream and update commands."""
from pathlib import Path
import json
import sys
import tempfile
import unittest
from cache_check import rows
from stream import frames, invoke


def links(graph):
    """Preserve parallel links by caller and callee module, function and arity."""
    names = {n['id']: n['signature'] for n in graph['nodes']}
    return sorted((names[e['source']], names[e['target']]) for e in graph['links'])


class Erlang(unittest.TestCase):
    """Send sources as ephemeral frames and compare updates with full graph builds."""

    def setUp(self):
        """Use separate immutable destinations for each stream."""
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.snapshot = None
        self.files = {}
        self.serial = 0

    def step(self, changes):
        """Check exported graph, decoded private cache, and byte equality after each delta."""
        self.serial += 1
        dest = self.root/str(self.serial)
        data = b''.join(frames(changes))
        if self.snapshot is None:
            invoke(BINARY, 'stream', dest, '--index', data=data)
        else:
            invoke(BINARY, 'update', self.snapshot, dest, data=data)
        self.snapshot = dest
        for name, body in changes.items():
            if body is None:
                del self.files[name]
            else:
                self.files[name] = body
        if self.serial > 1:
            fresh = self.root/('fresh'+str(self.serial))
            full = b''.join(frames(dict(reversed(self.files.items()))))
            invoke(BINARY, 'stream', fresh, '--index', data=full)
            for name in ('facts.cti', 'graph.ctg'):
                self.assertEqual((fresh/name).read_bytes(), (dest/name).read_bytes())
        self.assertTrue(invoke(BINARY, 'verify', dest)['verified'])
        graph = invoke(BINARY, 'export', dest)
        self.assertNotIn('BODY_MARKER', json.dumps(graph))
        for row in rows(dest):
            self.assertNotIn(b'BODY_MARKER', row)
        return graph

    def test_clauses(self):
        """Clauses share identity and recursion links back to their first declaration."""
        graph = self.step({'m.erl': '''-module(m).
-export([run/1]).
run([]) -> done();
run([H|T]) when is_atom(H) -> run(T).
done() -> ok.
'''})
        self.assertEqual(len(graph['nodes']), 2)
        self.assertEqual(links(graph), [('m:run/1','m:done/0'), ('m:run/1','m:run/1')])
        self.assertEqual(graph['metadata']['unresolved'], 1)
        self.assertEqual(graph['nodes'][0]['line'], 3)
        self.assertEqual(graph['nodes'][0]['provider'], 'native-erlang')

    def test_export_changes(self):
        """Only public targets qualify for remote calls and imports, even through ?MODULE."""
        caller = '''-module(app).
-import(lib,[save/1]).
run() -> save(42), lib:save(42), lib:save(), save(), ?MODULE:save().
save() -> ok.
'''
        lib = '-module(lib).\n-export([save/1]).\nsave() -> ok.\nsave(X) -> X.'
        local = ('app:run/0','app:save/0')
        remote = ('app:run/0','lib:save/1')
        self.assertEqual(links(self.step({'app.erl': caller})), [local])
        self.assertEqual(links(self.step({'lib.erl': lib})), [local, remote, remote])
        self.assertEqual(links(self.step({'lib.erl': lib.replace('save/1','save/0')})),
                         [local, ('app:run/0','lib:save/0')])
        self.assertEqual(links(self.step({'lib.erl': None})), [local])

    def test_dynamic_and_ambiguous(self):
        """Unknown receivers, callable variables and duplicated exports cannot pick a winner."""
        lib = '-module(lib).\n-compile([export_all,nowarn_export_all]).\nwork() -> ok.'
        app = '-module(app).\nrun(M,F) -> M:work(), F(), ?UNKNOWN:work(), lib:work().'
        graph = self.step({'app.erl': app, 'a/lib.erl': lib, 'b/lib.erl': lib})
        self.assertEqual(links(graph), [])
        self.assertEqual(graph['metadata']['unresolved'], 4)
        self.assertEqual(links(self.step({'b/lib.erl': None})), [('app:run/2','lib:work/0')])

    def test_arguments(self):
        """Only outer commas count, even with keyword blocks, patterns and bit syntax."""
        graph = self.step({'m.erl': '''-module(m).
f(X) -> g(case X of a -> X, X; b -> X end, <<1,2>>, #{a=>{1,2}}, fun() -> X, X end).
g(A,B,C,D) -> [A,B,C,D].
g(A,B) -> {A,B}.
'''})
        self.assertEqual(links(graph), [('m:f/1','m:g/4')])

    def test_names_and_strings(self):
        """Quoted function names are allowed, unlike strings, comments and macro definitions."""
        graph = self.step({'m.erl': '''-module('Elixir.M').
-export(['begin'/0]).
-define(T(), 'BODY_MARKER'()).
-spec run() -> 'BODY_MARKER'().
run() -> """
    " BODY_MARKER() "
    """, "😀 BODY_MARKER()", $), % BODY_MARKER()
    'Elixir.M':'begin'().
'begin'() -> ok.
'''})
        self.assertEqual(links(graph), [('Elixir.M:run/0', 'Elixir.M:begin/0')])
        self.assertEqual(graph['links'][0]['column'], 16)

    def test_invalid(self):
        """Malformed input cannot leak partial exports, and imports do not match by suffix."""
        graph = self.step({'x.erl': '-module(m).\n-compile(export_all).\nf() -> ok.\ng() -> "oops.',
                           'y.erl': 'f() -> ok.',
                           'z.erl': '-module(z).\nf() -> m:f().'})
        self.assertEqual(len(graph['nodes']), 1)
        self.assertFalse(graph['links'])
        self.assertEqual(graph['metadata']['providers']['native-erlang']['errors'], 2)


if __name__ == '__main__':
    BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
