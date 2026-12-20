"""Exercise opt-in structural containment, independent rebuilds and lexical exclusions."""
import sys
import unittest
from collections import Counter
import kernel
import embedded
from stream import invoke


class Structure(unittest.TestCase):
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    graph = embedded.Embedded.graph

    def kinds(self):
        """Every new node must have one parent in the same file."""
        self.graph()
        parents = Counter(e['target'] for e in self.edges if e['relation']=='contains')
        result = []
        for n in self.nodes.values():
            if n['provider']!='native-structure':
                continue
            self.assertEqual(parents[n['id']],1,n)
            result.append(n['kind'].removeprefix('structure:'))
        return result

    def test_cross_language(self):
        """Match a concrete declaration, iteration, condition and lambda chain per language."""
        examples = {
            'x.cs':'class Box<T> { void run<U>(U x){ foreach(var v in xs){ if(ok){ Foo(w=>w); } } } }',
            'X.java':'class A<T> { <U> void run(U a) { for (String s: xs) { if (ok) fn(x -> x); } } }',
            'a.cpp':'template<class T> void run(T x) { for(auto a: xs){ if(a) f([&](int v){return v;}); } }',
            'a.ts':'function run<T>(x: T){ for(const n of xs){ if(n) fn(y=>y); } }',
            'a.py':'def run(xs):\n    for x in xs:\n        if x: f(lambda t: t)\n',
            'a.rs':'fn run<T>(x: T) { loop { if ok { let f = |v| v; } } }',
            'a.kt':'fun <T> run(xs: List<T>) { for (x in xs){ if(ok) xs.map { a -> a } } }',
            'a.go':'package a\nfunc run[T any](xs []T) { for _,x:=range xs { if ok { f:=func(a T) T {return a} } } }',
            'a.swift':'func run<T>(xs: [T]) { for x in xs { if ok { xs.map { y in y } } } }',
            'a.js':'function run(xs){ for(const n of xs){ if(n) fn(y=>y); } }',
        }
        self.start(examples,'--structure')
        self.kinds()
        for name in examples:
            with self.subTest(file=name):
                loops = 'loop' if name.endswith('.rs') else 'foreach'
                edges = [(self.nodes[e['source']]['name'],self.nodes[e['target']]['name']) for e in self.edges
                         if e['relation']=='contains' and self.nodes[e['target']]['file']==name]
                for link in [('run',loops),(loops,'if'),('if','lambda')]:
                    self.assertIn(link,edges)
                if not name.endswith(('.py','.js')):
                    self.assertTrue(any(a=='parameters' and b in ('T','U') for a,b in edges),edges)
        self.edit({name:'\n'+code for name,code in examples.items()})

    def test_file_tree(self):
        """The module reaches its class, ordinary methods and nested syntax."""
        self.start({'a.cs':'class Box<T> { void Visit(){ if(ok) go(); } }'},'--structure')
        self.kinds()
        root=next(n['id'] for n in self.nodes.values() if n['kind']=='module')
        rows=invoke(kernel.CLI,'tree',self.current,root)['rows']
        self.assertCountEqual([(r['depth'],r['node']['name']) for r in rows],
                              [(0,'a.cs'),(1,'Box'),(2,'parameters'),(3,'T'),(2,'Visit'),(3,'if')])

    def test_implicit_parameters(self):
        """Recognize Kotlin it and Swift $0 without an explicit argument header."""
        self.start({'a.kt':'fun run() { xs.map { it + 1 } }',
                    'b.swift':'func run() { xs.map { $0 + 1 } }'},'--structure')
        self.assertEqual(self.kinds().count('lambda'),2)

    def test_selected_groups(self):
        """Each mask must preserve exactly its nodes and the nearest visible parent."""
        names = ('generics','branches','loops','lambdas')
        sources = {'a.ts':'function run<T>(xs:T[]) { for(const x of xs){ if(x) use(y => y); } }',
                   'b.py':'def run[T](xs):\n    for x in xs:\n        if x: use(lambda y: y)\n'}
        base = self.root
        for mask in range(16):
            with self.subTest(mask=mask):
                self.root = base / str(mask)
                self.root.mkdir()
                selected = ','.join(name for i,name in enumerate(names) if mask & (1<<i))
                self.start(sources,'--structure='+(selected or 'none'))
                stats = invoke(kernel.CLI,'stats',self.current)
                self.assertEqual(stats.get('structure',False),bool(mask))
                self.assertEqual(stats.get('structureBlocks'),mask if 0<mask<15 else None)
                expected = []
                if mask & 1:
                    expected += ['generic','type_parameter']
                chain = ['run']
                for bit,name in [(4,'foreach'),(2,'if'),(8,'lambda')]:
                    if mask & bit:
                        expected.append(name)
                        chain.append(name)
                self.assertCountEqual(self.kinds(),expected*2)
                for path in sources:
                    links = [(self.nodes[e['source']]['name'], self.nodes[e['target']]['name'])
                             for e in self.edges if e['relation']=='contains' and self.nodes[e['target']]['file']==path]
                    for pair in zip(chain,chain[1:]):
                        self.assertIn(pair,links)
                    if mask & 1:
                        # Python retains the declared name on its type group.
                        params = [self.nodes[e['source']]['kind'] for e in self.edges
                                  if e['relation']=='contains' and self.nodes[e['target']]['file']==path
                                  and self.nodes[e['target']]['kind']=='structure:type_parameter']
                        self.assertEqual(params,['structure:generic'])

    def test_partial_updates(self):
        """Restore a non-default selection with inference and documentation enabled."""
        source = 'template<class T> void run(){ for(;;){ if(x) use([]<class U>(U x){return x;}); } }'
        self.start({'a.cpp':source,'b.py':'def f(): return lambda: 1\n'},
                   '--structure=branches,lambdas','--docs','--infer')
        def check_template(blocks):
            """The native template owns the blocks, with no duplicate fallback node."""
            self.assertCountEqual(self.kinds(),blocks)
            self.assertEqual([(n['provider'],n['kind'],n['signature']) for n in self.nodes.values()
                              if n['name']=='run'],[('native-cpp','function','run(0)')])

        check_template(['if','lambda','lambda'])
        self.assertIn(('run','contains','if'),self.graph())
        self.assertIn(('if','contains','lambda'),self.graph())
        self.edit({'a.cpp':source.replace('if(x)','while(x)')})
        check_template(['lambda','lambda'])
        self.assertIn(('run','contains','lambda'),self.graph())
        self.edit({'b.py':None,'a.cpp':source})
        check_template(['if','lambda'])

    def test_generic_lambda(self):
        """A hidden C++20 lambda must not hide its enabled type parameters."""
        self.start({'a.cpp':'void run(){ auto f=[]<class T>(T x){ if(x) use(x); }; }'},
                   '--structure=generics')
        self.assertCountEqual(self.kinds(),['generic','type_parameter'])
        self.assertIn(('run','contains','parameters'),self.graph())

    def test_invalid_selection(self):
        """Do not publish or change the profile on malformed or overlapping requests."""
        target = self.root/'invalid'
        for value in ['',',','loops,','branches,foo','none,loops','loops,loops','LOOPS']:
            invoke(kernel.CLI,'stream',target,'--structure='+value,
                   data=b''.join(kernel.frames({})),fail=True)
            self.assertFalse(target.exists())
        invoke(kernel.CLI,'stream',target,'--structure','--structure=loops',
               data=b''.join(kernel.frames({})),fail=True)
        self.assertFalse(target.exists())
        self.start({'a.py':'if x: f()\n'},'--structure=loops')
        invoke(kernel.CLI,'update',self.current,target,'--structure=branches',
               data=b''.join(kernel.frames({})),fail=True)
        self.assertFalse(target.exists())

    def test_opt_in(self):
        """Default graph stays compact. Structural nodes preserve ordinary edges."""
        source = 'def f(): pass\ndef run(x):\n    if x: f()\n'
        self.start({'one.py':source},'--semantic')
        self.assertEqual(self.kinds(),[])
        self.assertIn(('run','calls','f'),self.graph())
        self.assertNotIn('structure',invoke(kernel.CLI,'stats',self.current))

    def test_hierarchy_and_edits(self):
        """Cold equality covers insertion, removal and same-shape changes."""
        source = 'def f(): pass\ndef run(x):\n    if x: f()\n'
        self.start({'one.py':source},'--structure','--docs')
        self.assertTrue(invoke(kernel.CLI,'stats',self.current)['structure'])
        self.assertIn(('run','calls','f'),self.graph())
        self.edit({'one.py':source.replace('if x: f()', 'while x:\n        if x: f()')})
        tree = invoke(kernel.CLI,'tree',self.current,'one.py:2:5')
        self.assertEqual([(r['depth'],r['node']['name']) for r in tree['rows']],[(0,'run'),(1,'while'),(2,'if')])
        self.assertFalse(tree['truncated'])
        self.assertTrue(invoke(kernel.CLI,'tree',self.current,'one.py:2:5','--limit','2')['truncated'])
        self.edit({'one.py':source.replace('if x: f()', 'return lambda x: x')})
        self.assertEqual(self.kinds(),['lambda'])
        self.edit({'one.py':source})
        self.assertEqual(self.kinds(),['if'])

    def test_no_literals(self):
        """Ignore inactive regions, quoted fragments, regexes and ordinary comparisons."""
        self.start({'x.cs':'''class C {
#if NEVER
void Hidden() { while(true){} }
#endif
int F() => 1;
int Value => 1;
int Code(int x) => x switch { 0 => 1, _ => 0 };
void M(){ string value = "PRIVATE_MARKER if(x) while(x)"; bool ok = a < b && c > d; }
}''','x.ts':'type Fn = (x: number) => number;',
                    'x.js':'function main(){ const p = /if(x) while(y)/; /* x=>x */ }',
                    'x.py':'def run(a): return a[0] # if while lambda PRIVATE_MARKER\n'},'--structure')
        self.assertEqual(self.kinds(),[])

    def test_arguments(self):
        """Nested applications expose identifiers and leave literals out of the graph."""
        self.start({'a.ts':'function wrap<T>(items: Map<string,List<T>>) { return items; }',
                    'p.py':'def f(x: dict[str, list[int]]):\n    return x\n'},'--structure')
        kinds=self.kinds()
        self.assertEqual(kinds.count('generic'),5)
        self.assertEqual(kinds.count('type_parameter'),1)
        self.assertEqual(kinds.count('type_argument'),6)
        for name in ['Map','List','list','dict']:
            self.assertTrue(any(n['kind']=='structure:generic' and n['name']==name for n in self.nodes.values()),name)
        for name in ['str','int','List','list','string','T']:
            self.assertTrue(any(n['kind']=='structure:type_argument' and n['name']==name for n in self.nodes.values()),name)

    def test_nested_lambdas(self):
        """A C++20 generic closure owns both its type list and its nested control flow."""
        self.start({'f.cpp':'void f(){ auto fn = []<class T>(T x) -> T { if(x) return x; return T{}; }; }',
                    'chain.js':'function chain(){ return x=>y=>x+y; }',
                    'p.py':'def identity[T](x: T): return lambda: x\n'},'--structure')
        kinds = self.kinds()
        self.assertEqual(kinds.count('lambda'),4)
        self.assertEqual(kinds.count('type_parameter'),2)
        self.assertIn(('lambda','contains','parameters'),self.graph())
        self.assertIn(('lambda','contains','if'),self.graph())
        self.assertIn(('lambda','contains','lambda'),self.graph())

    def test_c(self):
        """Keep siblings outside the loop and exclude the trailing do-while condition."""
        self.start({'f.c':'void f(){ for(int i=0;i<3;++i) { if(i) work(); else skip(); } '
                           'do { work(); } while(ok); do work(); while(ok); while(running) tick(); }'},'--structure')
        self.assertCountEqual(self.kinds(),['for','if','else','do','do','while'])
        self.assertIn(('f','contains','while'),self.graph())
        self.assertIn(('for','contains','else'),self.graph())


if __name__=='__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
