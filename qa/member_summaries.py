"""Compare structural edits with fresh snapshots, including every index byte."""
import sys
import unittest

import kernel
import selection


FLAGS = ('--semantic', '--segmented', '--infer')


class MemberSummaries(unittest.TestCase):
    """Keep irrelevant files across directory pages so a full scan is observable."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    links = selection.Selection.links

    def check_edit(self, path, source, reused=0):
        """Require a single rebind and a bounded number of provider summaries."""
        row = self.edit({path: source})
        self.assertEqual((row['decodedFiles'], row['rebound']), (1, 1))
        self.assertLess(row['summaryFiles'], 10)
        self.assertGreaterEqual(row['reusedMethods'], reused)

    def test_java(self):
        """Resolve a chain through a later provider and a concrete implementation."""
        api = ('package a; class Api {\n    static int keep() { return 1; }\n'
               '    void old(Maker m) { m.make().send(); } }')
        files = {f'x/F{i}.java': f'package a; class F{i} {{}}' for i in range(65)}
        files.update({
            'Api.java': api,
            'Client.java': 'package a; class Client { int read(){ return Api.keep(); } }',
            'Maker.java': 'package a; class Maker { Port make() { return null; } }',
            'Port.java': 'package a; interface Port { void send(); }',
            'Worker.java': 'package a; class Worker implements Port { public void send() {} }',
        })
        self.start(files, *FLAGS)
        revised = api.replace('Api {', 'Api { void fresh(Maker m) { m.make().send(); }\n')
        self.check_edit('Api.java', revised, 1)
        self.assertIn(('a.Api.fresh(1)', 'a.Worker.send(0)'), self.links('dispatches_to'))
        self.assertIn(('a.Client.read(0)', 'a.Api.keep(0)'), self.links('calls'))
        self.check_edit('Api.java', api, 1)
        self.assertEqual(self.links('dispatches_to'), [('a.Api.old(1)', 'a.Worker.send(0)')])

    def test_ts(self):
        """Preserve a module import and find a receiver exported through a barrel."""
        api = "import { Alias } from './barrel'; export class Api { static keep() {} }"
        files = {f'x/F{i}.ts': f'export class F{i} {{}}' for i in range(65)}
        files.update({
            'api.ts': api,
            'barrel.ts': "export { Service as Alias } from './service';",
            'service.ts': 'export class Service { static go() {} }',
            'user.ts': "import { Api } from './api'; function use() { Api.keep(); }",
        })
        self.start(files, *FLAGS)
        self.check_edit('api.ts', api.replace('Api {', 'Api { static fresh() { Alias.go(); }\n'))
        self.assertIn(('Api.fresh(0)', 'Service.go(0)'), self.links('calls'))
        self.check_edit('api.ts', api)
        self.assertEqual(self.links('calls'), [('use(0)', 'Api.keep(0)')])

    def test_ts_static_export(self):
        """An exported class with local bases has no static dispatch through its aliases."""
        api = ('export class Api implements Local {\n  static keep() {}\n'
               '  static old() { Api.keep(); }\n}\ninterface Local {}')
        files = {f'b{i}.ts': "export { Api as Renamed } from './api';" for i in range(65)}
        files['api.ts'] = api
        self.start(files, *FLAGS)
        revised = api.replace('Local {', 'Local {\n  static fresh() { Api.keep(); }', 1)
        self.check_edit('api.ts', revised, 1)
        self.assertIn(('Api.fresh(0)', 'Api.keep(0)'), self.links('calls'))
        self.check_edit('api.ts', api, 1)

    def test_ts_shared_parent(self):
        """A static receiver can inherit a method via an imported base."""
        api = ("import { Parent } from './base';\n"
               "export class Api extends Parent {\n  static old() { Api.keep(); }\n}")
        files = {'api.ts': api, 'base.ts': 'export class Parent { static keep() {} }'}
        self.start(files, *FLAGS)
        revised = api.replace('Parent {', 'Parent {\n  static fresh() { Api.keep(); }')
        self.check_edit('api.ts', revised, 1)
        self.assertIn(('Api.fresh(0)', 'Parent.keep(0)'), self.links('calls'))
        self.check_edit('api.ts', api, 1)

    def test_ts_callback(self):
        """Recreate contains once per callback, after all calls in its parent."""
        api = ("export class Api {\n  static push() {}\n  static run(xs: string[]) {\n"
               "    Api.push(); xs.map(x => Api.push());\n  }\n}")
        self.start({'api.ts': api, 'z.ts': 'export class Tail {}'}, *FLAGS)
        self.assertEqual(len(self.links('contains')), 1)
        revised = api.replace('Api {', 'Api {\n  static fresh() { Api.push(); }')
        self.check_edit('api.ts', revised, 1)
        self.assertEqual(len(self.links('contains')), 1)
        self.check_edit('api.ts', api, 1)
        self.assertEqual(len(self.links('contains')), 1)

    def test_java_conflict(self):
        """A shifted unresolved call must bind to the inserted member and unbind on undo."""
        api = 'class Api {\n  int old() { return later(); }\n  int keep() { return old(); }\n}'
        self.start({'Api.java': api, 'z.java': 'class Other {}'}, *FLAGS)
        revised = api.replace('Api {', 'Api {\n  int later() { return 1; }')
        self.check_edit('Api.java', revised, 1)
        self.assertIn(('Api.old(0)', 'Api.later(0)'), self.links('calls'))
        self.check_edit('Api.java', api, 1)
        self.assertEqual(self.links('calls'), [('Api.keep(0)', 'Api.old(0)')])

    def test_csharp(self):
        """Shift prior calls, a dispatch site and a missing call past an insertion."""
        files = {f'x/F{i}.cs': f'class F{i} {{ public int Often()=>1; }}' for i in range(65)}
        api = ('class Api : Base {\n'
               '    int Old(F1 f) => f.Often() + Keep() + Keep() + Missing();\n'
               '    int Go(Base x) => x.Run();\n'
               '    int Keep() => 42;\n}')
        files.update({
            'api.cs': api,
            'base.cs': 'public class Base { public virtual int Run()=>0; }',
            'child.cs': 'public class Child : Base { public override int Run()=>1; }',
            'z.cs': 'class Other { public static int Get()=>1; }',
        })
        self.start(files, *FLAGS)
        revised = api.replace('Base {', 'Base {\n    static int Fresh() => Other.Get();')
        self.check_edit('api.cs', revised, 2)
        self.assertIn(('Api.Fresh()', 'Other.Get()'), self.links('calls'))
        self.assertEqual(self.links('calls').count(('Api.Old(F1)', 'Api.Keep()')), 2)
        self.assertIn(('Api.Go(Base)', 'Child.Run()'), self.links('dispatches_to'))
        self.check_edit('api.cs', api, 2)

    def test_csharp_conflict(self):
        """The new name resolves a previously missing call in the edited file."""
        api = 'class Api { int Old() => Later(); }'
        self.start({'api.cs': api, 'z.cs': 'class Other {}'}, *FLAGS)
        result = self.edit({'api.cs': api[:-1] + ' int Later()=>3; }'})
        self.assertEqual(result['reusedMethods'], 0)
        self.assertEqual(self.links('calls'), [('Api.Old()', 'Api.Later()')])

    def test_csharp_context(self):
        """A simultaneous overload input change must invalidate the old binding."""
        api = 'class Api { int Old() => B.Get(1); }'
        self.start({'api.cs': api, 'b.cs': ('class B { public static int Get(int x)=>1; '
                                           'public static int Get(string x)=>2; }')}, *FLAGS)
        revised = api.replace('1', '"two"').replace('Api {', 'Api { int Added()=>0;')
        result = self.edit({'api.cs': revised})
        self.assertEqual(result['reusedMethods'], 0)
        self.assertEqual(self.links('calls'), [('Api.Old()', 'B.Get(string)')])


if __name__ == '__main__':
    kernel.CLI = sys.argv.pop(1)
    unittest.main()
