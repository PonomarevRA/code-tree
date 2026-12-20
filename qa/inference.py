"""Contract tests independent of the held-out languages."""
import json
from pathlib import Path
import subprocess
import sys
import unittest
from cache_check import INDEX, rows
import stream
from stream import frames,invoke


class Inference(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Use only the normal public reader, including after indexed updates."""
        return invoke(stream.BINARY,'export',self.snapshot)

    def test_routing(self):
        """Opting in changes no registered declarations, targets or call reasons."""
        known = {'main.py':'def go(): pass','a.m':'function y = run()\ny = 1;\nend',
                 'b.h':'int f(){return 0;}','app/build.gradle.kts':'plugins {}',
                 'templates/a.yaml':'{{ include "helper" . }}','run.sh.in':'#!/bin/sh\nrun(){ echo ok; }'}
        self.flags=['--semantic']
        self.step(known)
        before = self.graph()
        self.snapshot=None
        self.flags=['--infer','--semantic']
        self.step(known)
        after = self.graph()
        self.assertEqual(before['nodes'],after['nodes'])
        self.assertEqual(before['links'],after['links'])
        self.assertEqual(before['metadata']['providers'],after['metadata']['providers'])
        self.assertEqual(sum(after['metadata']['inference'].values()),0)
        self.step({'x.other':'fn alien(){alien();}'})
        self.assertEqual(self.graph()['metadata']['inference']['recognized'],1)
        self.step({'x.other':None})

    def test_default_and_updates(self):
        """The original policy is inherited. Changes cannot switch modes in place."""
        file={'demo.zzq':'fn leaf(a) { return a; }\nfn run(){ return leaf(1); }'}
        invoke(stream.BINARY,'stream',self.root/'bad',data=b''.join(frames(file)),fail=True)
        self.step({'a.py':'def go(): pass'})
        invoke(stream.BINARY,'update',self.snapshot,self.root/'no',data=b''.join(frames(file)),fail=True)
        self.snapshot=None
        self.flags=['--infer']
        self.step(file|{'a.py':'def go(): pass'})
        graph = self.graph()
        self.assertEqual([e['reason'] for e in graph['links']],['inferred-local'])
        self.assertEqual(graph['links'][0]['evidence'],'native-inferred')
        self.step({'demo.zzq':'Only a paragraph.'})
        self.assertEqual(self.graph()['metadata']['inference']['abstained'],1)
        self.step(file)
        self.step({'demo.zzq':None})
        self.step({})
        self.step({'new.other':file['demo.zzq']})

    def test_boundaries(self):
        """Do not cross file, method, arity, comment, string or ambiguous boundaries."""
        self.flags=['--infer']
        self.step({'a.opaqueq':'fn leaf(x){ return x; }\nfn run(){ return leaf(); }',
                   'b.opaqueq':'fn caller(){ leaf(1); }',
                   'c.opaqueq':'fn leaf(x){return 1;}\nfn other(){ obj.leaf(1); /* SECRET_SENTINEL */ "leaf(1)"; }',
                   'd.opaqueq':'fn leaf(a){}\nfn leaf(b){}\nfn run(){leaf(1);}',
                   'e.opaqueq':'fn broken( {',
                   'f.opaqueq':'// fn ghost() { ghost(); }'})
        graph=self.graph()
        self.assertFalse(graph['links'])
        self.assertNotIn('SECRET_SENTINEL',json.dumps(graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'SECRET_SENTINEL',row)
        self.assertEqual(graph['metadata']['inference'],dict(abstained=1,rejected=1,recognized=4))

    def test_scope(self):
        """An inner function or parameter name must not leak into a peer scope."""
        self.flags=['--infer']
        self.step({'one.zzq':'fn helper(x){return x} fn run(helper){return helper(1)}',
                   'two.zzq':'fn outer(){fn privateHelper(){}} fn unrelated(){privateHelper()}',
                   'note.zzq':'Invoice total = fixed\nPayment due = now'})
        graph=self.graph()
        self.assertFalse(graph['links'])
        self.assertFalse([n for n in graph['nodes'] if n['file']=='note.zzq'])

    def test_scoped_call_style(self):
        """A bare equation in a sibling scope cannot alter argument counting."""
        self.flags=['--infer']
        self.step({'scope.zzq': 'fn a() { fn f(x) { return x; } f(1,2); }\n'
                                'fn b() { let f z = z; f 2; }\n'
                                'fn c() { fn f(x,y) { return y; } f(1,2); }'})
        graph=self.graph()
        destinations={n['id']:n['line'] for n in graph['nodes']}
        self.assertEqual(sorted((e['line'],destinations[e['target']]) for e in graph['links']),[(2,2),(3,3)])

    def test_argument_labels(self):
        """Explicit external labels can select a same-arity overload. Mixed evidence abstains."""
        self.flags=['--infer']
        self.step({'demo.zzq':'func draw(in box: Int, _ y: Int) { return y; }\n'
                              'func draw(on disk: Int, _ y: Int) { return y; }\n'
                              'func render() { draw(on: 1, 2); draw(in: 3, 4); draw(4, 5); draw(at: 0, 1); }\n',
                   'opaque.zzq':'func save(by id: Int) {} func save(x: Int) {} func run(){ save(by: 4); }'})
        graph=self.graph()
        nodes={n['id']:n for n in graph['nodes']}
        calls=sorted((e['column'],nodes[e['target']]['line']) for e in graph['links'])
        self.assertEqual([target for _,target in calls],[2,1])
        self.assertTrue(all(nodes[e['source']]['file']=='demo.zzq' for e in graph['links']))

    def test_clauses(self):
        """A complete goal, decimal point and opaque comments require separate boundaries."""
        self.flags=['--infer']
        self.step({'a.zzq':'half(X,Y) :- Y is X // 2.\n'
                           'apply(X,Y) :- half(X,Y), Y > 1.5. % half(X, T)\n'
                           'loose(X) :- half(X,T)\n',
                   'b.zzq':'fn noise(){ // half(4,x)\n}\n// ghost(V) :- ghost(V).\n',
                   'c.zzq':'items(apples, bananas).\n'})
        graph=self.graph()
        self.assertEqual(sorted(n['name'] for n in graph['nodes']),['apply','half','noise'])
        self.assertEqual([e['line'] for e in graph['links']],[2])

    def test_returned_function(self):
        """An inner helper shares a spelling with the exported closure and stays local."""
        self.flags=['--infer']
        self.step({'test.zzq':'let walk =\n  let rec walk dst src =\n    walk dst src\n  in\n'
                              '  fun n -> walk 0 n\nlet run n = n |> walk\n'})
        graph=self.graph()
        targets={n['id']:n['line'] for n in graph['nodes']}
        self.assertEqual(sorted((e['line'],targets[e['target']]) for e in graph['links']),[(3,2),(5,2),(6,1)])

    def test_generic_arguments(self):
        """Count value arguments across type commas, labels, defaults and comparisons."""
        self.flags=['--semantic','--infer','--incremental']
        source = ('fn pair<K,V>(x: Map<K, List<V>>, n: Int = 1) { return x; }\n'
                  'fn wrap(v) { return v; }\n'
                  'func emit(to x: Map<K,V>, _ n: Int) { return n; }\n'
                  'func emit(on x: Map<K,V>, _ n: Int) { return n; }\n'
                  'fn run(x) {\n'
                  ' pair(x); pair(x, 3); pair(x, 3, 4);\n'
                  ' wrap(make<K, Map<K,V>>(x));\n'
                  ' emit(on: make<K,V>(x), 1);\n'
                  ' wrap(a < b, c > (d)); wrap < x > (y);\n'
                  '}')
        self.step({'types.zzq':source})
        graph=self.graph()
        targets={n['id']:n['line'] for n in graph['nodes']}
        self.assertEqual(sorted((e['line'],e['column'],targets[e['target']]) for e in graph['links']),
                         [(6,2,1),(6,11,1),(7,2,2),(8,2,4)])
        self.step({'types.zzq':source.replace(' = 1','')})
        calls=self.graph()['links']
        self.assertEqual(sorted((e['line'],e['column']) for e in calls),[(6,11),(7,2),(8,2)])

    def test_shadow_bindings(self):
        """Type names and default values are not bindings. Local values expire at block exit."""
        self.flags=['--infer']
        self.step({'scope.zzq': 'fn pick(x) {return x;}\n'
                                'fn typed(x: pick) -> pick { return pick(x); }\n'
                                'fn fallback(x = pick) { return pick(x); }\n'
                                'fn callback(pick: Fn) { return pick(1); }\n'
                                'fn run() {\n'
                                ' pick(1);\n'
                                ' if (ready) { const pick = other; pick(2); fn nested(){pick(3);} }\n'
                                ' pick(4);\n'
                                ' let pick = other; pick(5);\n'
                                '}\n'
                                'fn peer() { pick(6); }\n'
                                'fn unpack((pick, value)) { pick(value); }'})
        self.assertEqual(sorted(e['line'] for e in self.graph()['links']),[2,3,6,8,11])

    def test_binding_group(self):
        """Require a complete let group before accepting colon lambdas."""
        self.flags=['--infer']
        self.step({'group.zzq': 'let\n  twice = x: x + x;\n  run = n: twice (twice n);\nin run',
                   'config.zzq': 'a = key: value;\nb = tag: value;',
                   'broken.zzq': 'let a = x: x; b = y: a y;'})
        graph=self.graph()
        self.assertEqual(sorted(n['name'] for n in graph['nodes']),['run','twice'])
        self.assertEqual(sorted(e['line'] for e in graph['links']),[3,3])

    def test_postfix(self):
        """A stack word can be used twice, but isolated colon entries are insufficient."""
        self.flags=['--infer']
        self.step({'math.zzq': ': twice dup + ;\n: four twice twice ;',
                   'loose.zzq': ': a x ;\n: b y ;',
                   'partial.zzq': ': a x ;\n: b a ;\n: c b',
                   'quote.zzq': ': a x ;\n: b "a" ;'})
        graph=self.graph()
        self.assertEqual(sorted(n['name'] for n in graph['nodes']),['four','twice'])
        self.assertEqual(sorted(e['column'] for e in graph['links']),[8,14])
        self.step({'math.zzq': ': first later ;\n: later first ;'})
        self.assertEqual([e['line'] for e in self.graph()['links']],[2])

    def test_module_children(self):
        """A child block is a call site. A nested explicit declaration gets its own body."""
        self.flags=['--infer']
        self.step({'shape.zzq': 'module cut(x=2) {}\n'
                                'module sheet() {\n'
                                '  difference() { cut(); cut(3); cut(1,2); }\n'
                                '  function area(x) = cut(x);\n'
                                '}\n'
                                'module hidden(cut) { cut(4); }'})
        graph=self.graph()
        names={n['id']:n['name'] for n in graph['nodes']}
        self.assertEqual(sorted(names.values()),['area','cut','hidden','sheet'])
        self.assertEqual(sorted((names[e['source']],names[e['target']]) for e in graph['links']),
                         [('area','cut'),('sheet','cut'),('sheet','cut')])

    def test_rule_version(self):
        """Reject a stale infer header before any unchanged records can be reused."""
        self.flags=['--infer','--semantic','--incremental','--segmented']
        self.step({'types.zzq':'fn pair(x: Map<T,V>) {} fn run(){ pair(x); }'})
        self.step({'types.zzq':'fn pair(x: Map<T,V>, y: Int) {} fn run(){ pair(x); }'})
        self.assertEqual(self.graph()['links'],[])
        index=self.snapshot/'facts.cti'
        data=index.read_bytes()
        self.assertEqual(data[4:10], INDEX)
        self.assertTrue(data[10] & 4)
        index.write_bytes(data.replace(INDEX, b'CTIDX0', 1))
        result=subprocess.run([stream.BINARY,'update',self.snapshot,self.root/'old'],
                              input=b''.join(frames({})),capture_output=True,timeout=30)
        self.assertEqual(result.returncode,1)
        self.assertIn(b'index version changed',result.stderr)

    def test_folder(self):
        """Directory discovery skips binary assets, links, hidden files and oversized blobs."""
        src=self.root/'src'
        src.mkdir()
        body=b'fn run(){ run(); }'
        (src/'demo.zzq').write_bytes(body)
        (src/'.hidden').write_bytes(body)
        (src/'other.bin').symlink_to(src/'demo.zzq')
        (src/'key.pem').write_bytes(body)
        for i,tail in enumerate((b'\x00',b'\x01',b'\xff')):
            (src/f'data{i}.bin').write_bytes(body+tail)
        with (src/'huge.raw').open('wb') as f:
            f.truncate(16*1024*1024+1)
        invoke(stream.BINARY,'build',src,self.root/'default',fail=True)
        stats=invoke(stream.BINARY,'build',src,self.root/'out','--infer')
        self.assertEqual(stats['providers'],{'native-inferred':{'files':1,'errors':0}})
        self.assertEqual(stats['edges'],1)
        for i,k in enumerate(('bad.xx','../bad.xx','/bad.xx','a//bad.xx')):
            text=body.decode()+('\x01' if i==0 else '')
            invoke(stream.BINARY,'stream',self.root/f'bad{i}','--infer',data=b''.join(frames({k:text})),fail=True)

    def test_empty(self):
        """A file with no recognizable structure adds no synthetic graph module."""
        self.flags=['--semantic','--infer']
        self.step({'item.unknown':'Nothing to infer here.'})
        self.assertEqual(self.graph()['nodes'],[])
        self.step({'item.unknown':'fn f(){f();}'})
        self.step({'item.unknown':''})
        self.assertEqual(self.graph()['nodes'],[])


if __name__=='__main__':
    stream.BINARY=sys.argv[1]
    unittest.main(argv=sys.argv[:1])
