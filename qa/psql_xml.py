"""Native psql control flow and XML prolog checks without running either language."""
import sys
import unittest

import stream


class PsqlXml(unittest.TestCase):
    """Verify each incremental snapshot against an independent clean rebuild."""

    setUp = stream.Streaming.setUp

    def graph(self, files):
        """Keep unknown XML on the ordinary inference path."""
        self.flags = ['--infer']
        stream.Streaming.step(self, files)
        return stream.invoke(stream.BINARY, 'export', self.snapshot)

    def test_query_after_client_command(self):
        """Preserve statements across psql commands and filter unavailable targets."""
        source = r"""BEGIN;
CREATE TABLE x(id int);
PREPARE TRANSACTION 'one';
SELECT * FROM x;
COMMIT PREPARED 'one';
\d x
SELECT * FROM x;
\d+ x
INSERT INTO x VALUES (1);
\c -
SELECT * FROM x;
\connect next_db
SELECT * FROM x;
"""
        graph = self.graph({'client.sql': source.replace('\n', '\r\n')})
        self.assertEqual([n['line'] for n in graph['nodes']], [2, 4, 7, 9, 11, 13])
        self.assertEqual(sorted(e['line'] for e in graph['links']), [7, 9, 11])
        self.assertNotIn('next_db', str(graph))

    def test_branches(self):
        """Ignore unbalanced dead SQL, keep nested branches and inline coordinates."""
        source = r'''CREATE TABLE live(id int);
\if true
  \if OFF
    CREATE TABLE phantom(id int);
  \elif yes
    SELECT * FROM live;
  \else
    (bogus
  \endif
\else
  \! ignored \endif
  SELECT * FROM phantom;
\endif
SELECT \if false \\ (bogus \else \\ 42 \endif \\ FROM live;
SELECT
  \if 1
    42
  \else
    (bogus
  \endif
  FROM live;
'''
        graph = self.graph({'a.sql': source.replace('\n', '\r\n')})
        self.assertEqual([n['line'] for n in graph['nodes']], [1, 6, 14, 15])
        self.assertEqual([(e['line'], e['name']) for e in graph['links']],
                         [(6, 'live'), (14, 'live'), (21, 'live')])
        self.assertEqual(graph['links'][1]['column'], source.splitlines()[13].index('live') + 1)
        rejected = self.graph({'a.sql': source.replace('\\elif yes', '\\elif no')})
        self.assertEqual(rejected['metadata']['providers']['native-sql']['errors'], 1)
        self.assertFalse(rejected['nodes'])

    def test_opaque_commands(self):
        """Neither SQL literals nor psql command arguments may select a branch."""
        graph = self.graph({'a.sql': r'''\if true
\echo '\else'
SELECT '\endif', $$\else$$; /* \if false */
-- \else
SELECT 7 \g
SELECT 9;
\endif
'''})
        self.assertEqual([n['line'] for n in graph['nodes']], [3, 5, 6])

    def test_shell_before_condition(self):
        """Shell arguments cannot turn a script into a conditional block."""
        graph = self.graph({'a.sql': '\\! echo \\if false\nSELECT 1;\nSELECT 2;'})
        self.assertEqual(graph['metadata']['providers']['native-sql']['errors'], 0)
        self.assertEqual([n['line'] for n in graph['nodes']], [2, 3])

    def test_outer_dynamic_condition(self):
        """A later literal must not erase an unknown parent or its earlier SQL."""
        for body in ['\\if true\nSELECT 1;\nSELECT 2;\n\\endif',
                     'SELECT 1;\n\\if false\n\\endif']:
            with self.subTest(body=body):
                source = '\\if :cond\n' + body + '\n\\else\nSELECT 3;\n\\endif\nSELECT 4;'
                graph = self.graph({'a.sql': source})
                self.assertEqual(graph['metadata']['providers']['native-sql']['errors'], 1)
                self.assertFalse(graph['nodes'])

    def test_unknown(self):
        """Preserve dynamic-only scans and reject uncertain SQL in literal mode."""
        original = r'''SELECT 1 \gset
\if :skip_test
\quit
\endif
SELECT 2;'''
        graph = self.graph({'a.sql': original})
        self.assertEqual([n['line'] for n in graph['nodes']], [1])
        for tail in ['\\if true\nSELECT 4;', '\\if :flag\nSELECT 1;\n\\endif',
                     '\\if false\n(bogus\n\\else\nSELECT (4;\n\\endif']:
            with self.subTest(tail=tail):
                graph = self.graph({'a.sql': '\\if yes\nSELECT 3;\n\\endif\n' + tail})
                self.assertEqual(graph['metadata']['providers']['native-sql']['errors'], 1)
                self.assertFalse(graph['nodes'])

    def test_internal_subset(self):
        """A DTD is opaque, even if a quoted entity contains fake template tags."""
        source = '''<?xml version="1.0"?>
<!DOCTYPE xsl:stylesheet [
  <!-- author's ]> -->
  <!ENTITY % lib SYSTEM "https://example.invalid/never">
  %lib;
  <!ENTITY fake ']> <xsl:template name="ghost"/>'>
]>
<xsl:stylesheet xmlns:xsl="http://www.w3.org/1999/XSL/Transform">
  <xsl:template name="leaf"/>
  <xsl:template name="entry"><xsl:call-template name="leaf"/>&fake;</xsl:template>
</xsl:stylesheet>'''
        graph = self.graph({'doc.xsl': source})
        self.assertNotIn('ghost', str(graph))
        self.assertNotIn('example.invalid', str(graph))
        self.assertEqual([(n['line'], n['column']) for n in graph['nodes'] if n['name'] == 'leaf'],
                         [(9, 23)])
        self.assertEqual([(e['name'], e['line']) for e in graph['links'] if e['relation'] == 'calls'],
                         [('leaf', 10)])

    def test_xml_fallback(self):
        """Retain successful embedded declarations and abstain on a CSS wrapper."""
        wrapper = """<!-- docbook's stylesheet -->
<!DOCTYPE style [<!ENTITY css SYSTEM "stylesheet.css">]>
<style>&css;</style>"""
        graph = self.graph({'wrap.xml': wrapper, 'broken.xml': wrapper.replace('</style>', '</bad>'),
                            'code.xml': '<?xml version="1.0"?>\n<doc>\nfn leaf(){leaf();}\n</doc>'})
        self.assertEqual(graph['metadata']['inference'], dict(abstained=1, rejected=1, recognized=1))
        self.assertEqual([(n['file'], n['name']) for n in graph['nodes']], [('code.xml', 'leaf')])

    def test_malformed(self):
        """Do not publish partial facts from repeated or unterminated declarations."""
        files = ['<!DOCTYPE a [<!ENTITY x "cut>]><a/>', '<!DOCTYPE a []><b/>',
                 '<!DOCTYPE a []><!DOCTYPE a []><a/>', '<a><!DOCTYPE a []></a>',
                 '<!DOCTYPE a SYSTEM "file:///never"><a/>', '<!-- cut<a/>']
        graph = self.graph({f'{i}.xsl': value for i, value in enumerate(files)})
        self.assertEqual(graph['metadata']['providers']['native-xslt']['errors'], len(files))
        self.assertFalse(graph['nodes'])


if __name__ == '__main__':
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
