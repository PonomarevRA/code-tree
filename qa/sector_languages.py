"""Native industry plugins, with synthetic data only."""
from pathlib import Path
import sys
import tempfile
import unittest
from cache_check import rows
from language_plugins import artifacts, FLAGS
from stream import frames, invoke

JBC = {
    'app.jbc': r'''PROGRAM MAIN
* SUBROUTINE FAKE
REM CALL FAKE()
! CALL FAKE
PRINT "CALL FAKE()"; PRINT \CALL FAKE()\; CALL 'POST.TXN'("a,b", REC<1,2>)
if OK then call POST.TXN(F(1,2), B[1,2]) ELSE CALL @DYNAMIC()
PRINT A // comment; CALL FAKE
CALL FAKE-NAME()
''',
    'post.jbc': 'SUBROUTINE POST.TXN(A,B)\nRETURN\n',
}
PADIS = {
    'exchange.padis': "UIB+X'\r\nUIH+RESREQ:D:00A:UN+A'\r\nTVL+DATA'TVL+DATA'UIT+A+4'\r\n"
                      "UIH+RESRSP:D:22A:UN+B'\r\nTVL+DATA'IFT+X?'TVL+Y'UIT+B+4'UIZ+X'",
    'custom.padis': "UNA*;.! ~UIH;RESREQ*D*00A*UN;R~TVL;A!~TIF;B~UIT;R;3~",
    'report.padis': "UNB+X'UNH+REF+PNRGOV:21:1:IA'ZZZ+IGNORED'TIF+DATA'SSR+DATA'UNT+5+REF'UNZ+X'",
}
MT = {
    'example.mt103': '{1:TEST}{2:I103TEST}{3:{108:TEST}}{4:\r\n:20:TEST\r\n:32A:TEST\r\n'
                     ':59:TEST\r\nDATA :50A:TEST\r\n:71F:TEST\r\n:71F:TEST\r\n-}{5:{CHK:TEST}}',
    'bare.mt103': ':20:TEST\n:32A:TEST\n:59:TEST',
}


