"""Cross-language project edges and streamed configuration invalidation."""
from pathlib import Path
import sys
import tempfile
import unittest
from stream import frames, invoke


class Settings(unittest.TestCase):
    """Compare every committed delta against an independent, canonical build."""

    def setUp(self):
        """Keep all snapshots and project samples private to the test."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.base = None
        self.files = {}
        self.serial = 0

    def apply(self, change, fail=False):
        """Check source-free updates, including identical resubmitted files."""
        self.serial += 1
        dest = self.root/str(self.serial)
        args = ('stream', dest, '--index', '--semantic') if not self.base else ('update',self.base,dest)
        self.stats = invoke(TOOL,*args,data=b''.join(frames(change)),fail=fail)
        if fail:
            self.assertFalse(dest.exists())
            return
        self.files = {k:v for k,v in (self.files | change).items() if v is not None}
        self.assertTrue(invoke(TOOL,'verify',dest)['verified'])
        self.base = dest
        fresh = self.root/(str(self.serial)+'-fresh')
        invoke(TOOL,'stream',fresh,'--semantic','--index',data=b''.join(frames(self.files)))
        for file in ['graph.ctg','facts.cti']:
            self.assertEqual((fresh/file).read_bytes(),(dest/file).read_bytes(),file)
        graph = invoke(TOOL,'export',dest)
        self.names = {n['id']:n['name'] for n in graph['nodes']}
        self.links = {(self.names[e['source']],e['relation'],self.names[e['target']]) for e in graph['links']}
        return graph

    def test_xbuild(self):
        """An imported property sheet affects only matching source files."""
        files = {'app/a.csproj': '''<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
                 <Import Project="config.props"/><ItemGroup><Compile Include="a.cs"/>
                 <ProjectReference Include="../lib/lib.csproj"/></ItemGroup></Project>''',
                 'lib/lib.csproj':'<Project/>',
                 'app/config.props':'<Project><PropertyGroup><DefineConstants>OLD</DefineConstants></PropertyGroup></Project>',
                 'app/a.cs':'class A {\n#if OLD\n void Legacy(){}\n#endif\n}',
                 'lib/b.cs':'class B {\n#if OLD\n void Wrong(){}\n#endif\n}'}
        self.apply(files)
        self.assertIn('Legacy', self.names.values())
        self.assertNotIn('Wrong', self.names.values())
        self.assertIn(('app/a.csproj','depends_on','lib/lib.csproj'), self.links)
        self.assertIn(('app/a.csproj','contains','app/a.cs'), self.links)
        self.apply({'app/config.props':'<Project/>'},fail=True)
        self.apply({'app/config.props':'<Project/>','app/a.cs':files['app/a.cs']})
        self.assertNotIn('Legacy', self.names.values())
        self.apply({})
        self.assertEqual(self.stats['reused'],len(files))

    def test_apple_context(self):
        """Project definitions invalidate Apple declarations until the sources are resubmitted."""
        sources = {'p.metal': '#if LEVEL == 2\nkernel void draw() {}\n#endif',
                   'x.m': '@implementation X\n#if LEVEL == 2\n-(void)show {}\n#endif\n@end'}
        self.apply({'CMakeLists.txt': 'add_compile_definitions(LEVEL=2)', **sources})
        self.assertTrue({'draw', 'show'} <= set(self.names.values()))
        change = {'CMakeLists.txt': 'add_compile_definitions(LEVEL=0)'}
        self.apply(change, fail=True)
        self.apply({**change, **sources})
        self.assertFalse({'draw', 'show'} & set(self.names.values()))

    def test_cpp_context(self):
        """Changing which list owns a setting must invalidate old preprocessed facts."""
        source = '#ifdef includes\nvoid active(){}\n#endif'
        self.apply({'CMakeLists.txt':'add_compile_definitions(includes)','a.c':source})
        self.assertIn('active',self.names.values())
        change = {'CMakeLists.txt':'include_directories(includes)'}
        self.apply(change,fail=True)
        self.apply({**change,'a.c':source})
        self.assertNotIn('active', self.names.values())

    def test_headers(self):
        """Headers take precedence over unrelated externs. Other languages cannot satisfy include."""
        files = {'a.c':'#include "f.h"\n#include "x.py"\nvoid go(){callee();}',
                 'f.h':'static int callee(void){return 0;}',
                 'other.c':'int callee(void){return 1;}'}
        for change in (files,{'x.py':'','third.c':files['other.c']},{'x.py':None}):
            graph = self.apply(change)
            targets = [e['target'] for e in graph['links'] if e['relation']=='calls']
            self.assertEqual(len(targets),1)
            self.assertTrue(targets[0].startswith('f.h:'))
            self.assertNotIn(('a.c','includes','x.py'),self.links)
        self.apply({'a.c':'#include "f.h"\nvoid broken(){'})
        self.assertFalse(self.links)

    def test_gradle_and_java(self):
        """Groovy and Kotlin build scripts share a provider without executing scripts."""
        marker = self.root/'should-not-exist'
        graph = self.apply({'app/build.gradle':"""dependencies { implementation project(':lib') }""",
                            'lib/build.gradle.kts':f'File("{marker}").createNewFile()',
                            'app/src/X.java':'package a; import b.Y; class X {}',
                            'lib/src/Y.java':'package b; public class Y {}'})
        self.assertFalse(marker.exists())
        self.assertEqual(graph['metadata']['providers']['native-gradle']['files'],2)
        self.assertIn(('app/build.gradle','depends_on','lib/build.gradle.kts'),self.links)
        self.assertIn(('app/src/X.java','imports','lib/src/Y.java'),self.links)
        self.apply({'lib/build.gradle.kts':None})
        self.assertFalse(any(r=='depends_on' for _,r,_ in self.links))

    def test_tsconfig(self):
        """Named imports, safety checks, settings-first streaming and directory discovery."""
        src = "import { leaf } from '@app/util'; export function run(){leaf()}"
        settings = '{"compilerOptions":{"paths":{"@app/*":["src/*"]}}}'
        self.apply({'main.ts':src,'tsconfig.json':settings},fail=True)
        self.apply({'tsconfig.json':settings,'main.ts':src,'src/util.ts':'export function leaf(){}'})
        self.assertIn(('main.ts','imports','src/util.ts'),self.links)
        self.assertIn(('run','calls','leaf'),self.links)
        path = self.root/'source'
        for name,body in reversed(list(self.files.items())):
            target = path/name
            target.parent.mkdir(exist_ok=True,parents=True)
            target.write_text(body)
        dest = self.root/'directory'
        invoke(TOOL,'build',path,dest,'--semantic','--index')
        for name in ('graph.ctg','facts.cti'):
            self.assertEqual((dest/name).read_bytes(),(self.base/name).read_bytes())
        self.apply({'tsconfig.json':'{}','main.ts':src})
        self.assertNotIn(('run','calls','leaf'),self.links)


if __name__=='__main__':
    TOOL = Path(sys.argv.pop(1)).resolve()
    unittest.main()
