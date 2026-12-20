"""Exercise template loaders, assembly, textual IR and Swift through the public CLI."""
import json
import sys
import unittest
from cache_check import rows
import stream
from stream import invoke


TEMPLATES = {
    'shop/templates/item.liquid': """{%- render 'tile', item: item -%}
{% section 'header' %}{% comment %}{% render 'tile' %}{% endcomment %}
{% raw %}{% include 'tile' %}{% endraw %}{% render dynamicName %}
""",
    'shop/snippets/tile.liquid': '{{ item.title | escape }}',
    'shop/sections/header.liquid': '{% include "tile" %}',
    'other/snippets/tile.liquid': 'a separate theme',
    'web/templates/page.j2': """{% extends 'base.j2' %}{% import 'tools.j2' as tools %}
{% block main %}{{ tools.card(value) }}{% include 'footer.j2' %}{% endblock %}
{# {% include 'footer.j2' %} #}{% include dynamic %}""",
    'web/templates/tools.j2': '{% macro card(x) %}{{ x }}{% endmacro %}',
    'web/templates/base.j2': '{% block main %}{% endblock %}',
    'web/templates/footer.j2': 'plain',
    'views/index.twig': "{% extends 'layout.twig' %}{% include 'part.twig' %}",
    'views/layout.twig': 'base',
    'views/part.twig': '{% verbatim %}{% include "layout.twig" %}{% endverbatim %}',
    'views/mail.hbs': '{{> header user }} {{! ignored }} {{!-- {{> header }} --}} {{> (helper name)}}',
    'views/partials/header.hbs': 'Hello',
    'doc.mustache': '{{! BODY_MARKER }} {{> footer}}',
    'partials/footer.mustache': 'test'
}
LOW = {
    'Example.il': """.namespace Demo {
.class public Counter extends [mscorlib]System.Object {
  .method public static int32 Add(int32 n) cil managed { ldarg.0 ret }
  .method public static string Add(string text) cil managed { ldarg.0 ret }
  .method public instance void .ctor() cil managed { ret }
  .method public instance void Go() cil managed {
    ldstr "BODY_MARKER call int32 Demo.Counter::Add(int32)"
    IL_0000: call int32 Demo.Counter::Add(int32)
    IL_0005: callvirt instance string Demo.Counter::Add(string)
    newobj instance void Demo.Counter::.ctor()
    call int32 [Other]Demo.Counter::Add(int32)
    // call void Demo.Counter::Go()
    ret
  }
}
}""",
    'entry.ll': """declare i32 @leaf(i32)
define i32 @main(i32 %x) {
entry:
 %r = tail call i32 @leaf(i32 %x)
 ; call i32 @leaf(i32 %x)
 %s = call i32 %pointer(ptr @leaf)
 ret i32 %r
}""",
    'tools.ll': 'define i32 @leaf(i32 %x) { ret i32 %x }',
    'code.wat': """(module
 (import "env" "f" (func $external))
 (func $leaf)
 (func $entry (export "entry") (call $leaf) (; (; nested ;) call $leaf ;) ;; call $leaf
    call $leaf call_indirect (type $leaf)))""",
    'lib.S': '.text\n.globl _leaf\n_leaf:\n ret\n',
    'entry.s': '.text\n_main:\n.Ltmp0:\n bl _leaf\n blr x8\n // bl _leaf\n ret\n',
    'x.nasm': 'section .text\nhelper: ret\nrun: call helper\n call [helper]\n call rax\n ; call helper',
    'm.asm': 'Foo PROC\n ret\nFoo ENDP\nBar PROC\n CALL Foo\n ret\nBar ENDP',
    'r.s': 'worker: ret\nmain:\n jal ra, worker\n jal x0, worker\n ret\n'
}
SWIFT = {
    'Sources/App/Models/Box.swift': """protocol Readable { func get(x: Int) -> Int }
class Base {}
final class Box: Base, Readable {
    init() {}
    func get(x: Int) -> Int { x }
    func get(y: Int) -> Int { y }
    private func hidden() {}
}
func apply(_ x: Int, body: () -> Void) { body() }
func sum(_ a: Int, b: Int = 0) -> Int { a + b }
""",
    'Sources/App/Use.swift': """extension Box { func again() -> Int { self.get(y: 3) } }
actor TaskList { func start() async {} }
func run(_ other: Box) {
    let box = Box()
    _ = box.get(x: 1)
    _ = other.get(y: 2)
    _ = box.get(z: 3)
    apply(1) { _ = sum(4) }
    other.hidden()
    // BODY_MARKER sum(1)
    let value = "sum(2)"
}
""",
    'Sources/Else/Other.swift': 'func sum(_ a: Int) -> Int { a }'
}


