"""Compare scoped rebinds to a complete cold snapshot for every revision."""
import sys
import unittest

import kernel
from stream import invoke


class Selection(unittest.TestCase):
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def links(self, relation):
        """Keep overload signatures and multiplicity visible in targeted assertions."""
        data = invoke(kernel.CLI,'export',self.current)
        names = {node['id']:node['signature'] for node in data['nodes']}
        return [(names[e['source']], names[e['target']])
                for e in data['links'] if e['relation']==relation]

    def test_posting_width(self):
        """Cross the one-byte file ordinal boundary in both directions."""
        files = {f'f{i:03}.c':f'int fn{i}(){{return 1;}}' for i in range(256)}
        self.start(files)
        self.edit({'a.c':''})
        self.edit({'f120.c':'int changed(){return 1;}'})
        # A second provider can legally have the same global key.
        self.edit({'f121.c':'int changed(){return 2;}'})
        self.edit({'a.c':None,'f002.c':None,'z.c':'int added(){return fn5();}'})
        self.edit({'z.c':'int added(){return changed();}'})

    def test_posting_prefix(self):
        """Rebuild key prefixes after insertion, deletion and full replacement."""
        files = {f'lib/f{i:03}.c':f'int fn{i}(){{return 1;}}' for i in range(514)}
        self.start(files,'--semantic')
        table = (self.current/'bindings.ctb').read_bytes()
        self.assertEqual(int.from_bytes(table[8:12],'little'),1028)
        self.edit({'first.c':'int more(){return 0;}'})
        self.edit({'lib/f002.c':None})
        self.edit({path:None for path in self.files} | {'empty.c':''})
        self.edit({'new.c':'int after(){return 0;}'})

    def test_ordinal_runs(self):
        """Keep clean Python targets across unrelated C growth, gaps and shrinkage."""
        files = {'a.c':'int before(){return 0;}',
                 'b.py':'def target(): pass\n',
                 'c.c':'int middle(){return 2;}',
                 'd.py':'from b import target\ndef caller(): target()\n',
                 'end.c':'int last(){return 3;}'}
        self.start(files,'--semantic')
        original = self.links('calls')
        self.assertEqual(len(original),1)
        for delta in [{'a.c':files['a.c']+' int extra(){return 1;}','c.c':None},
                      {'a.c':None,'00.c':'int head(){return 4;}','cc.c':'int mid(){return 5;}'},
                      {'00.c':None,'cc.c':None}]:
            stats = self.edit(delta)
            self.assertGreaterEqual(stats['reused'],2)
            self.assertEqual(self.links('calls'),original)

    def test_dispatch(self):
        """Implementations do not need direct imports from their caller."""
        api = 'export interface Port { send(x: number): void; save(x: number): void; }'
        worker = "import { Port } from './api'; export class Worker implements Port { send(x: number) {} save(x: number) {} }"
        caller = "import type { Port as P } from './api'; export function use(p: P) { p.send(5); }"
        files = {f'p{i}.c':f'int fn{i}(){{return 1;}}' for i in range(100)}
        files.update({'Port.java':'interface Port { void save(int x); }',
                      'api.ts':api, 'worker.ts':worker, 'client.ts':caller})
        self.start(files,'--semantic')
        result = self.edit({'client.ts':caller.replace('p.send','p.save')})
        self.assertTrue(result['selective'])
        self.assertEqual((result['decodedFiles'],result['summaryFiles']),(1,2))
        self.assertEqual(self.links('dispatches_to'),[('use(1)','Worker.save(1)')])
        # A structural change must refresh the family, including unseen implementations.
        result = self.edit({'other.ts':worker.replace('Worker','Other')})
        self.assertFalse(result['selective'])
        self.assertEqual(len(self.links('dispatches_to')),2)

    def test_java_and_csharp(self):
        """Dense C# IDs and global Java IDs can share one incremental transaction."""
        caller = 'package app; import api.Port; class User { void use(Port p) { p.run(); } }'
        cs = 'class Caller { int Call(){return Api.Left();} }'
        self.start({'Port.java':'package api; public interface Port { void run(); void log(); }',
                    'Impl.java':'package api; public class Impl implements Port { public void run() {} public void log() {} }',
                    'Client.java':caller, 'untouched.ts':'class T { f(){} }',
                    'client.cs':cs,
                    'target.cs':'public static class Api { public static int Left(){return 0;} public static int Next(){return 1;} }'},
                   '--semantic','--structure')
        result = self.edit({'Client.java':caller.replace('p.run','p.log'),
                            'client.cs':cs.replace('Left','Next')})
        self.assertTrue(result['selective'])
        self.assertEqual(result['summaryFiles'],3)
        self.assertEqual(self.links('dispatches_to'),[('app.User.use(1)','api.Impl.log(0)')])

    def test_forwarders(self):
        """Re-exported functions can be in JS or TS and duplicate exports remain ambiguous."""
        caller = "import { go, to } from './facade'; function start(){ go(); }"
        lib = 'export function go(){} export function to(){}'
        self.start({'other.py':'def f(): pass', 'client.js':caller,
                    'facade.ts':"export { go, to } from './lib';", 'lib.js':lib},'--semantic')
        result = self.edit({'client.js':caller.replace('go();','to();')})
        self.assertTrue(result['selective'])
        self.assertEqual(result['summaryFiles'],2)
        self.assertEqual(self.links('calls'),[('start(0)','to(0)')])
        self.edit({'lib.ts':lib})
        result = self.edit({'client.js':caller})
        self.assertTrue(result['selective'])
        self.assertFalse(self.links('calls'))

    def test_header_precedence(self):
        """Stable direct headers outrank externs, and absent system headers stay absent."""
        source = '#include "ops.h"\n#include <absent.h>\nint run(){return left();}'
        ops = 'static int left(){return 0;} static int next(){return 1;}'
        self.start({'app.c':source, 'ops.h':ops, 'other.c':'int next(){return 3;}',
                    'unrelated.h':ops, 'far/ops.h':ops, 'ignored.py':'def f(): pass'},
                   '--semantic')
        result = self.edit({'app.c':source.replace('left','next')})
        self.assertTrue(result['selective'])
        self.assertEqual(result['summaryFiles'],2)
        graph = invoke(kernel.CLI,'export',self.current)
        calls = [e['target'] for e in graph['links'] if e['relation']=='calls']
        self.assertEqual(len(calls),1)
        self.assertTrue(calls[0].startswith('ops.h:'))
        # Adding another include invalidates the old owner list.
        result = self.edit({'app.c':'#include "unrelated.h"\n'+source})
        self.assertFalse(result['selective'])


if __name__=='__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
