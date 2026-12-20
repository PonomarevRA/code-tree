"""Outline, target and incremental contracts for the native technical readers."""
from collections import Counter
from hashlib import sha256
from pathlib import Path
import sys
import unittest

import stream
from formats import edges
from stream import invoke


class TechnicalDocuments(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Check that no parser quietly discarded a file before checking links."""
        graph = invoke(stream.BINARY, 'export', self.snapshot)
        for record in graph['metadata']['providers'].values():
            self.assertEqual(record['errors'], 0)
        return graph

    def test_typst(self):
        """Explicit includes expose anchors. Module imports alone do not."""
        self.step({'book.typ': '''= Title <start>
== Sub
😀 @end. #link(<start>)[home]
#import "module.typ": value
#include "parts/end.typ"
@module
''', 'parts/end.typ': '= Finish <end>', 'module.typ': '= Not inserted <module>'})
        graph = self.graph()
        links = edges(graph)
        self.assertIn(('Title','contains','Sub'), links)
        self.assertIn(('Title','contains','start'), links)
        self.assertIn(('Sub','includes','parts/end.typ'), links)
        self.assertIn(('Sub','includes','module.typ'), links)
        self.assertIn(('Sub','links','start'), links)
        self.assertIn(('Sub','links','end'), links)
        self.assertNotIn(('Sub','links','module'), links)
        self.assertEqual(graph['metadata']['unresolved'], 1)
        self.assertIn((3,5), [(e['line'],e['column']) for e in graph['links'] if e['relation']=='links'])

    def test_asciidoc(self):
        """Cross-file fragments resolve against the specified sibling only."""
        self.step({'index.asciidoc': '= Book\n[[intro]]\n== Start\n<<intro>> xref:a/other.adoc#intro[other]\n'
                   'xref:a/other.adoc[]\ninclude::page.asc[]\n<<_more>>',
                   'a/other.adoc': '[#intro]\n= Hello', 'page.asc':'More\n----\n'})
        graph = self.graph()
        links = edges(graph)
        self.assertIn(('Start','includes','page.asc'), links)
        self.assertIn(('Start','links','More'), links)
        self.assertIn(('Start','links','a/other.adoc'), links)
        self.assertEqual(links.count(('Start','links','intro')), 2)
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_rst(self):
        """Preserve title position and normalize case in names, including direct includes."""
        self.step({'main.rst': 'Start\r\n=====\r\n.. include:: part.rest\r\n\r\nSub\r\n---\r\n'
                   'start_ and :ref:`jump <tag>` and `lower case`_.\r\n',
                   'part.rest': '.. _TAG:\n\nLower  Case\n===========\n'})
        graph = self.graph()
        self.assertIn('main.rst:1:1',[n['id'] for n in graph['nodes'] if n['name']=='Start'])
        links = edges(graph)
        for link in [('Start','includes','part.rest'), ('Start','contains','Sub'), ('Sub','links','Start'),
                     ('Sub','links','TAG'), ('Sub','links','Lower  Case')]:
            self.assertIn(link, links)
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_org(self):
        """Local heading, property and explicit targets plus file search links."""
        self.step({'main.org': '* Title\n:PROPERTIES:\n:CUSTOM_ID: intro\n:END:\n** Sub\n'
                   '[[#intro]] [[*Title][home]] [[file:part.org::#end][go]]\n'
                   '#+INCLUDE: "part.org"\n[[spot]]',
                   'part.org': '* Other\n:CUSTOM_ID: end\n<<spot>>'})
        graph = self.graph()
        links = edges(graph)
        for name in ('intro','Title','end','spot'):
            self.assertIn(('Sub','links',name), links)
        self.assertIn(('Sub','includes','part.org'), links)
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_namespace_collisions(self):
        """Typed Org links disambiguate a heading and a property with identical names."""
        self.step({'toc.org': '* Same\n:CUSTOM_ID: Same\n* Next\n[[#Same]] [[*Same]]',
                   'doc.rst': 'Title\n=====\n:doc:`jump <guide>`\n',
                   'guide.rst': 'Guide\n=====\n', 'a.typ': '= Tight<anchor>\n@anchor'})
        graph = self.graph()
        targets = {link['target'] for link in graph['links'] if link['source'].startswith('toc.org:3:')
                   and link['relation']=='links'}
        self.assertEqual(targets, {'toc.org:1:3', 'toc.org:2:13'})
        self.assertIn(('Title','links','guide.rst'), edges(graph))
        self.assertIn(('Tight','links','anchor'), edges(graph))
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_inert(self):
        """Never turn comments, code samples, external links or escaping paths into facts."""
        self.step({'a.typ': '// <ignore>\n/* /* <ignore> */ @ghost */\n```\n= ignore\n@ghost\n```\n'
                   '#include "../ghost.typ"\n#let a = "<ignore>"',
                   'b.adoc': '// <<ghost>>\n////\n[[ignore]]\n////\n[source]\n----\n= ignore\n<<ghost>>\n----\n'
                   '`<<ghost>>`\nxref:https://example.org/a.adoc#x[]',
                   'c.rst': '.. comment\n   ghost_\n\n.. code-block:: rst\n\n   .. _ignore:\n\n'
                   'Hello::\n\n   ghost_\n\n``ghost_``',
                   'd.org': '#+BEGIN_SRC txt\n* ignore\n[[ghost]]\n#+end_src\n# [[ghost]]\n'
                   '* COMMENT ignore\n** ignore\n[[ghost]]\n* End\n~[[ghost]]~ [[https://example.org]]'})
        graph = self.graph()
        self.assertEqual([n['name'] for n in graph['nodes'] if n['kind'] in ('anchor','heading')],['End'])
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_delta_ambiguity(self):
        """Introducing and deleting a second target must rebind an unchanged consumer."""
        self.flags=['--incremental','--segmented','--semantic']
        self.step({'main.typ':'= Main\n@destination\n#include "a.typ"\n#include "b.typ"',
                   'a.typ':'<destination>', 'b.typ':'', 'other.typ':'<destination>'})
        link=('Main','links','destination')
        self.assertIn(link, edges(self.graph()))
        self.step({'b.typ':'<destination>'})
        self.assertNotIn(link, edges(self.graph()))
        self.step({'a.typ':None})
        targets=[e['target'] for e in self.graph()['links'] if e['relation']=='links']
        self.assertEqual(targets,['b.typ:1:2'])


def corpus(folder):
    """Check four upstream source identities and the frozen structural totals."""
    expected = {
        'guide.adoc': ('7e8e0e61a5299e1d546c89784cee35138b8773303e8b599a9d53a3c36e26d288', 36),
        'guide.org': ('02b78e310a4a97bfc813c320dc2df386b73883aa902a7f8b87c7b3aad0e3e4a6', 1000),
        'guide.rst': ('e9b5f55a7c57b170a7894de6aa0a5e852af83316fab028108a74c01e7cdfc146', 6),
        'hello.typ': ('59fa08639292d40bb418554d8ddd6bd6416a2a1f32f76294a7bf7f27f4b6d384', 25),
    }
    files = {}
    for name, (digest, _) in expected.items():
        data = (folder/name).read_bytes()
        if sha256(data).hexdigest()!=digest:
            raise ValueError('source mismatch '+name)
        files[name] = data.decode('utf-8')
    case = TechnicalDocuments()
    case.setUp()
    try:
        case.flags = ['--semantic','--incremental','--segmented','--probabilistic']
        case.step(files)
        graph = case.graph()
        totals = Counter(n['file'] for n in graph['nodes'] if n['kind']=='heading')
        case.assertEqual(totals, {name: count for name, (_, count) in expected.items()})
        case.assertEqual(Counter(e['relation'] for e in graph['links']), {'contains':1082,'links':4})
        print(graph['metadata'])
    finally:
        case.doCleanups()


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    if len(sys.argv)==3:
        corpus(Path(sys.argv[2]))
    unittest.main(argv=sys.argv[:1])
