"""Check typed method-slice candidates against independent complete builds."""
import sys
import unittest

import kernel
import selection


class DispatchScope(unittest.TestCase):
    """The shared edit helper checks all snapshot artifacts against a cold rebuild."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    links = selection.Selection.links

    def test_java_slice(self):
        """Retain a clean sibling's external calls and skip its imported providers."""
        files = {f'api/X{i}.java': f'package api; public class X{i} {{ public static void ok() {{}} }}'
                 for i in range(24)}
        imports = ''.join(f'import api.X{i}; ' for i in range(24))
        calls = ''.join(f'X{i}.ok();' for i in range(24))
        caller = ('package impl; ' + imports + 'import api.Port; class Client { void keep(){' + calls +
                  '} void edit(Port p){ p.send(); } }')
        files.update({'api/Port.java':'package api; public interface Port { void send(); void save(); }',
                      'api/Worker.java':('package api; public class Worker implements Port {'
                                         ' public void send() {} public void save() {} }'),
                      'Client.java':caller})
        self.start(files, '--semantic')
        result = self.edit({'Client.java': caller.replace('p.send()', 'p.save()')})
        self.assertEqual(result['reusedMethods'], 1)
        self.assertEqual(result['summaryFiles'], 2)
        self.assertEqual(len(self.links('imports')), 25)
        self.assertEqual(self.links('dispatches_to'), [('impl.Client.edit(1)', 'api.Worker.save(0)')])

    def test_es_forwarder(self):
        """Keep unrelated imports but follow a changed call through a renamed ES export."""
        caller = ("import { ok } from './kept'; import { aa, bb } from './barrel'; "
                  "export function keep(){ ok(); } export function edit(){ aa(); }")
        files = {'kept.ts':'export function ok() {}',
                 'barrel.ts':"export { left as aa, right as bb } from './api';",
                 'api.ts':'export function left(){} export function right(){}',
                 'caller.ts':caller}
        self.start(files, '--semantic')
        result = self.edit({'caller.ts':caller.replace('aa();','bb();')})
        self.assertEqual(result['reusedMethods'], 1)
        self.assertEqual(result['summaryFiles'], 2)
        self.assertEqual(len(self.links('imports')), 3)  # caller to both modules and barrel to api
        self.assertIn(('edit(0)','right(0)'), self.links('calls'))

    def test_changed_modules(self):
        """Changing an import or a second file must invalidate the prior module anchor."""
        caller = ("import { ok } from './left'; export function keep(){ ok(); } "
                  "export function edit(){ ok(); }")
        self.start({'left.ts':'export function ok(){}', 'right.ts':'export function ok(){}',
                    'caller.ts':caller}, '--semantic')
        result = self.edit({'caller.ts':caller.replace('./left','./right')})
        self.assertEqual(result['reusedMethods'], 0)
        self.assertEqual(len(self.links('imports')), 1)
        result = self.edit({'caller.ts':caller, 'left.ts':None})
        self.assertEqual(result['reusedMethods'], 0)
        self.assertFalse(self.links('imports'))
        self.assertFalse(self.links('calls'))

    def test_ambiguous_import(self):
        """A repeated module key and duplicate implementation must remain ambiguous."""
        caller = ("import { ok } from './same'; import { a, b } from './target'; "
                  "function keep(){ ok(); } function edit(){ a(); }")
        self.start({'same.ts':'export function ok(){}', 'same.js':'export function ok(){}',
                    'target.ts':'export function a(){} export function b(){}',
                    'caller.ts':caller}, '--semantic')
        result = self.edit({'caller.ts':caller.replace('a();','b();')})
        self.assertEqual(result['reusedMethods'], 1)
        self.assertEqual(self.links('calls'), [('edit(0)','b(0)')])
        self.assertEqual(len(self.links('imports')), 1)


if __name__ == '__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
