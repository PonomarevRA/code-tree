"""Native document and grammar contracts. No external tools required."""
import sys
import unittest
import stream
from stream import frames, invoke
from formats import edges
from language_samples import ANT, ANTLR, BISON, LATEX


class Languages(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Read the latest verified snapshot via the public CLI."""
        return invoke(stream.BINARY, 'export', self.snapshot)

    def test_compiler_samples(self):
        """The reference projects must bind to specific declarations."""
        self.step(ANT | ANTLR | BISON | LATEX)
        graph = self.graph()
        actual = edges(graph)
        self.assertEqual(graph['metadata']['unresolved'], 0)
        for link in [('Lines','includes','Words'), ('start','calls','entry'),
                     ('entry','uses','ID'), ('ID','uses','LETTER'),
                     ('example','includes','base'), ('example','uses','package'),
                     ('compile','uses','prepare'), ('package','uses','compile'),
                     ('package','calls','verify'), ('expr.y','links','input'),
                     ('input','uses','expr'), ('expr','uses','expr'),
                     ('Outline','includes','part.tex'), ('Outline','links','sec:proof'),
                     ('Outline','links','Knuth84'), ('Outline','uses','greet'),
                     ('Proof','contains','sec:proof'), ('paper.tex','includes','words.sty')]:
            self.assertIn(link, actual)
        self.assertEqual(actual.count(('expr','uses','NUMBER')), 2)

    def test_delta(self):
        """Delete and reintroduce exports under segmented incremental lookup."""
        self.flags = ['--incremental','--segmented','--semantic']
        self.step(ANT | ANTLR | LATEX)
        deleted = {key: None for key in ['Words.g4','refs.bib','build-base.xml','words.sty']}
        self.step(deleted)
        names = {'ID','Knuth84','prepare','greet'}
        self.assertFalse(names.intersection(n['name'] for n in self.graph()['nodes']))
        self.step({k:v for k,v in (ANT | ANTLR | LATEX).items() if k in deleted})
        self.assertEqual(self.graph()['metadata']['unresolved'], 0)
        self.step({'Words.g4':ANTLR['Words.g4'].replace('ID:', 'WORD:')})
        self.assertNotIn(('entry','uses','ID'), edges(self.graph()))

    def test_ambiguous(self):
        """A second library defining a label must revoke the old binding."""
        self.flags = ['--incremental']
        self.step({'main.tex':r'\input{a}\input{b}\ref{dup}',
                   'a.tex':r'\label{dup}', 'b.tex':'', 'other.tex':r'\label{dup}'})
        link = ('main.tex','links','dup')
        self.assertIn(link, edges(self.graph()))
        self.step({'b.tex':r'\label{dup}'})
        self.assertNotIn(link, edges(self.graph()))
        self.step({'a.tex':None})
        refs = [e['target'] for e in self.graph()['links'] if e['relation']=='links']
        self.assertEqual(refs, ['b.tex:1:8'])

    def test_tex_lexing(self):
        """Ignore inert examples and keep separate UTF-16 coordinates per key."""
        self.step({'demo.latex':r'''% \label{hidden}
\section*[SHORT]{Long {Title}}
\verb|\label{hidden}|
\begin{verbatim}
\section{Hidden}\label{hidden}
\end{verbatim}
\newcommand{\custom}[1]{\label{deferred}}
\newenvironment{boxy}{}{}
\begin{boxy}\custom{Hello}\end{boxy}
😀\label{ok}\ref{ok}
\end{document}\label{hidden}
'''.replace('\n','\r\n')})
        graph = self.graph()
        self.assertEqual({n['name'] for n in graph['nodes']},
                         {'demo.latex','Long {Title}','custom','boxy','ok'})
        self.assertIn('demo.latex:10:10', [n['id'] for n in graph['nodes']])
        for name in ('custom','boxy'):
            self.assertIn(('Long {Title}','uses',name), edges(graph))

    def test_bibtex(self):
        """Accept braces and parentheses without parsing @ inside field values."""
        self.step({'m.ltx':r'\addbibresource{lit.bib}\citep[note][p. 3]{ch, book}',
                   'lit.bib':'''@comment{ @article{bad,} }
@string{publisher="nobody"}
@inbook(ch, title="this, {and @book{bad,}}", crossref = "book")
@BOOK{book,title={Text},author={author@example.invalid}}'''})
        graph = self.graph()
        self.assertEqual({n['name'] for n in graph['nodes']}, {'m.ltx','lit.bib','ch','book'})
        self.assertEqual({e for e in edges(graph) if e[1]=='links'},
                         {('m.ltx','links','book'),('m.ltx','links','ch'),('ch','links','book')})

    def test_ant_xml(self):
        """Ignore samples, dynamic paths and nested targets in task data."""
        self.step({'build.xml':'''<project default='all' name='main'>
<!-- <target name='bad'/> --><echo><![CDATA[<target name='bad'/>]]></echo>
<target depends=' one, two ' name='all'>
  <antcall><target name='two'/></antcall><antcall target='${dynamic}'/>
</target><target name='two'/><target name='one'/></project>''',
                   'other/build.xml':'<project><target name="one"/></project>'})
        graph = self.graph()
        self.assertNotIn('bad', [n['name'] for n in graph['nodes']])
        self.assertEqual({e for e in edges(graph) if e[0]=='all'},
                         {('all','uses','one'),('all','uses','two'),('all','calls','two')})
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_antlr_actions(self):
        """Arguments, actions, comments, lexer sets and labels are opaque."""
        self.step({'A.g4':r'''grammar A;
@members { void ghost() { String s = "}"; } }
entry [int n] returns [int v] : lbl=item {ghost();} # One ;
item : ID | 'ghost' /* hidden */ ;
ID: [a-z]+;
'''})
        graph = self.graph()
        self.assertEqual({n['name'] for n in graph['nodes']}, {'A','entry','item','ID'})
        self.assertEqual(graph['metadata']['unresolved'], 0)
        self.assertIn(('entry','calls','item'), edges(graph))

    def test_lexer_commands(self):
        """Resolve command operands without turning command names into calls."""
        self.step({'Modes.g4':"""lexer grammar Modes;
tokens { TEXT }
OPEN: '<' -> pushMode(TAG);
mode TAG;
VALUE: [a-z]+ -> type(TEXT);
CLOSE: '>' -> popMode;"""})
        graph = self.graph()
        self.assertEqual(graph['metadata']['unresolved'], 0)
        self.assertIn(('OPEN','uses','TAG'), edges(graph))
        self.assertIn(('VALUE','uses','TEXT'), edges(graph))

    def test_import_shadow(self):
        """A local rule shadows the same name imported from another grammar."""
        self.step({'A.g4':'grammar A; import B; start: item; item: ID;',
                   'B.g4':"grammar B; item: ID; ID: 'x';"})
        graph = self.graph()
        calls = [e['target'] for e in graph['links'] if e['relation']=='calls']
        self.assertEqual(len(calls), 1)
        self.assertTrue(calls[0].startswith('A.g4:'))

    def test_bison_aliases(self):
        """Bison's own grammar uses translated literals and late declarations."""
        self.step({'test.yy':r'''%{ int ghost; %}
%token <int> NUM _("number")
%%
expr: "number" | expr ADD expr { ghost(); } ;
%token ADD "+";
%%
int ghost;'''})
        graph = self.graph()
        self.assertEqual({n['name'] for n in graph['nodes']}, {'test.yy','expr','NUM','ADD'})
        for name in ['ADD','NUM','expr']:
            self.assertIn(('expr','uses',name), edges(graph))

    def test_invalid(self):
        """Drop partial declarations on truncated input, including DTDs."""
        self.step({'x.ant':'<!DOCTYPE project SYSTEM "bad"><project/>',
                   'bad-build.xml':'<project><target name="bad"></project>',
                   'x.g4':'grammar A; bad: {', 'x.y':'%token TEST',
                   'x.tex':r'\section{broken', 'x.bib':'@article{X, title={'})
        graph = self.graph()
        self.assertFalse(graph['nodes'])
        self.assertEqual(sum(x['errors'] for x in graph['metadata']['providers'].values()),6)

    def test_archive(self):
        """An imported page edit in a mapped archive must match a fresh graph."""
        self.flags = ['--probabilistic','--incremental','--segmented']
        self.step(ANT | ANTLR | LATEX | BISON)
        archive = self.root/'docs.cta'
        invoke(stream.BINARY,'pack',self.snapshot,archive)
        edit = {'part.tex':r'\label{new}', 'build-base.xml':'<project/>'}
        invoke(stream.BINARY,'archive-update',archive,data=b''.join(frames(edit)))
        self.step(edit)
        self.assertEqual(self.graph(),invoke(stream.BINARY,'export',archive))
        self.assertTrue(invoke(stream.BINARY,'verify',archive)['verified'])


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
