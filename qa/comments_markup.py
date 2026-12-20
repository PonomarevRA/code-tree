"""Comment boundaries in document graphs, through cold and incremental ingestion."""
import sys
import unittest

import stream
from cache_check import rows
from stream import invoke


class DocumentComments(unittest.TestCase):
    setUp = stream.Streaming.setUp

    def scan(self, changes):
        """
        Apply changes and verify the graph and fact cache against a fresh build.

        Return the export only if no hidden text survived as a fact or parser error.
        """
        self.flags = ['--semantic', '--incremental']
        stream.Streaming.step(self, changes)
        graph = invoke(stream.BINARY, 'export', self.snapshot)
        self.assertFalse(any(p['errors'] for p in graph['metadata']['providers'].values()))
        self.assertNotIn('BODY_MARKER', str(graph))
        for record in rows(self.snapshot):
            self.assertNotIn(b'BODY_MARKER', record)
        return graph

    def test_markdown_paths(self):
        """Keep anchors, balanced paths and titles separate from indented code."""
        source = ('# C# ###\n    ```\n[doc](a(b).md "title )")\n'
                  '\t[hidden](ghost.md)\nTitle\n=\n[go](<two words.md#work>)')
        self.scan({'a(b).md':'# API', 'two words.md':'# Work', 'ghost.md':'# Ghost'})
        graph = self.scan({'docs.md':source})
        headings = [n['name'] for n in graph['nodes'] if n['file']=='docs.md' and n['kind']=='heading']
        self.assertEqual(headings, ['C#', 'Title'])
        links = [(e['name'],e['line'],e['column']) for e in graph['links'] if e['relation']=='links']
        self.assertCountEqual(links,[('a(b).md',3,7),('two words.md#work',7,7)])

    def test_yaml_flow_aliases(self):
        """A flow merge can reference two anchors without linking quoted lookalikes."""
        self.scan({'test.yml':'a: &a 1\nb: &b 2'})
        source = 'a: &a 1\nb: &b 2\nc: &c 3\nnode:\n  <<: [*a, *b]\nitems: ["*c", [*b], *a] # *c'
        graph = self.scan({'test.yml':source})
        uses = [(e['name'],e['line'],e['column']) for e in graph['links'] if e['relation']=='uses']
        self.assertCountEqual(uses,[('a',5,9),('b',5,13),('a',6,22)])

    def test_markdown(self):
        """
        Preserve code literals, heading fragments and UTF-16 columns after HTML comments.
        """
        self.scan({'note.md': '# Real\n', 'dest.md': '[back](note.md#real)'})
        tail = 'text <!-- 😀 " [x](hide.md) --> [go](dest.md)'
        lines = ['# Real <!-- BODY_MARKER -->', '<!--', '# BODY_MARKER', '[x](hide.md)',
                 '```', '    -->', '~~~', '<!--', '~~~', '`` ` <!-- ``', tail]
        graph = self.scan({'note.md': '\r\n'.join(lines)})
        headings = [n['name'] for n in graph['nodes'] if n['kind'] == 'heading']
        self.assertEqual(headings, ['Real'])
        links = [edge for edge in graph['links'] if edge['relation'] == 'links']
        self.assertCountEqual([edge['name'] for edge in links], ['dest.md', 'note.md#real'])
        edge = next(edge for edge in links if edge['name'] == 'dest.md')
        column = len(tail.split('dest.md')[0].encode('utf-16-le')) // 2 + 1
        self.assertEqual((edge['line'], edge['column']), (len(lines), column))
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_helm(self):
        """
        Embedded closing braces cannot expose template actions inside comments or strings.
        A YAML hash still permits evaluation of the following Go template.
        """
        path = 'templates/page.tpl'
        self.scan({'values.yaml': 'ok: 1\n', path: '{{ .Values.ok }}'})
        text = ('{{- /* {{ .Values.x }}\n {{ define "BODY_MARKER" }} */ -}}\n'
                '{{ "}} {{ .Values.BODY_MARKER }}" }}'
                '{{ `}} {{ .Values.BODY_MARKER }}` }}\n'
                r'{{ include "name\"withquote" . }}'
                '# {{ .Values.ok }}')
        graph = self.scan({path: text})
        reads = [(e['name'], e['line']) for e in graph['links'] if e['relation'] == 'reads']
        self.assertEqual(reads, [('ok', 4)])

    def test_yaml(self):
        """
        Isolate identically named anchors on both sides of a commented boundary.
        """
        source = 'first: &a 1\n---\nsecond: &a 2\nother: *a\n'
        self.scan({'file.yml': source})
        graph = self.scan({'file.yml': source.replace('---', '--- # BODY_MARKER')})
        uses = [e['target'] for e in graph['links'] if e['relation'] == 'uses']
        self.assertEqual(uses, ['file.yml:3:1'])

    def test_liquid(self):
        """
        Only the outermost endcomment restores template execution, including after raw.
        """
        self.scan({'page.liquid': '', 'snippets/ok.liquid': 'text'})
        nested = ('{%- comment -%}{% comment %}{% endcomment %}'
                  '{% render "BODY_MARKER" %}{% raw %}{% endcomment %}{% endraw %}'
                  '{% assign BODY_MARKER = 2 %}{% endcomment %}')
        for content in (nested, '{# literal text', '{% # " BODY_MARKER %}'):
            graph = self.scan({'page.liquid': content + "{% render 'ok' %}"})
            self.assertEqual([e['name'] for e in graph['links']], ['ok'])

        multiline = "{% liquid\n  # don't render BODY_MARKER\n  render 'ok'\n%}"
        graph = self.scan({'page.liquid': multiline})
        self.assertEqual([e['name'] for e in graph['links']], ['ok'])

    def test_handlebars(self):
        """
        Support independent whitespace controls around a long comment containing partials.
        """
        self.scan({'partials/ok.hbs': 'x', 'page.hbs': '{{> ok }}'})
        for left, right in [('~', ''), ('', '~'), ('~', '~')]:
            comment = "{{" + left + "!-- don't {{> hidden }} {{> BODY_MARKER }} --" + right + "}}"
            graph = self.scan({'page.hbs': comment + '{{> ok }}'})
            self.assertEqual([e['name'] for e in graph['links']], ['ok'])


if __name__ == '__main__':
    stream.BINARY, = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