class Sector(unittest.TestCase):
    def setUp(self):
        """Publish each test to independent snapshot directories."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)/'base'
        self.next = self.base.parent/'next'

    def build(self, files, target=None):
        """Use the same plugin set for full imports, updates and cold checks."""
        target = target or self.base
        invoke(CLI, 'stream', target, *FLAGS, '--docs', '--jobs', '3', *PLUGINS,
               data=b''.join(frames(files)))
        return invoke(CLI, 'export', target)

    def test_jbase(self):
        """Quoted and direct external calls bind across files by exact name and arity."""
        graph = self.build(JBC)
        self.assertEqual(graph['metadata']['unresolved'], 0)
        self.assertEqual([n['signature'] for n in graph['nodes'] if n['kind']!='module'],
                         ['MAIN(0)', 'POST.TXN(2)'])
        self.assertEqual([(e['source'], e['target'], e['line']) for e in graph['links']],
                         [('app.jbc:1:9', 'post.jbc:1:12', i) for i in (5, 6)])

    def test_booking(self):
        """Repeated segments belong to the correct message even with custom UNA separators."""
        graph = self.build(PADIS)
        owners = {n['id']:n['name'] for n in graph['nodes'] if n['kind']=='message'}
        self.assertEqual(len(owners), 4)
        links = graph['links']
        self.assertTrue(all(e['relation']=='user-padis:has-segment' for e in links))
        self.assertEqual(len({e['target'] for e in links}), 7)
        self.assertCountEqual([(owners[e['source']], e['name']) for e in links],
                              [('RESREQ','TVL')]*3+[('RESRSP','TVL'), ('RESRSP','IFT'),
                                                    ('PNRGOV','TIF'), ('PNRGOV','SSR')])

    def test_pnr(self):
        """Interline service lines contain sensitive free text and recipient identifiers."""
        body = ('>SSR CTCE ZZ HK1/SENTINEL\r\nOSI YY SENTINEL SSR CTCE ZZ HK1\r\n'
                'SSR WXYZ XX HK1/TEST\nSSR DOCS XXX HK1/SENTINEL\n/// SENTINEL\n'
                'SSR DOCS YY HK1/SENTINEL\nOSI AA\nIGNORE SSR CTCE YY HK1')
        graph = self.build({'request.pnr': body})
        names = {n['id']:n['name'] for n in graph['nodes']}
        self.assertCountEqual([(names[e['source']],e['relation'],e['name']) for e in graph['links']],
                              [('SSR','user-pnr:addresses','specific')]*2+[
                                  ('SSR','user-pnr:requests','CTCE'), ('SSR','user-pnr:requests','DOCS'),
                                  ('SSR','user-pnr:addresses','all'), ('OSI','user-pnr:addresses','all')])
        self.assertFalse(set(names.values()) & {'ZZ','XX','WXYZ','AA'})
        self.assertNotIn('SENTINEL', str(graph))
        for name, data in artifacts(self.base).items():
            self.assertNotIn(b'SENTINEL', data, name)

    def test_mt103(self):
        """Field names are structural, repeated tags retain distinct targets."""
        graph = self.build(MT)
        links = graph['links']
        self.assertEqual(len({e['target'] for e in links}), 8)
        self.assertTrue(all(e['relation']=='user-mt103:has-field' for e in links))
        for e in links:
            self.assertEqual(e['target'].split(':')[0], e['source'].split(':')[0])
        self.assertCountEqual([e['name'] for e in links], ['20','32A','59','71F']*2)
        self.assertEqual([e['name'] for e in links if e['source'].startswith('example.mt103:')],
                         ['20','32A','59','71F','71F'])

    def check_private(self, folder):
        """Scan all files and also the decoded per-file cache, including compressed rows."""
        graph = invoke(CLI, 'export', folder)
        self.assertEqual(len(graph['links']), 5)
        self.assertEqual(invoke(CLI, 'profile', folder)['profiles'], [])
        self.assertNotIn('SENTINEL', str(graph))
        for name, data in artifacts(folder).items():
            self.assertNotIn(b'SENTINEL', data, name)
        records = list(rows(folder))
        self.assertEqual(len(records), 4)
        for record in records:
            self.assertNotIn(b'SENTINEL', record)

    def test_private(self):
        """Check both generations, including a payload which resembles documentation."""
        files = {
            'x.jbc': '/// SENTINEL\nPROGRAM MAIN\nPRINT "SENTINEL"',
            'x.padis': "UNH+SENTINEL+PNRGOV:21:1:IA'TIF+SENTINEL'UNT+3+SENTINEL'",
            'x.mt103': ':20:SENTINEL\n/// SENTINEL\n:59:SENTINEL',
            'x.pnr': '/// SENTINEL\nSSR DOCS ZZ HK1/SENTINEL',
        }
        self.build(files)
        self.check_private(self.base)
        archive = self.base.parent/'test.cta'
        invoke(CLI, 'stream', archive, *FLAGS, '--docs', *PLUGINS, '--archive',
               data=b''.join(frames(files)))
        for generation in (1, 2):
            if generation == 2:
                files['x.mt103'] = ':20:SENTINEL2\n/// SENTINEL2\n:59A:SENTINEL2'
                invoke(CLI, 'archive-update', archive, *PLUGINS, data=b''.join(frames(files)))
            dest = self.base.parent/str(generation)
            actual = invoke(CLI, 'unpack', archive, dest)
            self.assertEqual(actual['generation'], generation)
            self.assertNotIn(b'SENTINEL', archive.read_bytes())
            self.check_private(dest)

    def test_rebind(self):
        """Mix a V1 grammar with V2, change an arity and reorder local field IDs."""
        files = JBC | PADIS | MT | {'old.gram':'start: item\nitem: NAME'}
        initial = self.build(files)
        self.assertIn('user-peg', initial['metadata']['providers'])
        delta = {'post.jbc': 'SUBROUTINE POST.TXN(A)\n',
                 'bare.mt103': ':20:TEST\n:59:TEST\n:32A:TEST',
                 'report.padis': "UNH+REF+PNRGOV:21:1:IA'SSR+X'TIF+Y'UNT+4+REF'"}
        invoke(CLI, 'update', self.base, self.next, *PLUGINS, data=b''.join(frames(delta)))
        cold = self.base.parent/'cold'
        expected = self.build(files | delta, cold)
        self.assertEqual(expected['metadata']['unresolved'], 2)
        self.assertEqual(artifacts(cold), artifacts(self.next))

    def test_atomicity(self):
        """Bad delimiters, wrong references and truncated text must abort publication."""
        self.build(PADIS | MT)
        original = artifacts(self.base)
        for bad in [
            "UIH+RESREQ:D:00A:UN+A'TVL+X'UIT+B+3'",
            "UNH+X+PNRGOV:21:1:IA'TIF+Y'UNT+4+X'",
            "UNH+X+PNRGOV:21:1:IA'TIF+Y'UNT+3+X?'",
            "UNH+X+OTHER:1:0:IA'UNT+2+X'",
            "UIH+RESRSP:D:22A:UN+A'UNT+2+A'",
            "UNA+++? '", "{2:I202TEST}{4:\n:20:TEST\n-}", "{4:\n:20:TEST", "{4:\n:59:X\n-}{5:{",
        ]:
            key = 'bare.mt103' if bad.startswith('{') else 'report.padis'
            with self.subTest(message=bad):
                invoke(CLI, 'update', self.base, self.next, *PLUGINS,
                       data=b''.join(frames({key:bad})), fail=True)
                self.assertFalse(self.next.exists())
                self.assertEqual(artifacts(self.base), original)


if __name__ == '__main__':
    CLI, folder = sys.argv[1:]
    PLUGINS = tuple(arg for name in ('jbc','padis','mt103','pnr','peg')
                    for arg in ('--plugin', Path(folder)/(name+'.so')))
    unittest.main(argv=sys.argv[:1])
