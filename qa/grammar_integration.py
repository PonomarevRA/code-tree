"""Checks for grammar-guided inference and generator provenance, without generators."""
from pathlib import Path
import sys
import tempfile
import unittest
from stream import frames, invoke

ANTLR = """grammar Flow;
program: routine+ EOF;
routine: 'forge' ID 'within' call* 'sealed';
call: 'beam' ID ';';
ID: [a-z]+;
WS: [ \\t\\n]+ -> skip;
"""
BISON = """%token KEY "forge" OPEN "within" CLOSE "sealed" CALL "beam" ID
%%
routine: KEY ID OPEN calls CLOSE ;
calls: | calls call ;
call: CALL ID ';' ;
%%
"""
SAMPLE = """forge main within beam target; sealed
forge target within sealed"""
FLAGS = ('--semantic','--incremental','--segmented')
PARSER = """# Generated from Calc.g4 by ANTLR 4.13.2
class CalcParser:
    class ItemContext:
        def item(self):
            pass
    def item(self):
        pass
"""
G4 = "grammar Calc; item: ID; ID: [a-z]+;"


def links(graph):
    """Keep the source kind and line to distinguish context accessors."""
    nodes = {n['id']:n for n in graph['nodes']}
    return [(nodes[e['source']]['kind'],nodes[e['source']]['line'],nodes[e['target']]['name'])
            for e in graph['links'] if e['relation']=='generated_from']


class Integration(unittest.TestCase):
    def setUp(self):
        """Keep grammars outside the stream unless the case calls for a grammar node."""
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.g4 = self.root/'Flow.g4'
        self.y = self.root/'Flow.y'
        self.g4.write_text(ANTLR)
        self.y.write_text(BISON)
        self.config = ('--grammar','.nova='+str(self.g4))

    def build(self, name, files, *extra):
        """Send full files in the supplied order, then verify before reading."""
        dest = self.root/name
        invoke(CLI,'stream',dest,*FLAGS,*extra,data=b''.join(frames(files)))
        invoke(CLI,'verify',dest)
        return invoke(CLI,'export',dest)

    def test_guided(self):
        """Two different grammar dialects yield identical declaration and call evidence."""
        self.assertEqual(invoke(CLI,'grammar-rules',self.g4),invoke(CLI,'grammar-rules',self.y))
        source = {'main.nova': SAMPLE+'\n// forge ghost within sealed\n"forge fake within sealed"'}
        basic = self.build('basic',source,'--infer')
        self.assertFalse(basic['links'])
        graph = self.build('guided',source,*self.config)
        self.assertEqual([(n['name'],n['signature']) for n in graph['nodes'] if n['kind']=='function'],
                         [('main','main(0) [grammar:routine]'),('target','target(0) [grammar:routine]')])
        self.assertEqual([(e['source'],e['target']) for e in graph['links']],
                         [('main.nova:1:7','main.nova:2:7')])
        self.assertEqual(graph,self.build('other',source,'--grammar','.nova='+str(self.y)))

    def test_registry(self):
        """Updates match the learned profile, independent of origin filename."""
        files={'a.nova':SAMPLE}
        self.build('a.cta',files,'--archive',*self.config)
        path=self.root/'a.cta'
        before=path.read_bytes()
        delta={'a.nova':SAMPLE.replace('target','next')}
        for config in [(),('--grammar','.nova='+str(self.g4))]:
            self.g4.write_text(ANTLR.replace('forge','different'))
            invoke(CLI,'archive-update',path,*config,data=b''.join(frames(delta)),fail=True)
            self.assertEqual(path.read_bytes(),before)
        invoke(CLI,'archive-update',path,'--grammar','.nova='+str(self.y),data=b''.join(frames(delta)))
        self.assertEqual(invoke(CLI,'export',path),self.build('fresh',delta,'--grammar','.nova='+str(self.y)))

    def test_body_alias(self):
        """A separately named block may supply delimiters and parameter arity."""
        self.g4.write_text("""grammar Flow;
            routine: MAKE ID '(' ID ')' block;
            block: 'within' invoke* 'sealed';
            invoke: ID '(' ID ')' ';';
            MAKE: 'forge';
            ID: [a-z]+;""")
        files={'main.nova':'forge main(x) within target(x); sealed\nforge target(x) within sealed'}
        graph=self.build('body',files,*self.config)
        self.assertEqual([e['target'] for e in graph['links']],['main.nova:2:7'])
        self.g4.write_text(self.g4.read_text().replace("invoke* 'sealed'", "invoke* 'sealed' | block"))
        invoke(CLI,'grammar-rules',self.g4,fail=True)

    def test_guard(self):
        """Aliases inside target actions and comments cannot teach new keywords."""
        self.g4.write_text("""grammar Demo;
        // pretend: 'forge' ID '{' '}' ;
        demo: ID { emit("not a production"); } ;
        ID: [a-z]+;
        """)
        invoke(CLI,'grammar-rules',self.g4,fail=True)
        for suffix in ['.cpp','.org','.y']:
            invoke(CLI,'stream',self.root/'bad','--grammar',suffix+'='+str(self.y),data=b''.join(frames({})),fail=True)
            self.assertFalse((self.root/'bad').exists())

    def test_antlr(self):
        """A generated method binds to a production, never the context accessor."""
        files={'gen/CalcParser.py':PARSER,'Calc.g4':G4}
        graph=self.build('a',files)
        self.assertCountEqual(links(graph),[('method',6,'item'),('module',1,'Calc')])
        self.assertEqual(graph,self.build('b',dict(reversed(files.items())),'--jobs','3'))
        fake=PARSER.replace('# Generated from','x = 1\n# Generated from')
        self.assertFalse(links(self.build('fake',files|{'gen/CalcParser.py':fake})))

    def test_bison(self):
        """Require a source directive and a Bison banner. No per-rule methods exist."""
        intro='/* A Bison parser, made by GNU Bison 2.3.  */\n'
        source='#line 3 "Flow.y"\nint yyparse(void){return 0;}\n'
        files={'Flow.y':BISON,'P.cpp':intro+source}
        self.assertEqual(links(self.build('good',files)),[('module',1,'Flow.y')])
        self.assertEqual(links(self.build('plain',files|{'P.cpp':source})),[])

    def test_incremental(self):
        """Adding, moving, renaming and removing a production invalidates cached callers."""
        files={'gen/CalcParser.py':PARSER}
        self.build('0',files)
        edits=[{'one/Calc.g4':G4},{'two/Calc.g4':G4},{'gen/Calc.g4':G4},
               {'gen/Calc.g4':G4.replace('item','foo')},{'gen/Calc.g4':None,'two/Calc.g4':None},
               {'gen/CalcParser.py':PARSER.replace('        pass','        return 0')},
               {'one/Calc.g4':None}]
        for i,(edit,count) in enumerate(zip(edits,[2,0,2,1,2,2,0])):
            files={k:v for k,v in (files|edit).items() if v is not None}
            dest=self.root/str(i+1)
            invoke(CLI,'update',self.root/str(i),dest,data=b''.join(frames(edit)))
            graph=invoke(CLI,'export',dest)
            self.assertEqual(len(links(graph)),count,edit)
            self.assertEqual(graph,self.build('fresh'+str(i),files),edit)


if __name__=='__main__':
    CLI=sys.argv.pop(1)
    unittest.main()
