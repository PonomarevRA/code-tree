"""Compare optional mmap and fact-block updates with independent complete builds."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from stream import frames, invoke


class Kernel(unittest.TestCase):
    def setUp(self):
        """Isolate every snapshot and always use fresh destinations."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.files = {}
        self.serial = 0

    def start(self, files, *options):
        """Build a canonical base and keep the input only on the QA side."""
        self.options = ('--incremental', *options)
        self.files = files.copy()
        self.current = self.root/'base'
        invoke(CLI,'stream',self.current,*self.options,data=b''.join(frames(self.files)))

    def edit(self, changes):
        """All binary artifacts must match the output of an independent rebuild."""
        self.serial += 1
        out = self.root/f'edit{self.serial}'
        ref = self.root/f'cold{self.serial}'
        result = invoke(CLI,'update',self.current,out,data=b''.join(frames(changes)))
        invoke(CLI,'verify',out)
        for key,value in changes.items():
            if value is None:
                del self.files[key]
            else:
                self.files[key] = value
        invoke(CLI,'stream',ref,*self.options,data=b''.join(frames(self.files)))
        for item in ref.iterdir():
            self.assertTrue((out/item.name).read_bytes()==item.read_bytes(),(item.name,self.serial))
        self.current = out
        return result

    def test_many_pages(self):
        """Cover aligned graph sections, 64-file fact boundaries and duplicate names."""
        files = {f'lib/{n:04}.ts':f'export function same() {{ return {n}; }}\n' for n in range(2049)}
        files.update({f'app/{n:04}.java':f'class A{n} {{ int f() {{ return {n}; }} }}' for n in range(256)})
        self.start(files,'--semantic')
        rows = invoke(CLI,'symbol',self.current,'same','--limit','3')
        self.assertEqual([n['file'] for n in rows['rows']],sorted(p for p in files if p.endswith('.ts'))[:3])
        self.assertTrue(rows['truncated'])
        all_rows = invoke(CLI,'symbol',self.current,'same','--limit','3000')
        self.assertEqual(len(all_rows['rows']),2049)
        self.assertFalse(all_rows['truncated'])
        self.assertFalse(invoke(CLI,'symbol',self.current,'Same')['rows'])
        name = 'lib/0063.ts'
        result = self.edit({name:files[name].replace('63','64')})
        self.assertTrue(result['fastUpdate'])
        self.assertEqual((result['decodedFiles'],result['reusedRecords']),(1,len(files)-1))
        self.assertEqual(result['rebound'],0)
        self.assertEqual(self.edit({name:self.files[name]})['decodedFiles'],0)
        self.edit({'lib/0000.ts':None,'app/0000.java':None,'00.js':'function go() {}'})

    def test_change_target(self):
        """Changing references without changing exported symbols must refresh reverse edges."""
        self.start({'src/api.ts':'export function go(){return 1;} export function to(){return 2;}',
                    'src/run.ts':"import {go,to} from './api'; export function run(){return go();}",
                    'X.java':'class X { int x; int foo(){ return x; } }',
                    'a.c':'int a(){return 1;}', 'x.h':'int x(){return 2;}',
                    'Demo.cs':'class Demo { int F(){return 9;} }',
                    'g.py':'def test(): return 1'},'--semantic','--docs')
        result = self.edit({'src/run.ts':self.files['src/run.ts'].replace('go()','to()')})
        self.assertFalse(result['fastUpdate'])
        self.assertTrue(result['selective'])
        self.assertEqual((result['rebound'],result['decodedFiles'],result['summaryFiles']),(1,1,1))
        self.edit({'X.java':'class X { int x; int foo(){ x=42; return x; } }'})
        res = self.edit({'src/api.ts':'export function none(){return 1;}'})
        self.assertEqual(res['decodedFiles'],len(self.files))
        self.assertFalse(invoke(CLI,'symbol',self.current,'to')['rows'])
        self.edit({'src/api.ts':None,'g.py':'# Test\ndef test(): return 9'})

    def test_sparse_retarget(self):
        """Two callers cross file and block boundaries without visiting unrelated exports."""
        files = {f'm/{n:04}.cs':f'class A{n} {{ int F() {{return {n};}} }}' for n in range(2050)}
        files['lib.cs'] = 'public static class Api { public static int Left(){return 0;} public static int Next(){return 1;} }'
        files['a.cs'] = 'class A { int Run(){return Api.Left();} }'
        files['z.cs'] = 'class Z { int Run(){return Api.Next();} }'
        self.start(files,'--semantic')
        changed = {'a.cs':files['a.cs'].replace('Left','Next'),'z.cs':files['z.cs'].replace('Next','Left')}
        result = self.edit(changed)
        self.assertTrue(result['selective'] and result['patched'])
        self.assertEqual((result['decodedFiles'],result['summaryFiles'],result['rebound']),(2,1,2))
        self.assertEqual((result['callBlocks'],result['nodeBlocks'],result['reverseBlocks']),(1,0,1))
        # Inserting a new site cannot keep the original call directory.
        more = self.edit({'a.cs':changed['a.cs'].replace('return','Api.Left(); return')})
        self.assertTrue(more['selective'])
        self.assertFalse(more['patched'])
        self.assertEqual(more['summaryFiles'],1)
        missing = self.edit({'a.cs':files['a.cs'].replace('Left','Gone')})
        self.assertEqual(missing['snapshot']['unresolved'],1)
        self.assertEqual(missing['summaryFiles'],0)

    def test_bulk_fallback(self):
        """Large edit batches keep the ordinary streamed binding path."""
        text = 'def left(): pass\ndef next(): pass\ndef run(): return left()\n'
        self.start({f'a{i}.py':text for i in range(257)})
        result = self.edit({path:text.replace('return left','return next') for path in self.files})
        self.assertFalse(result['selective'])
        self.assertEqual(result['rebound'],257)

    def test_extension_and_ambiguity(self):
        """Instance lookup keeps unrelated extension owners and ambiguous overloads."""
        caller = 'class App { int Run(Box box) { return box.Left(); } }'
        ext = 'public static class Helpers { public static int Next(this Box x){return 1;} }'
        self.start({'app.cs':caller,'box.cs':'public class Box { public int Left(){return 0;} }',
                    'empty.cs':'','ext.cs':ext,'z.cs':'public static class Other { public static int Next(){return 2;} }'})
        changed = caller.replace('Left','Next')
        result = self.edit({'app.cs':changed})
        self.assertTrue(result['patched'])
        self.assertEqual(result['snapshot']['edges'],1)
        self.edit({'also.cs':ext.replace('Helpers','More')})
        self.edit({'app.cs':caller})
        ambiguous = self.edit({'app.cs':changed})
        self.assertTrue(ambiguous['selective'])
        self.assertEqual(ambiguous['snapshot']['unresolved'],1)

    def test_contextual_receiver(self):
        """A field on another file supplies the receiver, even after a name-only edit."""
        caller = 'class App { int Run(Holder h) { return h.Value.Left(); } }'
        self.start({'app.cs':caller,'a.cs':'class Holder { public Box Value; }',
                    'box.cs':'class Box { public int Left(){return 0;} public int Next(){return 1;} }'})
        result = self.edit({'app.cs':caller.replace('Left','Next')})
        self.assertTrue(result['patched'])
        self.assertEqual(result['summaryFiles'],2)
        self.assertEqual(result['snapshot']['edges'],1)

    def test_c_retarget(self):
        """External C function keys go through the mapped posting list."""
        caller = 'int run(){return left();}'
        self.start({'app.c':caller,'a.c':'int left(){return 0;}','b.c':'int next(){return 1;}'})
        result = self.edit({'app.c':caller.replace('left','next')})
        self.assertTrue(result['patched'])
        self.assertEqual(result['summaryFiles'],1)

    def test_shifted_retarget(self):
        """Relocate both a caller and the target whose incoming degree changes."""
        files = {f'p{i}.c': f'int fn{i}(){{return 1;}}' for i in range(2100)}
        files['app.c'] = 'int run(){return fn0();}'
        self.start(files,'--semantic')
        before = invoke(CLI,'stable',self.current,'app.c:1:5')['stableId']
        payload = (self.current/'bindings.ctb').read_bytes()
        self.assertEqual(payload[:8], b'CTBIND02')
        # Each C function exports both a file and an external binding.
        self.assertEqual(int.from_bytes(payload[8:12], 'little'), 4202)
        self.assertLess(len(payload), 24+4202*6)
        result = self.edit({'app.c':'\nint run(){return fn1();}', 'p1.c':'\n'+files['p1.c']})
        self.assertTrue(result['selective'] and result['patched'])
        self.assertGreater(result['nodeBlocks'],0)
        self.assertGreater(result['locationBlocks'],0)
        self.assertEqual(before,invoke(CLI,'stable',self.current,'app.c:2:5')['stableId'])

    def test_foreign_type(self):
        """A third-file type prevents the weak SDK conversion to another type."""
        source = 'class App { int Run(External x) { return Api.Left(x); } }'
        self.start({'a.cs':source,'b.cs':'class External {}',
                    'lib.cs':'public class Api { public static int Left(External x){return 0;} public static int Next(Other x){return 1;} }'})
        result = self.edit({'a.cs':source.replace('Left','Next')})
        self.assertTrue(result['selective'])
        self.assertEqual(result['summaryFiles'],2)
        self.assertEqual(result['snapshot']['unresolved'],1)

    def test_python_identity(self):
        """Stable keys survive moves within a file, provider insertion and new ordinals."""
        source = 'from lib import left, next\ndef run(): return left()\n'
        self.start({'z.py':source,'lib.py':'def left(): return 0\ndef next(): return 1\n'})
        key = invoke(CLI,'stable',self.current,'z.py:2:5')['stableId']
        self.assertRegex(key,'^[a-f0-9]{32}$')
        edited = source.replace('return left','return next')
        result = self.edit({'z.py':edited})
        self.assertTrue(result['patched'])
        self.assertEqual(result['summaryFiles'],1)
        self.edit({'b.py':'def extra(): pass','z.py':'\n'+edited})
        self.assertEqual(key,invoke(CLI,'stable',self.current,'z.py:3:5')['stableId'])
        self.edit({'z.py':'\n'+source})
        self.edit({'lib.py':None})
        self.assertEqual(self.edit({'z.py':edited})['snapshot']['unresolved'],1)

    def test_mixed_bindings(self):
        """Reject companions borrowed from an unrelated snapshot before publishing."""
        self.start({'a.py':'def f(): pass'})
        old = (self.current/'bindings.ctb').read_bytes()
        self.edit({'b.py':'def g(): pass'})
        (self.current/'bindings.ctb').write_bytes(old)
        invoke(CLI,'update',self.current,self.root/'bad',data=b''.join(frames({})),fail=True)
        self.assertFalse((self.root/'bad').exists())

    def test_context(self):
        """A change to a compiler option cannot reuse the old effective context."""
        self.start({'CMakeLists.txt':'add_compile_definitions(A)\n',
                    'x.c':'#ifdef A\nint foo(){return 1;}\n#else\nint bar(){return 2;}\n#endif\n',
                    'b.c':'int b(){return 7;}'},'--semantic')
        self.edit({'x.c':self.files['x.c'].replace('1','2')})
        invoke(CLI,'update',self.current,self.root/'bad',
               data=b''.join(frames({'CMakeLists.txt':None})),fail=True)
        self.assertFalse((self.root/'bad').exists())
        self.edit({'CMakeLists.txt':None,'x.c':self.files['x.c'],'b.c':self.files['b.c']})
        self.assertTrue(invoke(CLI,'symbol',self.current,'bar')['rows'])

    def test_retired_symbols(self):
        """A direct symbol lookup must check the marker before trusting any page."""
        self.start({'app.py': 'def query(): pass'})
        path = self.current / 'symbols.cts'
        original = path.read_bytes()
        self.assertEqual(original[:8], b'CTSYMB04')
        for marker in (b'CTSYMB03', b'CTSYMB06'):
            with self.subTest(marker=marker):
                payload = marker + original[8:]
                path.write_bytes(payload)
                lookup = subprocess.run([CLI, 'symbol', self.current, 'query'],
                                        capture_output=True, timeout=15)
                self.assertEqual(lookup.returncode, 1)
                self.assertIn(b'rebuild', lookup.stderr)
                invoke(CLI, 'changed-files', self.current, self.current, fail=True)
                invoke(CLI, 'update', self.current, self.root/'bad', data=b''.join(frames({})), fail=True)
                self.assertFalse((self.root/'bad').exists())
                self.assertEqual(path.read_bytes(), payload)
        path.write_bytes(original)
        self.assertTrue(invoke(CLI, 'symbol', self.current, 'query')['rows'])

    def test_page_integrity(self):
        """Reject corruption inside the page used by a symbol query."""
        self.start({'src.ts':'function a() { return 1; }'})
        item = self.current/'symbols.cts'
        raw = bytearray(item.read_bytes())
        # Format marker, CTG header, companion checks, directory and first page check.
        raw[8+36+16+16+8] ^= 1
        item.write_bytes(raw)
        invoke(CLI,'symbol',self.current,'a',fail=True)
        invoke(CLI,'update',self.current,self.root/'bad',data=b''.join(frames({})),fail=True)

    def test_companions(self):
        """Reject mismatched or damaged companions even on a no-op transaction."""
        self.start({'foo.py':'# Description\ndef f(): pass'},'--docs')
        for file in ('symbols.cts','bindings.ctb','docs.ndjson','facts.cti'):
            path = self.current/file
            original = path.read_bytes()
            path.write_bytes(original[:-1]+bytes([original[-1]^1]))
            invoke(CLI,'update',self.current,self.root/'bad',data=b''.join(frames({})),fail=True)
            self.assertFalse((self.root/'bad').exists())
            path.write_bytes(original)
        self.edit({'foo.py':'def f(): pass'})
        self.edit({})

    def test_automatic_live(self):
        """Combine token reuse, documentation, inference and persistent pages in a live process."""
        src = self.root/'src'
        src.mkdir()
        path = src/'a.ts'
        body = '/// Count.\nfunction a(){return 1;}\nfunction b(){return a();}'
        path.write_text(body)
        (src/'other.abc').write_text('fn run(){ run(); }')
        args = ['--auto','--docs','--infer','--incremental']
        with subprocess.Popen([LOCAL,src,self.root/'initial',*args,'--session'],
                              stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True) as child:
            try:
                json.loads(child.stdout.readline())
                for i,updated in enumerate((body.replace('1','2'),body.replace('Count','Total'),body.replace('a();','b();'))):
                    path.write_text(updated)
                    target = self.root/str(i)
                    print('refresh',target,file=child.stdin,flush=True)
                    record = json.loads(child.stdout.readline())
                    self.assertEqual(record['decodedFiles'],1)
                    if not i:
                        self.assertGreater(record['tokensReused'],0)
                        self.assertTrue(record['fastUpdate'])
                    ref = self.root/f'clean{i}'
                    invoke(LOCAL,src,ref,*args)
                    for artifact in ref.iterdir():
                        self.assertEqual(artifact.read_bytes(),(target/artifact.name).read_bytes(),artifact.name)
            finally:
                child.communicate('quit\n',timeout=15)
            self.assertEqual(child.returncode,0)


if __name__=='__main__':
    CLI,LOCAL = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
