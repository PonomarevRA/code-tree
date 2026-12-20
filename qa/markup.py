"""HTML/CSS candidate links. The test only sends data to Code Tree."""
from pathlib import Path
import sys
import unittest

TEST_CASES = {
    'markup': {
        'page.html': '<link rel="stylesheet" href="style.css">\n<p class="note">Hi</p>',
        'style.css': '.note { color: navy; }',
    },
}


class Markup(unittest.TestCase):
    """Compare both index and graph against a fresh build after each edit."""

    def setUp(self):
        """Reuse the existing CLI harness without side effects on fixture import."""
        import stream
        stream.BINARY = BINARY
        self.api = stream
        stream.Streaming.setUp(self)

    def step(self, files):
        """Inspect relations and ensure marker text stays out of compressed facts."""
        from cache_check import rows
        self.activity = self.api.Streaming.step(self, files)
        self.graph = self.api.invoke(BINARY, 'export', self.snapshot)
        self.assertNotIn('BODY_MARKER', str(self.graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'BODY_MARKER', row)
        names = {n['id']:n['name'] for n in self.graph['nodes']}
        return sorted((names[e['source']], e['relation'], names[e['target']]) for e in self.graph['links'])

    def test_fixture(self):
        """Require an explicit HTML-to-CSS dependency."""
        self.assertEqual(self.step(TEST_CASES['markup']), [('p', 'uses', '.note')])
        self.assertEqual(self.graph['metadata']['providers'], {'native-markup': {'files': 2, 'errors': 0}})

    def test_duplicates(self):
        """Normalize repeated links and class names, but keep separate elements."""
        html = """<div title="1 > 0" class='ok ok' ID=hero></div>
<link rel=stylesheet href="../style.css?BODY_MARKER">
<LINK HREF='../src/../style.css#test' REL="STYLESHEET">
<p class="ok"></p>"""
        css = '.ok, .ok:hover {color:#fff} @media screen { #hero.ok {width:2em} }'
        self.assertEqual(self.step({'sub/page.htm': html, 'style.css': css}),
                         [('div','uses','#hero'), ('div','uses','.ok'), ('p','uses','.ok')])
        self.assertEqual(self.graph['metadata']['nodes'], 4)
        self.assertEqual(self.graph['metadata']['unresolved'], 0)

    def test_opaque(self):
        """Comments, raw text, CSS properties and excluded selectors cannot supply links."""
        html = """<!-- <p class='BODY_MARKER'> -->
<script>const view = "<div class='BODY_MARKER'>";</ScRiPt>
<textarea><p id='BODY_MARKER'></textarea>
<style>.BODY_MARKER {color:red}</style>
<link href="a.css" rel="stylesheet">
<i id="fff" class="fake neg"></i>"""
        css = """/* .BODY_MARKER {} */ .real:not(.neg)[title='.fake'] {
            color: #fff; content: '.BODY_MARKER {}'; background:url('img.fake');
        }"""
        self.assertFalse(self.step({'d.html':html, 'a.css':css}))
        self.assertEqual({n['name'] for n in self.graph['nodes']}, {'.real', 'i'})

    def test_boundaries(self):
        """No fallback from remote or unlinked sheets, absolute paths or base URLs."""
        files = {'s.css':'.note {}'}
        for index, link in enumerate(['', '<link rel="preload" href="s.css">',
                '<link rel=stylesheet href="//cdn/s.css">', '<link rel=stylesheet href="/s.css">',
                '<link rel=stylesheet href="https://host/s.css">', '<link rel=stylesheet href="../s.css">',
                '<base href="https://host/"><link rel=stylesheet href="s.css">']):
            files[f'p{index}.html'] = link + '<p class=note></p>'
        self.assertFalse(self.step(files))
        self.assertEqual(self.graph['metadata']['unresolved'], 0)

    def test_delta(self):
        """Adding and removing selector definitions must invalidate previous HTML sites."""
        self.assertFalse(self.step({'p.html':'<link rel=stylesheet href=s.css><i class=x>',
                                    'other.css':'.x {}'}))
        self.assertEqual(self.step({'s.css':'.x {}'}), [('i','uses','.x')])
        self.assertEqual((self.activity['parsed'], self.activity['rebound'], self.activity['reused']), (1,2,1))
        self.assertFalse(self.step({'s.css':'.X {}'}))
        self.assertEqual(self.step({'s.css':'@supports (display: grid) { .x {} }'}), [('i','uses','.x')])
        self.assertFalse(self.step({'s.css':None}))

    def test_truncated(self):
        """Discard partial records after unterminated regions."""
        self.assertFalse(self.step({'a.css':'.x{} /* BODY_MARKER', 'p.html':'<div id=x><!-- BODY_MARKER'}))
        self.assertEqual(self.graph['metadata']['providers']['native-markup']['errors'], 2)
        self.assertFalse(self.graph['nodes'])

    def test_id_and_position(self):
        """One ID cannot create two uses. The remaining site uses UTF-16 coordinates."""
        html = '<link rel=stylesheet href=s.css>\r\n<p id="a b"></p>\r\n😀<b id="a"></b>'
        self.assertEqual(self.step({'s.css':'#a{} #b{}', 'p.html':html}), [('b','uses','#a')])
        site = self.graph['links'][0]
        self.assertEqual((site['line'], site['column']), (3, 10))


if __name__ == '__main__':
    BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
