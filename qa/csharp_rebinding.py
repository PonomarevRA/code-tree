"""Compare C# save deltas with independent snapshots, including the reverse index."""
from collections import defaultdict
from pathlib import Path
import sys
import tempfile
import unittest

from stream import frames, invoke


FLAGS = ('--semantic', '--incremental', '--segmented', '--infer')


class CSharpRebinding(unittest.TestCase):
    """Run each sequence against a private snapshot with Atlas save settings."""

    maxDiff = None  # Small fixtures let failures show the exact stale site.

    def start(self, files):
        """Build from a path-to-source mapping and return the graph for rollback checks."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.current = self.root / 'base'
        self.serial = 0
        self.files = files.copy()
        invoke(CLI, 'stream', self.current, *FLAGS, data=b''.join(frames(files)))
        self.graph = invoke(CLI, 'export', self.current)
        return self.graph

    def check_neighbors(self, expected):
        """Check both query directions, retaining site order, duplicates and empty rows."""
        for command, endpoint in [('callees', 'source'), ('callers', 'target')]:
            rows = defaultdict(list)
            for link in expected['links']:
                rows[link[endpoint]].append(link)
            for node in expected['nodes']:
                key = node['id']
                result = invoke(CLI, command, self.current, key)
                self.assertFalse(result['truncated'], (command, key))
                self.assertEqual(result['rows'], rows[key], (command, key))

    def step(self, changes):
        """Apply replacement texts by path and return the verified update statistics.

        Stream all current sources in reverse order to check independence from input order.
        """
        self.serial += 1
        target = self.root / f'update{self.serial}'
        cold = self.root / f'cold{self.serial}'
        update = invoke(CLI, 'update', self.current, target, data=b''.join(frames(changes)))
        self.current = target
        self.files.update(changes)
        fresh = dict(reversed(list(self.files.items())))
        stats = invoke(CLI, 'stream', cold, *FLAGS, data=b''.join(frames(fresh)))
        self.assertEqual(update['snapshot'], stats)
        self.assertTrue(invoke(CLI, 'verify', target)['verified'])
        self.graph = invoke(CLI, 'export', target)
        expected = invoke(CLI, 'export', cold)
        self.assertEqual(self.graph, expected, f'save {self.serial} in {list(changes)}')
        self.check_neighbors(expected)
        return update

    def check_calls(self, caller, *targets, missing=()):
        """Require specific outcomes even if cold and incremental builds share a bug."""
        signatures = {n['id']: n['signature'] for n in self.graph['nodes']}
        matches = [n for n in self.graph['nodes'] if n['signature'] == caller]
        self.assertEqual(len(matches), 1, caller)
        source = matches[0]
        resolved = []
        for link in self.graph['links']:
            if link['source'] == source['id']:
                resolved.append(signatures[link['target']])
        unresolved = [(u['name'], u['reason']) for u in source.get('unresolved', [])]
        self.assertEqual(resolved, list(targets), caller)
        self.assertEqual(unresolved, list(missing), caller)

    def test_unique_method(self):
        """Adding a fresh name must not rebind the base or an unrelated consumer."""
        api = 'class Api : Base { public int Existing()=>Keep(); }'
        initial = self.start({
            'base.cs': 'class Base { public int Keep()=>1; }',
            'api.cs': api,
            'user.cs': 'class User { int Go(Api a)=>a.Existing(); }',
        })
        added = self.step({'api.cs': api[:-1] + 'public int Fresh()=>Keep(); }'})
        self.check_calls('Api.Fresh()', 'Base.Keep()')
        self.check_calls('User.Go(Api)', 'Api.Existing()')
        self.step({'api.cs': api})
        self.assertEqual(self.graph, initial)
        self.assertEqual(added['rebound'], 1)

    def test_add_rename_remove(self):
        """Resolve two old calls, shift an existing target, rename the new method and undo."""
        kept = 'public static int Kept()=>1; }'
        api = 'class Api { ' + kept
        initial = self.start({
            'a.cs': 'class First { int Read()=>Api.Later()+Api.Later(); }',
            'm.cs': api,
            'z.cs': 'class Last { int Use()=>Api.Kept()+Api.Moved(); }',
        })
        absent = [('Later', 'unresolved')] * 2
        self.check_calls('First.Read()', missing=absent)
        self.step({'m.cs': 'class Api { public static int Later()=>2;\n' + kept})
        self.check_calls('First.Read()', 'Api.Later()', 'Api.Later()')
        self.check_calls('Last.Use()', 'Api.Kept()', missing=[('Moved', 'unresolved')])
        self.step({'m.cs': 'class Api { public static int Moved()=>2;\n' + kept})
        self.check_calls('First.Read()', missing=absent)
        self.check_calls('Last.Use()', 'Api.Kept()', 'Api.Moved()')
        self.step({'m.cs': api})
        self.assertEqual(self.graph, initial)

    def test_typed_overload(self):
        """Only the null literal becomes ambiguous when a sibling overload appears."""
        api = 'class Api { public int Take(Dog d)=>1; }'
        initial = self.start({
            'api.cs': api,
            'types.cs': 'class Dog {} class Cat {}',
            'user.cs': ('class User { int Use(Api a)=>a.Take(null); '
                        'int Typed(Api a, Dog x)=>a.Take(x); }'),
            'other.cs': 'class Other { public int Take(Dog d)=>0; }',
            'peer.cs': ('class Peer { int Read(Other o, Dog x)=>o.Take(x); '
                        'int WithCat(Api a, Cat c)=>a.Take(c); }'),
        })
        self.check_calls('User.Use(Api)', 'Api.Take(Dog)')
        self.check_calls('Peer.WithCat(Api, Cat)', missing=[('Take', 'unresolved')])
        self.step({'api.cs': api[:-1] + 'public int Take(Cat c)=>2; }'})
        self.check_calls('User.Use(Api)', missing=[('Take', 'ambiguous')])
        self.check_calls('User.Typed(Api, Dog)', 'Api.Take(Dog)')
        self.check_calls('Peer.Read(Other, Dog)', 'Other.Take(Dog)')
        self.check_calls('Peer.WithCat(Api, Cat)', 'Api.Take(Cat)')
        self.step({'api.cs': api})
        self.assertEqual(self.graph, initial)

    def test_hidden_base_method(self):
        """A caller can change its target without changing its number of edges."""
        api = 'class Api : Base { public int Existing()=>0; }'
        initial = self.start({
            'api.cs': api,
            'base.cs': ('class Base { public int Pick()=>1; } '
                        'class Other { public int Pick()=>3; }'),
            'user.cs': 'class User { int Read(Api a)=>a.Pick(); }',
        })
        self.check_calls('User.Read(Api)', 'Base.Pick()')
        self.step({'api.cs': api[:-1] + 'public new int Pick()=>2; }'})
        self.check_calls('User.Read(Api)', 'Api.Pick()')
        self.step({'api.cs': api})
        self.check_calls('User.Read(Api)', 'Base.Pick()')
        # Changing only the base also changes the target in an untouched caller.
        self.step({'api.cs': api.replace('Base', 'Other')})
        self.check_calls('User.Read(Api)', 'Other.Pick()')
        self.step({'api.cs': api})
        self.assertEqual(self.graph, initial)

    def test_extension_shadowing(self):
        """An instance method takes precedence over an extension in another file."""
        view = 'class View { public int Read()=>1; }'
        ext = 'static class Ext { public static int Value(this View v)=>1; }'
        initial = self.start({
            'view.cs': view,
            'ext.cs': ext,
            'user.cs': 'class User { int Go(View v)=>v.Pick(); }',
        })
        self.check_calls('User.Go(View)', missing=[('Pick', 'unresolved')])
        self.step({'ext.cs': ext[:-1] + 'public static int Pick(this View v)=>2; }'})
        self.check_calls('User.Go(View)', 'Ext.Pick(View)')
        self.step({'view.cs': view[:-1] + 'public int Pick()=>3; }'})
        self.check_calls('User.Go(View)', 'View.Pick()')
        self.step({'view.cs': view})
        self.check_calls('User.Go(View)', 'Ext.Pick(View)')
        self.step({'ext.cs': ext})
        self.assertEqual(self.graph, initial)

    def test_explicit_interface(self):
        """Add a dispatch target for the interface without exposing it on the class."""
        view = 'class View : IView { public int Read()=>2; }'
        initial = self.start({
            'interface.cs': 'interface IView { int Pick(); }',
            'view.cs': view,
            'user.cs': ('class User { int Go(IView v)=>v.Pick(); '
                        'int Direct(View v)=>v.Pick(); }'),
        })
        self.check_calls('User.Go(IView)', 'IView.Pick()')
        self.step({'view.cs': view[:-1] + 'int IView.Pick()=>1; }'})
        self.check_calls('User.Go(IView)', 'IView.Pick()', 'View.Pick()')
        self.check_calls('User.Direct(View)', missing=[('Pick', 'unresolved')])
        calls = [link['relation'] for link in self.graph['links'] if link['name'] == 'Pick']
        self.assertEqual(calls, ['calls', 'dispatches_to'])
        self.step({'view.cs': view})
        self.assertEqual(self.graph, initial)

    def test_non_adjacent_edits(self):
        """Reverse two distant saves and compare them with one out-of-order batch."""
        left = 'class Left { public int Now()=>Right.Shared(); }'
        right = 'class Right { public static int Shared()=>0; public int End()=>1; }'
        initial = self.start({
            'a.cs': left,
            'm.cs': ('class Probe { int Use(Left a, Right z)=>'
                     'a.Next()+z.End()+a.Now()+Right.Shared(); }'),
            'z.cs': right,
        })
        added = left[:-1] + 'public int Next()=>3; }'
        removed = 'class Right { public static int Shared()=>0; }'
        self.step({'a.cs': added})
        self.step({'z.cs': removed})
        self.check_calls('Probe.Use(Left, Right)', 'Left.Next()', 'Left.Now()',
                         'Right.Shared()', missing=[('End', 'unresolved')])
        sequential = self.graph
        self.step({'a.cs': left, 'z.cs': right})
        self.assertEqual(self.graph, initial)
        self.step({'z.cs': removed, 'a.cs': added})
        self.assertEqual(self.graph, sequential)
        self.step({'z.cs': right})
        self.step({'a.cs': left})
        self.assertEqual(self.graph, initial)


if __name__ == '__main__':
    CLI = Path(sys.argv.pop(1)).resolve()
    unittest.main()