def edges(graph,relation='calls'):
    """Use stable paths and lines so a wrong overload cannot count as a hit."""
    nodes={n['id']:n for n in graph['nodes']}
    return [(nodes[e['source']],nodes[e['target']]) for e in graph['links'] if e['relation']==relation]


class Languages(unittest.TestCase):
    setUp=stream.Streaming.setUp
    step=stream.Streaming.step

    def graph(self):
        """Assert the source-free contract in the exported graph and decoded cache."""
        g=invoke(stream.BINARY,'export',self.snapshot)
        self.assertNotIn('BODY_MARKER',json.dumps(g))
        for row in rows(self.snapshot):
            self.assertNotIn(b'BODY_MARKER',row)
        return g

    def test_templates(self):
        """Check all literal loaders and the block owning each embedded use."""
        self.step(TEMPLATES)
        g=self.graph()
        self.assertCountEqual([b['file'] for a,b in edges(g,'includes')],[
            'shop/snippets/tile.liquid','shop/snippets/tile.liquid','shop/sections/header.liquid',
            'web/templates/tools.j2','web/templates/footer.j2','views/part.twig','views/partials/header.hbs',
            'partials/footer.mustache'])
        self.assertCountEqual([b['file'] for a,b in edges(g,'inherits')],['web/templates/base.j2','views/layout.twig'])
        self.assertEqual([(a['name'],b['name']) for a,b in edges(g)],[('main','card')])
        self.assertEqual(len(edges(g,'contains')),3)

    def test_liquid(self):
        """Resolve captures and multi-statement tags without guessing runtime names."""
        self.step({'index.liquid':"""🌱 {% assign title = 'BODY_MARKER' %}{{ title | escape }}
{% capture card %}{% render 'tile' %}{% endcapture %}{{card}}
{% liquid
   render 'tile'
   include variable
%}
{% schema %}{"example":"{% render 'tile' %}"}{% endschema %}
{%- doc -%}{% render 'tile' %}{% render 'tile' }{%- enddoc -%}
{% # don't parse this as a quote %}""",
                   'snippets/tile.liquid':'static','snippets/variable.liquid':'must stay unused'})
        graph=self.graph()
        self.assertCountEqual([n['name'] for _,n in edges(graph,'uses')],['title','card'])
        self.assertCountEqual([n['name'] for n,_ in edges(graph,'includes')],['card','index.liquid'])
        title=next(n for n in graph['nodes'] if n['name']=='title')
        self.assertEqual(title['column'],14)

    def test_low(self):
        """Match IL parameter types and reject fake indirect or cross-format edges."""
        self.step(LOW)
        graph=self.graph()
        self.assertCountEqual([(a['name'],b['name'],b['line']) for a,b in edges(graph)],[
            ('Go','Add',3),('Go','Add',4),('Go','.ctor',5),('main','leaf',1),
            ('entry','leaf',3),('entry','leaf',3),('_main','_leaf',3),('run','helper',2),
            ('Bar','Foo',1),('main','worker',1)])
        self.assertTrue(all(a['provider']==b['provider'] for a,b in edges(graph)))

    def test_swift(self):
        """Test module roots, overload labels, protocol slots, initializers and extensions."""
        self.step(SWIFT)
        graph=self.graph()
        self.assertCountEqual([(a['name'],b['name'],b['line']) for a,b in edges(graph)],[
            ('run','init',4),('run','get',5),('run','get',6),('again','get',6),
            ('run','apply',9),('run','sum',10)])
        for relation,target in [('inherits','Base'),('implements','Readable'),('uses','Box')]:
            self.assertEqual([(a['name'],b['name']) for a,b in edges(graph,relation)],[('Box',target)])
        self.assertIn('actor',{n['kind'] for n in graph['nodes']})

    def test_boundaries(self):
        """Do not turn metadata, libraries, duplicate names or private symbols into calls."""
        self.step({'lib.swift':'fileprivate func helper() {}',
                   'main.swift':'func f() { helper() }',
                   'a.ll':'define internal void @local() { ret void }',
                   'b.ll':'define void @other() { call void @local() ret void }',
                   'x.wast':'(module (func $a)) (module (func $b call $a))',
                   'data.s':'.section __TEXT,__const\nconstant:\n.section __TEXT,__text\nmain: bl constant',
                   'page.liquid':"{% render 'tile' %}",
                   'partials/tile.liquid':'plain','snippets/tile.liquid':'duplicate'})
        graph=self.graph()
        self.assertFalse(graph['links'])
        self.assertNotIn('constant',{n['name'] for n in graph['nodes']})

    def test_numeric_wat_and_module_il(self):
        """Count imported function slots without treating signatures as definitions."""
        self.step({'m.wat':"""(module (import "env" "foreign" (func))
  (type (func))
  (func (;1;))
  (func $run (call 0) (call 1) (call_indirect (type 1))))""",
                   'global.il':""".method static void work(int32[] values) cil managed { ret }
.method static void run() cil managed { call void work(int32[]) ret }"""})
        self.assertCountEqual([(a['name'],b['name']) for a,b in edges(self.graph())],
                              [('run','func[1]'),('run','work')])

    def test_update(self):
        """Rebind unseen targets, ambiguity and deletion with all providers active."""
        self.flags=['--semantic','--infer']
        self.step(TEMPLATES|LOW|SWIFT)
        self.assertEqual(len(edges(self.graph())),17)
        self.step({'other.ll':LOW['tools.ll'],'shop/snippets/tile.liquid':None,
                   'lib.S':'.text\n_leaf: ret','Sources/App/Models/Box.swift':None})
        self.assertEqual(len(edges(self.graph())),9)
        self.step({'other.ll':None,'shop/snippets/tile.liquid':'new','lib.S':LOW['lib.S'],
                   'Sources/App/Models/Box.swift':SWIFT['Sources/App/Models/Box.swift']})
        self.assertEqual(len(edges(self.graph())),17)

    def test_lexical_failure(self):
        """A damaged file cannot publish partial declarations or executable edges."""
        self.step({'bad.liquid':"{% render 'tile' %}{% raw %}",'bad.il':'.class A {',
                   'bad.ll':'define void @bad() {', 'bad.wat':'(module (;', 'bad.swift':'func x(){'})
        graph=self.graph()
        self.assertFalse(graph['nodes'])
        self.assertTrue(all(p['errors']==1 for p in graph['metadata']['providers'].values()))

    def test_mixed_routes(self):
        """Preserve unrelated markup and Helm routing with the unknown fallback on."""
        self.flags=['--infer']
        files={'legacy.tpl':'{{ define "test" }}{{ end }}','x.html':'<div/>',
               'a.liquid':'{% render "none" %}','x.jinja2':'{% block name %}{% endblock %}',
               'a.handlebars':'{{> missing }}','a.cil':'.class A {}','x.llvm':'declare void @f()',
               'x.wast':'(module (func $f))','a.masm':'Foo PROC\nFoo ENDP'}
        self.step(files)
        providers=self.graph()['metadata']['providers']
        self.assertEqual(set(providers),{'native-'+v for v in
                         ('helm','markup','liquid','jinja','handlebars','cil','llvm','wat','assembly')})


if __name__=='__main__':
    stream.BINARY=sys.argv[1]
    unittest.main(argv=sys.argv[:1])
