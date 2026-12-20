"""Black-box contracts for user parsers, native extensions and isolated profiles."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from stream import frames, invoke

GO = 'package p\ntype parser struct{}\nfunc (p *parser) parseExpr() { helper() }\nfunc helper() {}\n'
PEG = "start: one two\none: 'two' # two\ntwo: one { action(one) }\n"
FLAGS = ('--incremental', '--segmented', '--semantic', '--probabilistic')


def artifacts(root):
    """Return all published bytes in a directory for exact cold/update comparison."""
    return {p.name: p.read_bytes() for p in root.iterdir()}


class Languages(unittest.TestCase):
    def setUp(self):
        """Keep all plugin invocations in independent publication directories."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.base = self.root/'base'
        self.next = self.root/'next'

    def build(self, target, files, *args):
        """Feed user filenames alongside ordinary CTSTREAM1 inputs."""
        return invoke(CLI, 'stream', target, *args, data=b''.join(frames(files)))

    def test_ownership(self):
        """Claimed and deliberately empty inputs bypass inference and profiling."""
        other = 'fn leaf(){} fn run(){ leaf(); }'
        self.build(self.base, {'a.gram':PEG, 'empty.gram':'# '+other, 'b.zzq':other}, *FLAGS, *PLUGINS)
        graph = invoke(CLI, 'export', self.base)
        providers = graph['metadata']['providers']
        self.assertEqual(providers['user-peg'], {'files':2, 'errors':0})
        self.assertEqual(providers['native-inferred']['files'], 1)
        self.assertEqual(graph['metadata']['inference'], {'recognized':1,'abstained':0,'rejected':0})
        profiles = invoke(CLI, 'profile', self.base)['profiles']
        self.assertEqual([p['language'] for p in profiles], ['zzq'])
        self.assertFalse(any(n['file']=='empty.gram' for n in graph['nodes']))
        self.assertTrue(all(n['provider']=='user-peg' for n in graph['nodes'] if n['file']=='a.gram'))
        self.assertEqual([e['name'] for e in graph['links'] if e['source'].startswith('a.gram:')],
                         ['one','two','one'])

    def test_cross_file(self):
        """Rebind a caller in an untouched file, including deletions and ambiguity."""
        for args in (('--index',), FLAGS):
            with self.subTest(args=args):
                root=self.root/args[0]
                files={'a.gram':'a: leaf', 'b.gram':'leaf: NAME'}
                self.build(root,files,*args,*PEG_PLUGIN)
                self.assertEqual(len(invoke(CLI,'export',root)['links']),1)
                for i,delta in enumerate([{'c.gram':'leaf: NUMBER'}, {'b.gram':None},
                                          {'c.gram':'other: NAME'}, {'c.gram':'leaf: STRING'}]):
                    for key,value in delta.items():
                        if value is None:
                            del files[key]
                        else:
                            files[key]=value
                    new=self.root/(args[0]+str(i))
                    cold=self.root/(args[0]+'fresh'+str(i))
                    invoke(CLI,'update',root,new,*PEG_PLUGIN,data=b''.join(frames(delta)))
                    self.build(cold,files,*args,*PEG_PLUGIN)
                    self.assertEqual(artifacts(new),artifacts(cold))
                    self.assertEqual(len(invoke(CLI,'export',new)['links']),i%2)
                    root=new

    def test_additive(self):
        """Every native declaration and call survives adding a Go extension."""
        inputs={'parser.go':GO,'app.py':'def parseExpr(): pass\n'}
        self.build(self.base,inputs,*FLAGS,'--structure')
        self.build(self.next,inputs,*FLAGS,'--structure',*PLUGINS,'--jobs','3')
        original,extended=(invoke(CLI,'export',d) for d in (self.base,self.next))
        for key in ('nodes','links'):
            for item in original[key]:
                self.assertIn(item,extended[key])
        additions=[e for e in extended['links'] if e['relation']=='user-go-rules:parses']
        self.assertEqual([e['name'] for e in additions],['Expr'])
        self.assertEqual(len(extended['nodes']),len(original['nodes'])+1)
        delta={'parser.go':GO.replace('Expr','Statement')}
        invoke(CLI,'update',self.next,self.root/'updated',*REVERSED,data=b''.join(frames(delta)))
        self.build(self.root/'cold',inputs|delta,*FLAGS,'--structure',*PLUGINS)
        self.assertEqual(artifacts(self.root/'updated'),artifacts(self.root/'cold'))
        self.assertEqual(invoke(CLI,'changed-files',self.next,self.root/'updated'),{'files':['parser.go']})

    def test_atomicity(self):
        """Missing or duplicate registration and a partial parse leave no destination."""
        source=b''.join(frames({'a.gram':PEG}))
        self.build(self.base,{'a.gram':PEG},*FLAGS,*PEG_PLUGIN)
        before=artifacts(self.base)
        for args in [(),PLUGINS,PEG_PLUGIN*2,('--plugin',self.root/'missing')]:
            invoke(CLI,'update',self.base,self.next,*args,data=source,fail=True)
            self.assertFalse(self.next.exists())
        bad=b''.join(frames({'a.gram':"start: one\none: 'unfinished"}))
        invoke(CLI,'update',self.base,self.next,*PEG_PLUGIN,data=bad,fail=True)
        self.assertFalse(self.next.exists())
        self.assertEqual(artifacts(self.base),before)
        self.build(self.next,{'a.gram':PEG},*FLAGS)
        invoke(CLI,'update',self.next,self.root/'mixed',*PEG_PLUGIN,data=source,fail=True)

    def test_directory(self):
        """Registration works without --infer. The extension is not ambient."""
        src=self.root/'src'
        src.mkdir()
        (src/'a.gram').write_bytes(PEG.encode('utf-16'))
        (src/'a.unknown').write_text('fn ignored(){}')
        invoke(CLI,'build',src,self.base,*PEG_PLUGIN,'--index')
        self.build(self.next,{'a.gram':PEG},'--index',*PEG_PLUGIN)
        self.assertEqual(artifacts(self.base),artifacts(self.next))
        invoke(CLI,'build',src,self.root/'none',fail=True)

    def test_archive(self):
        """Readers never load plugins. Writers must supply exactly the right registry."""
        files={'a.gram':PEG,'x.go':GO}
        self.build(self.base,files,*FLAGS,'--archive',*PLUGINS)
        before=self.base.read_bytes()
        delta={'a.gram':'entry: one\none: NUMBER'}
        data=b''.join(frames(delta))
        invoke(CLI,'archive-update',self.base,data=data,fail=True)
        self.assertEqual(self.base.read_bytes(),before)
        invoke(CLI,'archive-update',self.base,*REVERSED,data=data)
        invoke(CLI,'verify',self.base)
        self.build(self.next,files|delta,*FLAGS,*PLUGINS)
        self.assertEqual(invoke(CLI,'export',self.base),invoke(CLI,'export',self.next))

    def test_embedder(self):
        """Exercise the C callbacks from a separately linked host."""
        subprocess.run([EMBEDDER,self.base,self.next,self.root/'add',self.root/'repeat'],
                       check=True,timeout=20)
        self.assertEqual(artifacts(self.root/'add'),artifacts(self.root/'repeat'))

    def test_local(self):
        """A live preview and refresh use the same registered language as a cold build."""
        src=self.root/'src'
        src.mkdir()
        path=src/'x.gram'
        path.write_text(PEG)
        (src/'parser.go').write_text(GO)
        with subprocess.Popen([LOCAL,src,self.base,'--session',*PLUGINS,'--infer','--incremental'],
                              stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True) as child:
            json.loads(child.stdout.readline())
            path.write_text("newrule: NAME")
            out,_=child.communicate(f'inspect x.gram\ninspect parser.go\nrefresh {self.next}\nquit\n',timeout=15)
            self.assertEqual(child.returncode,0)
            preview=json.loads(out.splitlines()[0])
            self.assertEqual(preview['provider'],'user-peg')
            self.assertEqual(preview['declarations'][0]['name'],'newrule')
            declarations=json.loads(out.splitlines()[1])['declarations']
            self.assertIn(('Expr','extension:production'),[(n['name'],n['kind']) for n in declarations])
        invoke(LOCAL,src,self.root/'cold',*PLUGINS,'--infer','--incremental')
        self.assertEqual(artifacts(self.next),artifacts(self.root/'cold'))


if __name__ == '__main__':
    CLI, directory, EMBEDDER, *rest = sys.argv[1:]
    LOCAL = rest[0] if rest else None
    PEG_PLUGIN=('--plugin',Path(directory)/'peg.so')
    GO_PLUGIN=('--plugin',Path(directory)/'go_rules.so')
    PLUGINS=PEG_PLUGIN+GO_PLUGIN
    REVERSED=GO_PLUGIN+PEG_PLUGIN
    names = ['Languages.test_local'] if LOCAL else [
        'Languages.'+name for name in unittest.defaultTestLoader.getTestCaseNames(Languages)
        if name!='test_local']
    unittest.main(argv=[__file__,*names])
