"""
Compare structural method edits with complete builds under Atlas save settings.
"""
import sys
import unittest

import kernel
import selection
from stream import invoke


FLAGS = ('--semantic', '--infer', '--segmented')


class TypedRebinding(unittest.TestCase):
    """
    Kernel compares every binary artifact and runs verify after each revision.
    """
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    links = selection.Selection.links

    def step(self, path, source, rebound):
        """
        Require both bounded decoding and the expected number of actual rebinds.
        """
        result = self.edit({path: source})
        self.assertEqual((result['rebound'], result['decodedFiles']), (rebound, rebound))
        return result['snapshot']['unresolved']

    def test_java_mixed(self):
        """
        Keep clean callers across page and target shifts, then repair two formerly
        unresolved static calls and a second caller on rename. Restore the base.
        """
        api = 'package p; public final class Api { public static int keep() { return 1; } }'
        files = {f'mid/F{i}.java': f'class F{i} {{ int idle() {{ return {i}; }} }}' for i in range(66)}
        files.update({
            'a.java': 'package p; class A { int run(){ return Api.later()+Api.later(); } }',
            'Api.java': api,
            'z.java': 'package p; class Z { int use(){ return Api.keep()+Api.moved(); } }',
            'peer.ts': 'export function peer() { later(); moved(); }',
        })
        self.start(files, *FLAGS)
        original = invoke(kernel.CLI, 'export', self.current)
        added = api.replace('Api {', 'Api { public static int fresh() { return keep(); }\n')
        self.step('Api.java', added, 1)
        self.assertIn(('p.Api.fresh(0)', 'p.Api.keep(0)'), self.links('calls'))
        self.step('Api.java', api, 1)
        self.step('Api.java', added.replace('fresh', 'later'), 2)
        self.assertEqual(self.links('calls').count(('p.A.run(0)', 'p.Api.later(0)')), 2)
        self.step('Api.java', added.replace('fresh', 'moved'), 3)
        self.assertIn(('p.Z.use(0)', 'p.Api.moved(0)'), self.links('calls'))
        self.step('Api.java', api, 2)
        self.assertEqual(invoke(kernel.CLI, 'export', self.current), original)

    def test_es_barrel(self):
        """
        A path alias and re-export rename the receiver. Keep a clean caller and
        shift a second class with an inheritance edge in the edited module.
        """
        api = 'export class Api { static keep() {} }\nclass Sub extends Api {}'
        self.start({
            'tsconfig.json': '{"files":["src/api.ts"],"compilerOptions":{"paths":{"@core/*":["src/*"]}}}',
            'src/api.ts': api,
            'src/bridge.ts': "export {Api as Alias} from './api';",
            'a.ts': "import {Alias as A} from '@core/bridge'; export function go(){ A.later(); }",
            'b.js': "import {Api} from './src/api'; function other(){ Api.moved(); }",
            'sibling.ts': "import {Api} from './src/api'; function sibling(){ Api.keep(); }",
            'untouched.java': 'class Peer { void run(){ later(); moved(); } }',
        }, *FLAGS)
        added = api.replace('Api {', 'Api { static fresh(){ Api.keep(); }\n', 1)
        self.step('src/api.ts', added, 1)
        self.assertIn(('sibling(0)', 'Api.keep(0)'), self.links('calls'))
        self.step('src/api.ts', api, 1)
        self.step('src/api.ts', added.replace('fresh', 'later'), 2)
        self.assertIn(('go(0)', 'Api.later(0)'), self.links('calls'))
        self.step('src/api.ts', added.replace('fresh', 'moved'), 3)
        self.assertIn(('other(0)', 'Api.moved(0)'), self.links('calls'))
        self.step('src/api.ts', api, 2)
        self.assertEqual(self.links('calls'), [('sibling(0)', 'Api.keep(0)')])

    def test_java_override(self):
        """
        Existing interface calls gain and lose a dispatch candidate in another file.
        """
        worker = 'class Worker implements Port { public void idle() {} }'
        self.start({
            'Worker.java': worker, 'Port.java': 'interface Port { void send(); }',
            'Caller.java': 'class Caller { void use(Port p){ p.send(); } }',
            'Peer.java': 'class Peer {}',
        }, *FLAGS)
        self.step('Worker.java', worker.replace('idle', 'send'), 2)
        self.assertEqual(self.links('dispatches_to'), [('Caller.use(1)', 'Worker.send(0)')])
        self.step('Worker.java', worker, 2)
        self.assertFalse(self.links('dispatches_to'))

    def test_ts_return_chain(self):
        """
        Restoring a missing first call must also restore downstream receiver types.
        """
        api = 'export class Api { run() {} }'
        self.start({
            'api.ts': api,
            'user.ts': "import {Api} from './api'; function go(a: Api){ a.make().run(); }",
            'idle.ts': 'export function idle() {}',
        }, *FLAGS)
        added = api.replace('run()', 'make(): Api { return this; } run()')
        self.assertEqual(self.step('api.ts', added, 2), 0)
        self.assertIn(('go(1)', 'Api.run(0)'), self.links('calls'))
        self.assertEqual(self.step('api.ts', api, 2), 2)
        self.assertFalse(self.links('calls'))

    def test_java_ambiguity(self):
        """
        Same-arity overloads keep the full fallback, including ambiguous old sites.
        """
        api = 'class Api { static void send(int n) {} }'
        self.start({
            'Api.java': api,
            'User.java': 'class User { void call() { Api.send(1); } }',
            'Idle.java': 'class Idle {}',
        }, *FLAGS)
        result = self.edit({'Api.java': api[:-1] + 'static void send(long n) {} }'})
        self.assertEqual(result['rebound'], 3)
        graph = invoke(kernel.CLI, 'export', self.current)
        missing = [site['reason'] for n in graph['nodes'] for site in n.get('unresolved', [])]
        self.assertEqual(missing, ['ambiguous'])
        self.assertEqual(self.edit({'Api.java': api})['rebound'], 3)
        self.assertEqual(self.links('calls'), [('User.call(0)', 'Api.send(1)')])

    def test_same_count_context(self):
        """
        A method rename plus an unrelated return change requires a full replay,
        including callers with no use of the edited name.
        """
        api = 'class Api { A get(){ return null; } void old() {} }'
        self.start({
            'Api.java': api, 'A.java': 'class A { void run() {} }',
            'B.java': 'class B { void run() {} }',
            'User.java': 'class User { void go(Api a){ a.get().run(); } }',
        }, *FLAGS)
        self.assertIn(('User.go(1)', 'A.run(0)'), self.links('calls'))
        revised = api.replace('A get', 'B get').replace('old', 'other')
        self.assertEqual(self.edit({'Api.java': revised})['rebound'], 4)
        self.assertIn(('User.go(1)', 'B.run(0)'), self.links('calls'))

    def test_changed_context(self):
        """
        A renamed method cannot hide a changed field declaration or ES export.
        A previously silent field access can become a real dependency.
        """
        api = 'export class Api { old() {} }'
        self.start({
            'api.ts': api,
            'user.ts': "import {Api} from './api'; function go(a: Api){ return a.value; }",
            'other.js': 'function idle() {}',
        }, *FLAGS)
        field = 'export class Api { value: number; next() {} }'
        self.assertEqual(self.edit({'api.ts': field})['rebound'], 3)
        self.assertEqual(self.links('reads_field'), [('go(1)', 'Api.value')])
        hidden = 'class Api { value: number; renamed() {} }'
        self.assertEqual(self.edit({'api.ts': hidden})['rebound'], 3)
        self.assertFalse(self.links('reads_field'))
        self.assertEqual(self.edit({'api.ts': field, 'other.js': 'function revised() {}'})['rebound'], 3)


if __name__ == '__main__':
    kernel.CLI = sys.argv.pop(1)
    unittest.main()
