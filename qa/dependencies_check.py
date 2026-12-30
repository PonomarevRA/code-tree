"""Exercise logical symbol relocation and sparse typed dependency closure."""
import sys
import unittest

import kernel
import selection
from stream import invoke, frames


class Dependencies(unittest.TestCase):
    """Each edit verifies against a full build, including all index bytes."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    links = selection.Selection.links

    def test_ts_alias_dispatch(self):
        """Two alias hops, an implementation and a duplicate stem cannot be skipped."""
        caller = "import { Port } from './facade'; export function use(p: Port) { p.send(5); }"
        api = 'export interface Port { send(x: number): void; save(x: number): void; }'
        files = {f'n/{i}.ts': f'export class Unused{i} {{}}' for i in range(130)}
        files.update({'api.ts': api, 'facade.ts': "export { Port } from './api';",
                      'worker.ts': "import { Port } from './api'; export class Worker implements Port { send(x: number) {} save(x: number) {} }",
                      'use.ts': caller})
        self.start(files, '--semantic')
        stats = self.edit({'use.ts': caller.replace('p.send', 'p.save')})
        self.assertTrue(stats['selective'])
        self.assertEqual(stats['summaryFiles'], 3)
        self.assertEqual(self.links('dispatches_to'), [('use(1)', 'Worker.save(1)')])
        self.edit({'facade.js': "export { Port } from './api';"})
        self.assertEqual(self.edit({'use.ts': caller})['summaryFiles'], 4)

    def test_java_returns(self):
        """Follow a chained receiver into every sibling but ignore unrelated classes."""
        caller = 'package a; class Client { void test(A a) { a.make().go(); } }'
        files = {f'lib/{i}.java': f'package a; class Other{i} {{}}' for i in range(130)}
        files.update({'A.java': 'package a; class A { Port make() { return null; } }',
                      'Port.java': 'package a; interface Port { void go(); void to(); }',
                      'Impl.java': 'package a; class Impl implements Port { public void go() {} public void to() {} }',
                      'Client.java': caller})
        self.start(files, '--semantic')
        stats = self.edit({'Client.java': caller.replace('.go()', '.to()')})
        self.assertTrue(stats['selective'])
        self.assertEqual(stats['summaryFiles'], 3)
        self.assertEqual(self.links('dispatches_to'), [('a.Client.test(1)', 'a.Impl.to(0)')])

    def test_overlapping_providers(self):
        """Only complete coverage permits streaming without provider expansion."""
        caller = 'class User { void use(Port p, Sink s){ p.send(); s.send(); } }'
        files = {'Port.java': 'interface Port { void send(); void save(); }',
                 'Sink.java': 'interface Sink { void send(); void save(); }',
                 'User.java': caller}
        for i in range(24):
            files[f'W{i}.java'] = (f'class W{i} implements Port, Sink {{'
                                   ' public void send() {} public void save() {} }')
        self.start(files, '--semantic', '--infer', '--segmented')
        complete = self.edit({'User.java': caller.replace('send', 'save')})
        self.assertTrue(complete['selective'])
        self.assertLess(complete['bindingLookups'], 10)
        self.assertEqual(complete['summaryFiles'], 26)
        self.assertEqual(len(self.links('dispatches_to')), 48)
        # Two overlapping posting lists must not count the same file twice.
        self.edit({'Unused.java': 'class Unused {}'})
        partial = self.edit({'User.java': caller})
        self.assertTrue(partial['selective'])
        self.assertEqual(partial['summaryFiles'], 26)
        self.assertEqual(len(self.links('dispatches_to')), 48)

    def test_wide_frontier_budget(self):
        """Reject a queued family before decoding its first summary.
        The 2 KiB path on 16 x 520 method nodes alone exceeds 16 MiB.
        An unrelated file prevents the complete-coverage shortcut.
        """
        caller = 'class User { void use(Port p){ p.send(); } }'
        files = {'Port.java': 'interface Port { void send(); void save(); }',
                 'User.java': caller, 'Unused.java': 'class Unused {}'}
        prefix = ('a' * 127 + '/') * 16
        methods = ''.join(f'void m{i}(){{}}' for i in range(520))
        for i in range(16):
            files[f'{prefix}W{i}.java'] = (f'class W{i} implements Port {{'
                                           ' public void send() {} public void save() {} '
                                           + methods + '}')
        self.start(files, '--semantic', '--infer', '--segmented')
        result = self.edit({'User.java': caller.replace('send', 'save')})
        self.assertLess(result['bindingLookups'], 10)
        self.assertEqual(result['summaryFiles'], 18)
        self.assertEqual(len(self.links('dispatches_to')), 16)

    def test_unchanged_method(self):
        """Removing the first access chain must shift result slots in the second chain."""
        caller = ('package a; class Client { void keep(A a) { a.make().go(); }'
                  ' void test(A a) { a.make().go(); } }')
        files = {'A.java': 'package a; class A { Port make() { return null; } }',
                 'Port.java': 'package a; interface Port { void go(); void to(); }',
                 'Impl.java': 'package a; class Impl implements Port { public void go() {} public void to() {} }',
                 'Client.java': caller}
        self.start(files, '--semantic')
        revised = caller.replace('test(A a) { a.make().go()', 'test(A a) { a.make().to()')
        stats = self.edit({'Client.java': revised})
        self.assertEqual(stats['reusedMethods'], 1)
        self.assertEqual(len(self.links('dispatches_to')), 2)
        moved = self.edit({'Client.java': '\n' + revised})
        self.assertEqual(moved['reusedMethods'], 0)
        original = self.edit({'Client.java': caller, 'duplicate/Port.java': files['Port.java']})
        self.assertEqual(original['reusedMethods'], 0)
        self.assertFalse(self.links('dispatches_to'))

    def test_column_only(self):
        """A shifted call can retain typed edges. Replacing its name must rebind."""
        code = "import { A } from './api'; export function use(x: A) { x.go(); }"
        self.start({'api.ts':'export class A { go() {} to() {} }', 'client.ts':code}, '--semantic')
        shifted = code.replace('x.go()', '    x.go()')
        result = self.edit({'client.ts':shifted})
        self.assertEqual((result['summaryFiles'],result['bindingLookups']), (0,0))
        self.assertTrue(result['patched'])
        result = self.edit({'client.ts':shifted.replace('x.go()', 'x.to()')})
        self.assertGreater(result['bindingLookups'],0)

    def test_stable_reorder(self):
        """Reorder, insert and remove local symbols while unrelated callers remain clean."""
        self.start({'api.py': 'def a(): pass\ndef b(): pass\n', 'x.py': 'def f(): pass\n',
                    'call.py': 'from api import a\ndef main(): a()\n'})
        before = invoke(kernel.CLI, 'stable', self.current, 'api.py:1:5')['stableId']
        for source, line in [('def b(): pass\ndef c(): pass\ndef a(): pass\n', 3),
                             ('def b(): pass\ndef a(): pass\n', 2)]:
            result = self.edit({'api.py': source})
            self.assertGreaterEqual(result['reused'], 1)
            self.assertEqual(invoke(kernel.CLI, 'stable', self.current, f'api.py:{line}:5')['stableId'], before)
            self.assertEqual(len(self.links('calls')), 1)

    def test_typed_version(self):
        """Never trust a changed directory marker. A complete typed removal restores v2."""
        self.start({'a.c': 'int f(){return 0;}'}, '--semantic')
        self.edit({'b.ts': 'export function run(){}'})
        index = self.current / 'bindings.ctb'
        contents = index.read_bytes()
        self.assertEqual(contents[:8], b'CTBIND03')
        index.write_bytes(b'CTBIND02' + contents[8:])
        invoke(kernel.CLI, 'update', self.current, self.root / 'bad', data=b''.join(frames({})), fail=True)
        index.write_bytes(contents)
        self.edit({'b.ts': None})
        self.assertEqual((self.current / 'bindings.ctb').read_bytes()[:8], b'CTBIND02')


if __name__ == '__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
