"""Scientific publishing contracts on the public CTSTREAM1 and update APIs."""
import sys
import unittest

import stream
from formats import edges


class ScientificDocuments(unittest.TestCase):
    """Check each delta against the reversed cold graph and complete fact cache."""

    step = stream.Streaming.step

    def setUp(self):
        """Exercise the indexed path, including compact segmented snapshots."""
        stream.Streaming.setUp(self)
        self.flags = ['--incremental', '--segmented', '--semantic']

    def graph(self):
        """Do not allow a lexical failure to disguise a missing reference."""
        result = stream.invoke(stream.BINARY, 'export', self.snapshot)
        for data in result['metadata']['providers'].values():
            self.assertEqual(data['errors'], 0)
        return result

    def misses(self):
        """Collect source paths as well as names to expose scope leakage."""
        return sorted((n['file'], u['name'], u['reason']) for n in self.graph()['nodes']
                      for u in n.get('unresolved', []))

    def test_book(self):
        """A subchapter sees parent labels, siblings and late bibliography lists."""
        self.step({
            'book.tex': r'''\input{a/intro}\import{b/}{lemma}
\label{root}\bibliography{lit}
\crefrange{th:one}{eq:sum}''',
            'a/intro.tex': r'\section{First}\subfile{child}',
            'a/child.tex': r'''\begin{proof}\uses{th:one,root}\eqref{eq:sum}
😀\parencite[see][p. 2]{A,% \cite{ghost}
  B}\end{proof}''',
            'b/lemma.tex': r'''\begin{lemma}\label{th:one}
\begin{align*}x = 1\label{eq:sum}\end{align*}
\citeauthor{A}\end{lemma}''',
            'lit.bib': '@book{A,}\n@article{B,}',
            'outside.tex': r'\label{th:one}',
            'outside.bib': '@article{A,}',
        })
        graph = self.graph()
        links = edges(graph)
        self.assertEqual(self.misses(), [])
        for target in ['th:one', 'root', 'eq:sum', 'A', 'B']:
            self.assertIn(('proof', 'links', target), links)
        positions = {e['name']: (e['line'], e['column']) for e in graph['links']
                     if e['source'].startswith('a/child.tex:') and e['relation']=='links'}
        self.assertEqual(positions['A'], (2, 3 + len(r'\parencite[see][p. 2]{')))
        self.assertEqual(positions['B'], (3, 3))
        self.assertIn(('lemma', 'contains', 'th:one'), links)
        self.assertIn(('lemma', 'contains', 'align*'), links)
        self.assertIn(('align*', 'contains', 'eq:sum'), links)
        self.assertIn(('lemma', 'links', 'A'), links)
        self.assertIn(('book.tex', 'links', 'eq:sum'), links)
        self.assertIn(('book.tex', 'links', 'th:one'), links)
        self.assertIn(('book.tex', 'includes', 'b/lemma.tex'), links)
        for kind in ['tex-theorem', 'tex-equation', 'tex-proof']:
            self.assertIn(kind, {n['kind'] for n in graph['nodes']})
        # Stable export set. Only the reference in the child changes.
        self.step({'a/child.tex': r'\begin{proof}\cite{B}\ref{root}\end{proof}'})
        self.assertEqual(self.misses(), [])
        self.step({'lit.bib': None})
        self.assertIn(('a/child.tex', 'B', 'unresolved'), self.misses())

    def test_scope_changes(self):
        """Changing a parent's inputs invalidates unedited sibling consumers."""
        self.step({'master.tex': r'\input{part}\input{one}',
                   'part.tex': r'\ref{dup}', 'one.tex': r'\label{dup}', 'two.tex': r'\label{dup}'})
        self.assertEqual(self.misses(), [])
        self.step({'master.tex': r'\input{part}\input{one}\input{two}'})
        self.assertEqual(self.misses(), [('part.tex', 'dup', 'ambiguous')])
        self.step({'master.tex': r'\input{part}\input{two}'})
        targets = [e['target'] for e in self.graph()['links'] if e['relation']=='links']
        self.assertEqual(targets, ['two.tex:1:8'])
        self.step({'part.tex': r'\label{dup}\ref{dup}'})
        self.assertEqual(self.misses(), [('part.tex', 'dup', 'ambiguous')])
        self.step({'master.tex': None})
        self.assertEqual(self.misses(), [])

    def test_xr(self):
        """Prefixes from a common preamble expose exactly the named external labels."""
        self.flags = []
        self.step({'prefix.tex': r'\externaldocument[other-]{first}',
                   'first.tex': r'\input{prefix}\label{key}\label{private}',
                   'second.tex': r'\input{prefix}\label{key}\ref{key}\hyperref[other-key]{Go}\ref{private}'})
        self.assertEqual(self.misses(), [('second.tex', 'private', 'unresolved')])
        targets = [e['target'] for e in self.graph()['links'] if e['relation']=='links']
        self.assertCountEqual(targets, ['first.tex:1:22', 'second.tex:1:22'])
        self.step({'prefix.tex': r'\externaldocument[other-]{first}\externaldocument[other-]{second}'})
        self.assertIn(('second.tex', 'other-key', 'ambiguous'), self.misses())

    def test_literals(self):
        """Inert commands and comments must not become keys or leak into titles."""
        self.step({'x.tex': r'''\newtheorem*{special}{Named}
\newcommand{\defer}[1]{\label{fake}}
\NewDocumentCommand{\defermore}{m}{\label{fake}}
\cite{fa% fake
ke}
\excludecomment{sample}
\begin{sample}\ref{fake}\end{sample}
\begin{Verbatim}\ref{fake}\end{Verbatim}
\lstinline!\ref{fake}! \mintinline{tex}{\label{fake}}
\iffalse\ref{fake}\ifx\label{fake}\fi\else\label{yes}\fi
\section{Intro% fake
next}\begin{special}\label{known}\end{special}
\cref{known,yes}\end{document}\label{fake}
'''})
        graph = self.graph()
        self.assertNotIn('fake', str(graph))
        self.assertEqual(self.misses(), [])
        self.assertIn(('special', 'contains', 'known'), edges(graph))

    def test_delimited_macro_parameters(self):
        """Ignore replacement bodies after spaces, separators and commented delimiters."""
        self.step({'defs.tex': r"""\def\foo #1{\label{fake}}\ref{fake}
\def\bar#1,#2{\label{ghost}}\ref{ghost}
\gdef\withcomment#1% {\label{inert}}
,#2{\label{hidden}}\ref{hidden}
\edef\expanded #1\stop{\label{lost}}\ref{lost}
\xdef\globalexpanded#1\{#2{\label{escaped}}\ref{escaped}
\label{active}\ref{active}"""})
        graph = self.graph()
        self.assertEqual([n['name'] for n in graph['nodes'] if n['kind']=='tex-label'], ['active'])
        self.assertIn(('defs.tex', 'links', 'active'), edges(graph))
        self.assertEqual(self.misses(), [('defs.tex', name, 'unresolved')
                                         for name in ['escaped', 'fake', 'ghost', 'hidden', 'lost']])

    def test_false_branch_tokens(self):
        """Only primitive conditionals affect depth while skipping a false branch."""
        self.step({'cond.tex': r"""\iffalse\ifthenelse{a}{b}{c}\fi\label{after}\ref{after}
\iffalse\ifnum 1=1\label{bad}\else\label{bad}\fi\label{bad}
% \fi
\else\label{live}\fi\ref{live}"""})
        graph = self.graph()
        self.assertEqual([n['name'] for n in graph['nodes'] if n['kind']=='tex-label'], ['after', 'live'])
        self.assertEqual(self.misses(), [])
        for name in ['after', 'live']:
            self.assertIn(('cond.tex', 'links', name), edges(graph))

    def test_bibliography(self):
        """BibLaTeX may cross-reference data or lists of related publications."""
        self.step({'catalog.bib': '''% @book{ignored,}
@comment{ @book{ignored,} }
@xdata{common, year=2020}
@book{A, title="An @book{ignored,}", xdata={common}}
@book{B, related={A, common}, xref="A", crossref="A" # "dynamic"}'''})
        self.assertNotIn('ignored', str(self.graph()))
        refs = [e for e in edges(self.graph()) if e[1]=='links']
        self.assertCountEqual(refs, [('A', 'links', 'common'), ('B', 'links', 'common'),
                                     ('B', 'links', 'A'), ('B', 'links', 'A')])
        self.step({'catalog.bib': '@book{A,}\n@book{A,}\n@book{B, crossref={A}}'})
        self.assertEqual(self.misses(), [('catalog.bib', 'A', 'ambiguous')])

    def test_typst_bib(self):
        """Explicit Typst cites and refs are typed. Bare @ can be ambiguous."""
        self.step({'m.typ': '#include "child.typ"\n#bibliography("refs.bib", style: "apa")',
                   'child.typ': '= Title <main>\n@main. @paper. #cite(<paper>) #ref(<main>)',
                   'refs.bib': '@article{paper,}'})
        self.assertEqual(self.misses(), [])
        links = edges(self.graph())
        self.assertEqual(links.count(('Title', 'links', 'paper')), 2)
        self.assertEqual(links.count(('Title', 'links', 'main')), 2)
        self.step({'refs.bib': '@article{paper,}\n@article{main,}'})
        self.assertEqual(self.misses(), [('child.typ', 'main', 'ambiguous')])
        self.assertEqual(edges(self.graph()).count(('Title', 'links', 'main')), 1)

    def test_typst_resources(self):
        """Include all literal tuple items without importing computed filenames."""
        self.step({'m.typ': '#bibliography(("a.bib", "b.bib"))\n@A @B @external\n'
                            '#bibliography("x.bib" + suffix)\n`#cite(<ghost>)`',
                   'a.bib': '@book{A,}', 'b.bib': '@book{B,}', 'x.bib': '@book{external,}'})
        self.assertEqual(self.misses(), [('m.typ', 'external', 'unresolved')])
        self.assertNotIn(('m.typ', 'includes', 'x.bib'), edges(self.graph()))

    def test_blueprint(self):
        """An explicit Lean name binds only to a unique visible declaration."""
        source = 'namespace Demo\ntheorem result : True := by trivial\nend Demo'
        self.step({'note.tex': r'\begin{theorem}\lean{_root_.Demo.result}\end{theorem}',
                   'Proof.lean': source})
        links = [e for e in self.graph()['links'] if e['relation']=='uses'
                 and e['source'].startswith('note.tex:')]
        self.assertEqual(len(links), 1)
        self.assertTrue(links[0]['target'].startswith('Proof.lean:2:'))
        self.step({'Duplicate.lean': source})
        self.assertIn(('note.tex', 'Demo.result', 'ambiguous'), self.misses())
        self.step({'Duplicate.lean': None, 'Proof.lean': source.replace('theorem', 'private theorem')})
        self.assertIn(('note.tex', 'Demo.result', 'unresolved'), self.misses())

    def test_many_inputs(self):
        """Wide and cyclic projects should not multiply every call by every file."""
        total = 180
        files = {f'part{x}.tex': rf'\label{{l{x}}}' for x in range(total)}
        files['book.tex'] = ''.join(rf'\input{{part{x}}}\ref{{l{x}}}' for x in range(total))
        files['part0.tex'] += r'\input{book}'
        self.step(files)
        self.assertEqual(self.misses(), [])
        self.assertEqual(sum(e[1]=='links' for e in edges(self.graph())), total)


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
