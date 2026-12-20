"""Check in-process syntax updates against independent cold snapshots."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from cache_check import rows
from stream import invoke


class Local(unittest.TestCase):
    def setUp(self):
        """Use a new checkout and immutable output names for each case."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.src = self.root/'source'
        self.src.mkdir()
        self.base = self.root/'base'

    def put(self, name, body):
        """Write UTF-8 without newline translation."""
        path = self.src/name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(body.encode())
        return path

    def start(self, *args):
        """Keep one actual C++ process alive across edits."""
        self.child = subprocess.Popen([LOCAL,self.src,self.base,'--session',*args],
                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.addCleanup(self.finish)
        return json.loads(self.child.stdout.readline())

    def finish(self):
        """Propagate crashes, including sanitizer exits."""
        self.child.communicate('quit\n',timeout=15)
        self.assertEqual(self.child.returncode,0)

    def command(self, cmd):
        """Read one complete JSON response from the operating session."""
        self.child.stdin.write(cmd+'\n')
        self.child.stdin.flush()
        return json.loads(self.child.stdout.readline())

    def refresh(self, name, *flags):
        """Verify the cache and graph against a separate fresh process."""
        target = self.root/name
        result = self.command(f'refresh {target}')
        self.assertNotIn('error',result)
        cold = self.root/(name+'-cold')
        invoke(LOCAL,self.src,cold,*flags)
        invoke(NATIVE,'verify',target)
        for artifact in ('graph.ctg','facts.cti'):
            self.assertEqual((target/artifact).read_bytes(),(cold/artifact).read_bytes())
        return result

    def test_structure(self):
        """Preserve syntax and structural ownership across local refresh."""
        code = 'function run<T>(xs:T[]) { for(const x of xs){ if(x) use(y => y); } }'
        self.put('a.ts',code)
        options = ('--incremental','--structure')
        self.start(*options)
        self.put('a.ts',code.replace('if(x)','while(x)'))
        self.refresh('changed',*options)
        for artifact in ('symbols.cts','bindings.ctb'):
            self.assertEqual((self.root/'changed'/artifact).read_bytes(),
                             (self.root/'changed-cold'/artifact).read_bytes())
        tree = invoke(NATIVE,'tree',self.root/'changed','a.ts:1:10')
        self.assertIn((3,'lambda'),[(r['depth'], r['node']['name']) for r in tree['rows']])

    def test_structure_selection(self):
        """Retain a lambda when the branch and loop containing it are disabled."""
        code = 'function run<T>(xs:T[]) { for(const x of xs){ if(x) use(y => y); } }'
        self.put('a.ts',code)
        options = ('--incremental','--structure=lambdas')
        self.start(*options)
        self.put('a.ts',code.replace('if(x)','while(x)'))
        self.refresh('changed',*options)
        target = self.root/'changed'
        self.assertEqual(invoke(NATIVE,'stats',target)['structureBlocks'],8)
        tree = invoke(NATIVE,'tree',target,'a.ts:1:10')
        self.assertEqual([(r['depth'],r['node']['name']) for r in tree['rows']],[(0,'run'),(1,'lambda')])

    def test_sketch(self):
        """Use the C++ grammar on a sketch and keep device facts on live edits."""
        self.put('app.ino','void setup(){pinMode(3, OUTPUT);}\nvoid loop(){digitalWrite(3, 1);}')
        self.put('driver.pio','.program pins\nagain: jmp again\n')
        self.start('--incremental')
        self.put('app.ino','void setup(){pinMode(3, OUTPUT);}\nvoid loop(){digitalWrite(3, 0);}')
        self.refresh('edited','--incremental')
        for name in ('symbols.cts','bindings.ctb'):
            self.assertEqual((self.root/'edited'/name).read_bytes(),(self.root/'edited-cold'/name).read_bytes())
        graph=invoke(NATIVE,'export',self.root/'edited')
        self.assertTrue({'writes','configures','entrypoint','jumps_to'} <= {e['relation'] for e in graph['links']})

    def test_document_readers(self):
        """Native-only readers support inspect and dependency refresh in local mode."""
        from language_samples import ANT, ANTLR, BISON, LATEX
        for path, body in (ANT | ANTLR | BISON | LATEX).items():
            self.put(path, body)
        self.start()
        for path, name in [('build.xml','ant'), ('Lines.g4','antlr'), ('expr.y','bison'),
                           ('paper.tex','tex'), ('refs.bib','bibtex')]:
            result = self.command('inspect '+path)
            self.assertEqual(result['provider'], 'native-'+name)
            self.assertFalse(result['hasError'])
            self.assertTrue(result['declarations'])
        self.put('refs.bib', '@book{Changed, year={2000}}')
        self.refresh('edited')

    def test_extra_native(self):
        """Inspect native declarations and refresh their edges without a grammar."""
        from template_ir import TEMPLATES,LOW,SWIFT
        for path,text in (TEMPLATES|LOW|SWIFT).items():
            self.put(path,text)
        self.start()
        for path,lang in [('shop/templates/item.liquid','liquid'),('entry.ll','llvm'),
                          ('code.wat','wat'),('Example.il','cil'),('entry.s','assembly'),
                          ('Sources/App/Use.swift','swift'),('web/templates/page.j2','jinja')]:
            response=self.command('inspect '+path)
            self.assertEqual(response['provider'],'native-'+lang)
            self.assertFalse(response['hasError'])
            self.assertTrue(response['declarations'])
        self.put('shop/snippets/tile.liquid','{% capture x %}title{% endcapture %}')
        self.put('tools.ll','define i32 @newname(i32 %x) { ret i32 %x }')
        self.refresh('changed-native')

    def test_bodies(self):
        """Swap a concrete call without changing syntax shape. Compare all facts, including cache keys."""
        sources = {
            'A.java':'class A { void left(){} void next(){} void keep(){ left(); } void run(){ left(); } }',
            'B.ts':'class B { left(){} next(){} keep(){ this.left(); } run(){ this.left(); } }',
            'C.js':'function left(){} function next(){} function keep(){ left(); } function run(){ left(); }',
            'D.c':'void left(){} void next(){} void keep(){ left(); } void run(){ left(); }',
            'E.cpp':'void left(){} void next(){} void keep(){ left(); } void run(){ left(); }',
            'F.cs':'class F { void left(){} void next(){} void keep(){ left(); } void run(){ left(); } }'
        }
        for name,body in sources.items():
            self.put(name,body)
        self.start()
        for name,body in sources.items():
            with self.subTest(name=name):
                prefix,suffix = body.rsplit('left',1)
                self.put(name,prefix+'next'+suffix)
                record = self.refresh('edit-'+name)
                self.assertEqual((record['methodsAnalyzed'],record['methodsReused']),(1,3))
                if name in ('A.java','B.ts'):
                    self.assertEqual((record['typedAnalyzed'],record['typedReused']),(1,3))
                self.put(name,body.replace('keep','hold'))
                self.assertEqual(self.refresh('rename-'+name)['methodsReused'],0)

    def test_typed_offsets(self):
        """Rebuild shifted access chains while preserving other same-position methods."""
        body = ('class A {\r\n  n = 1;\r\n  f(){ /*😀*/ return this.n; }\r\n'
                '  g(){ return this.f(); }\r\n  h(){ return this.g(); }\r\n}\r\n')
        self.put('a.ts',body)
        self.start()
        self.put('a.ts',body.replace('this.n','this.n + this.n'))
        record = self.refresh('longer')
        self.assertEqual((record['methodsAnalyzed'],record['methodsReused']),(1,2))
        self.assertEqual(record['typedReused'],0)
        self.put('a.ts',body)
        self.refresh('shorter')

    def test_cache_control(self):
        """A control session can reuse syntax while recomputing every body."""
        body = 'function f(){ return 1; } function g(){ return f(); }'
        self.put('a.ts',body)
        self.start('--no-method-cache')
        self.put('a.ts',body.replace('1','2'))
        record = self.refresh('control')
        self.assertEqual((record['incremental'],record['methodsReused'],record['typedReused']),(1,0,0))

    def test_scope(self):
        """Recompute shifted sites, handle broken syntax, and rebind a reused external dependency."""
        self.put('ext.c','int callee(){ return 3; }')
        body = 'int f(){ return 1; }\nint g(){ return callee(); }\nint h(){ return callee(); }'
        self.put('app.c',body)
        self.start()
        self.put('app.c',body.replace('1','2'))
        self.assertEqual(self.refresh('number')['methodsReused'],2)
        self.put('ext.c','int other(){ return 3; }')
        self.refresh('external')
        self.put('app.c',body.replace('1','1\n'))
        self.assertEqual(self.refresh('shift')['methodsReused'],0)
        self.put('app.c',body.replace('1','('))
        self.assertEqual(self.refresh('syntax')['methodsReused'],0)

    def test_changes(self):
        """Detect in-place writes and atomic replacements without rereading the stable checkout."""
        import select
        self.put('a.ts','function f() { return 0; }')
        self.put('dir/b.ts','function g() {}')
        self.start()
        idle = self.refresh('idle')
        self.assertEqual((idle['walked'],idle['filesRead'],idle['bytesRead']),(False,0,0))
        self.child.stdin.write(f'watch {self.root}/event\n')
        self.child.stdin.flush()
        self.assertFalse(select.select([self.child.stdout],[],[],0.30)[0])
        self.put('a.ts','function f() { return 1; }')
        if not select.select([self.child.stdout],[],[],5)[0]:
            self.child.kill()
            self.fail('watch missed an edit')
        event = json.loads(self.child.stdout.readline())
        self.assertEqual((event['walked'],event['filesRead'],event['parsed']),(False,1,1))
        self.assertEqual(self.refresh('after')['filesRead'],0)
        self.child.stdin.write(f'watch {self.root}/cancelled\ninspect a.ts\n')
        self.child.stdin.flush()
        self.assertTrue(json.loads(self.child.stdout.readline())['cancelled'])
        self.assertEqual(json.loads(self.child.stdout.readline())['path'],'a.ts')
        self.assertFalse((self.root/'cancelled').exists())
        self.put('dir/tmp','function h() {}').replace(self.src/'dir/b.ts')
        replaced = self.refresh('replaced')
        self.assertEqual((replaced['walked'],replaced['filesRead']),(True,1))
        self.put('new/sub/c.ts','function c() {}')
        self.assertEqual(self.refresh('more')['filesRead'],1)
        (self.src/'dir/b.ts').unlink()
        deleted = self.refresh('less')
        self.assertEqual((deleted['deleted'],deleted['filesRead']),(1,0))
        forced = self.command(f'rescan {self.root}/forced')
        self.assertEqual((forced['walked'],forced['filesRead'],forced['parsed']),(True,2,0))

    def test_grammars(self):
        """Exercise every bundled grammar and preserve the fallback."""
        sources = {'a.ts':'type Token = number;', 'b.tsx':'const View = () => <div/>;',
                   'c.js':'class Widget {}', 'd.py':'def run(): pass',
                   'e.java':'class Worker {}', 'f.cs':'class Service {}',
                   'g.c':'enum Value {A};', 'h.cpp':'struct Shape { int x; };',
                   'i.go':'package demo\nfunc Run() {}'}
        for name,body in sources.items():
            self.put(name,body)
        record = self.start()
        self.assertEqual((record['full'],record['fallback'],record['syntaxErrors']),(8,1,0))
        for name in sources:
            reply = self.command('inspect '+name)
            if name=='i.go':
                self.assertIn('error',reply)
            else:
                self.assertTrue(reply['declarations'],name)
        graph = invoke(NATIVE,'export',self.base)
        ids = {n['id'] for n in graph['nodes']}
        self.assertEqual(len(ids),len(graph['nodes']))
        token, = [n for n in graph['nodes'] if n['name']=='Token']
        self.assertEqual(token['provider'],'tree-sitter')
        self.assertTrue(any(e['target']==token['id'] and e['relation']=='contains' for e in graph['links']))
        invoke(NATIVE,'update',self.base,self.root/'bad',data=b'CTSTREAM1\nEND\n',fail=True)
        self.assertFalse((self.root/'bad').exists())

    def test_edit(self):
        """A rename can have zero structural ranges and must still reach the graph."""
        self.put('a.ts','type Alpha = number;\n')
        self.start()
        self.put('a.ts','type Bravo = number;\n')
        r = self.command('inspect a.ts')
        self.assertEqual(r['editBytes'],[5,10,10])
        self.assertEqual(r['declarations'][0]['name'],'Bravo')
        self.assertEqual(self.refresh('new')['hits'],1)
        self.put('a.ts','type Bravo = { key: string };\n')
        self.assertEqual(self.refresh('more')['incremental'],1)
        self.assertEqual(self.refresh('same')['parsed'],0)
        self.assertEqual(invoke(NATIVE,'search',self.base,'Alpha')['rows'][0]['name'],'Alpha')

    def test_utf16(self):
        """Inspect decoded text in a live parser and edit it across byte orders."""
        source = '/*😀*/ type Alpha = string;'
        path = self.put('a.ts', '')
        path.write_bytes(source.encode('utf-16'))
        self.start()
        change = source.replace('Alpha', 'Beta')
        path.write_bytes(b'\xfe\xff' + change.encode('utf-16-be'))
        report = self.command('inspect a.ts')
        self.assertNotIn("error", report)
        self.assertEqual(report['declarations'][0]['column'], len('/*😀*/ type '.encode('utf-16-le'))//2+1)
        self.refresh('wide')
        self.assertEqual(invoke(NATIVE, 'search', self.root/'wide', 'Beta')['rows'][0]['name'], 'Beta')

    def test_utf8(self):
        """Exercise BOM, CRLF, shared prefixes within scalars and UTF-16 graph columns."""
        prefix = '/*😀*/ type '
        self.put('a.ts','\ufeff'+prefix+'Я = string;\r\n')
        self.start()
        self.put('a.ts',prefix+'Ю = number;\r\n')
        r = self.command('inspect a.ts')
        self.assertEqual(r['editBytes'][0],len(prefix.encode()))
        self.assertEqual(r['declarations'][0]['column'],len(prefix.encode('utf-16-le'))//2+1)
        self.refresh('unicode')
        self.put('a.ts','')
        self.assertEqual(self.refresh('empty')['incremental'],1)
        self.put('a.ts','type Back = string;')
        self.assertEqual(self.refresh('back')['incremental'],1)

    def test_context(self):
        """Deleting project settings must change conditional C facts before publication."""
        settings = self.put('CMakeLists.txt','add_compile_definitions(ON)\n')
        self.put('a.c','#ifdef ON\nenum Enabled {X};\n#else\nenum Disabled {Y};\n#endif\n')
        self.start()
        def names(folder):
            return {n['name'] for n in invoke(NATIVE,'export',folder)['nodes']}
        self.assertIn('Enabled',names(self.base))
        self.assertNotIn('Disabled',names(self.base))
        self.put('a.c',(self.src/'a.c').read_text().replace('{X}','{Z}'))
        self.assertEqual(self.refresh('config-preserved')['filesRead'],1)
        settings.unlink()
        self.assertEqual(self.refresh('off')['deleted'],1)
        self.assertIn('Disabled',names(self.root/'off'))
        self.assertNotIn('Enabled',names(self.root/'off'))

    def test_eviction_and_errors(self):
        """Recovery, renames and evictions cannot leak stale declarations."""
        for i in range(10):
            self.put(f'{i}.ts',f'type Item{i} = string;')
        stats = self.start()
        self.assertEqual((stats['cached'],stats['evictions']),(8,2))
        self.put('0.ts','type Bad = {')
        diagnostic = self.command('inspect 0.ts')
        self.assertTrue(diagnostic['hasError'])
        self.assertEqual(diagnostic['firstError']['line'],1)
        self.assertEqual(self.refresh('broken')['syntaxErrors'],1)
        (self.src/'0.ts').rename(self.src/'ok.ts')
        self.put('ok.ts','type Fine = number;')
        r = self.refresh('renamed')
        self.assertEqual((r['deleted'],r['syntaxErrors']),(1,0))

    def test_large_fallback(self):
        """Tree size policy changes only syntax additions and keeps native calls."""
        path = self.put('test.ts','function f(){ return g(); } function g(){ return 1; }')
        self.start('--max-tree-mib','1')
        self.put('test.ts',path.read_text()+'/*'+'x'*(1<<20)+'*/')
        stats = self.refresh('large','--max-tree-mib','1')
        self.assertEqual((stats['oversized'],stats['fallback'],stats['cached']),(1,1,0))
        graph = invoke(NATIVE,'export',self.root/'large')
        self.assertTrue(any(e['relation']=='calls' for e in graph['links']))
        self.put('test.ts','function g(){ return 2; }')
        self.assertEqual(self.refresh('tiny')['full'],1)

    def test_limits(self):
        """An explicit zero keeps parsing enabled without retaining source buffers."""
        self.put('x.py','def go(): pass')
        stats = self.start('--cache-mib','0')
        self.assertEqual((stats['cached'],stats['sourceBytes']),(0,0))
        self.put('x.py','def run(): pass')
        self.assertEqual(self.refresh('next')['full'],1)

    def test_formats(self):
        """Exercise all six additional grammars and compare warm and cold results."""
        from formats import SAMPLE,edges
        for name,text in SAMPLE.items():
            self.put(name,text)
        stats = self.start()
        self.assertEqual((stats['full'],stats['fallback'],stats['syntaxErrors']),(len(SAMPLE),0,0))
        for name in SAMPLE:
            reply = self.command('inspect '+name)
            self.assertFalse(reply['hasError'],name)
            self.assertTrue(reply['declarations'],name)
        self.put('values.yaml','image:\n  tag: version2\n')
        self.assertEqual(self.refresh('changed')['incremental'],1)
        graph = invoke(NATIVE,'export',self.root/'changed')
        self.assertIn(('demo.tag','reads','image.tag'),edges(graph))
        self.assertIn(('-[Worker run]','uses','fill(2)'),edges(graph))
        self.put('Worker.h','int x() {return 0;}')
        self.assertEqual(self.refresh('cpp')['full'],1)

    def test_inferred_session(self):
        """Refresh handles a guessed file changing language, then becoming binary."""
        path = self.put('app.zzq','fn go(){ go(); }')
        self.put('keep.py','def stay(): pass')
        stats = self.start('--infer')
        self.assertEqual(stats['snapshot']['inference']['recognized'],1)
        outline = self.command('inspect app.zzq')
        self.assertEqual(outline['provider'],'native-inferred')
        self.assertEqual(outline['declarations'][0]['name'],'go')
        self.put('app.zzq','Just text')
        changed = self.refresh('plain','--infer')
        self.assertEqual(changed['snapshot']['inference']['abstained'],1)
        path.write_bytes(b'fn go(){ go(); }\x01')
        self.assertIn('error',self.command('inspect app.zzq'))
        self.assertEqual(self.refresh('binary','--infer')['deleted'],1)
        self.put('app.zzq','def again(): return again()')
        self.assertEqual(self.refresh('back','--infer')['snapshot']['inference']['recognized'],1)

    def test_invalid(self):
        """Check failed publication, forbidden previews and recovery on the same session."""
        path = self.put('sub/x.ts','type A = string; // PRIVATE_MARKER')
        self.start()
        self.assertFalse(any(b'PRIVATE_MARKER' in row for row in rows(self.base)))
        self.assertIn('error',self.command('inspect ../outside.ts'))
        self.assertIn('error',self.command(f'refresh {self.base}'))
        path.write_bytes(b'\xff')
        self.assertIn('error',self.command(f'refresh {self.root}/failed'))
        self.assertFalse((self.root/'failed').exists())
        path.unlink()
        path.symlink_to(self.base/'facts.cti')
        self.assertIn('error',self.command('inspect sub/x.ts'))
        self.put('good.ts','type B = number;')
        self.assertEqual(self.refresh('recovered')['deleted'],1)


if __name__=='__main__':
    LOCAL,NATIVE = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
