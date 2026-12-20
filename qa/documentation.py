"""Opt-in metadata for named declarations. Never infer graph edges from comments."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from stream import invoke, frames


class Documentation(unittest.TestCase):
    def setUp(self):
        """Keep each test independent of cached snapshots."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def stream(self, target, files, *flags):
        """Send full contents once and read only the emitted snapshots."""
        folder = self.root/target
        invoke(CLI,'stream',folder,*flags,data=b''.join(frames(files)))
        return folder

    def docs(self, folder):
        """Join sidecar records by all graph coordinates, never name alone."""
        graph = invoke(CLI,'export',folder)
        ids = {(n['file'],n['line'],n['column'],n['name']) for n in graph['nodes']}
        rows = []
        for line in (folder/'docs.ndjson').read_text().splitlines():
            row = json.loads(line)
            self.assertIn((row['file'],row['line'],row['column'],row['name']),ids)
            rows.append(row)
        return rows

    def test_opt_in(self):
        """Native builds encode no comment text unless explicitly requested."""
        files = {'lib.ts':'/** A_SAMPLE_COMMENT. */\nfunction f(){ return 1; }'}
        off = self.stream('off',files,'--index')
        self.assertFalse((off/'docs.ndjson').exists())
        for name in ('graph.ctg','facts.cti'):
            self.assertNotIn(b'A_SAMPLE_COMMENT',(off/name).read_bytes())
        on = self.stream('on',files,'--docs')
        self.assertEqual(self.docs(on)[0]['summary'],'A_SAMPLE_COMMENT.')
        for name in ('nodes','links'):
            self.assertEqual(invoke(CLI,'export',on)[name],invoke(CLI,'export',off)[name])

    def test_comment_forms(self):
        """Cover XML, JSDoc, Swift, Python-style hashes and inferred functions."""
        files = {
            'Doc.cs':'class Doc {\r\n/// <summary>Привет "😀"</summary>\r\n'
                     '/// <param name="x">Аргумент</param>\r\n/// <returns>Число</returns>\r\n'
                     'public int Inc(int x){return x+1;}\r\n}',
            'calc.ts':'/** First line\n * and another\n * @param {number} [n=1] - Amount\n'
                      ' * in metres\n * @returns {number} Size\n */\nfunction calc(n:number){return n;}',
            'main.py':'# Greeting\n# :param who: Your name\ndef greet(who): return who',
            'src.swift':'/// Format.\n/// - Parameter s: Input\n/// - Returns: Output\nfunc show(s: String) -> String { return s }',
            'input.mystery':'// Initial docs\n// @param x Content\nfn use(x){ return x; }',
            'unit.c':'/** Native C */\nint bump(int n) { return n+1; }\n'
                     '#if 0\n/// OFF_BRANCH\nint skip(int n){return n;}\n#endif\n'
        }
        folder = self.stream('on',files,'--semantic','--docs','--infer')
        rows = {row['name']:row for row in self.docs(folder)}
        self.assertEqual(set(rows),{'Inc','calc','greet','show','use','bump'})
        self.assertEqual(rows['Inc']['summary'],'Привет "😀"')
        self.assertEqual(rows['Inc']['params'],{'x':'Аргумент'})
        self.assertEqual(rows['Inc']['returns'],'Число')
        self.assertEqual(rows['calc']['summary'],'First line and another')
        self.assertEqual(rows['calc']['params'],{'n':'Amount in metres'})
        self.assertEqual(rows['calc']['returns'],'Size')
        self.assertEqual(rows['greet']['params'],{'who':'Your name'})
        self.assertEqual(rows['show']['params'],{'s':'Input'})
        self.assertEqual(rows['show']['returns'],'Output')
        self.assertEqual(rows['use']['params'],{'x':'Content'})
        self.assertEqual(rows['bump']['summary'],'Native C')

    def test_inline(self):
        """Parse compact one-line documentation and keep parameter names unique."""
        files = {'app.java':'class App {\n/** Add. @param x Value @returns Result */\n'
                            'int add(int x){return x+1;}\n}'}
        rows = self.docs(self.stream('on',files,'--docs'))
        self.assertEqual(rows[0]['summary'],'Add.')
        self.assertEqual(rows[0]['params'],{'x':'Value'})
        self.assertEqual(rows[0]['returns'],'Result')

    def test_boundaries(self):
        """One leading block cannot leak into another function or include a body."""
        files = {'app.js':'/// unrelated\n\nfunction a() { return "NEVER_COPY"; }\n'
                          '/// ignored\nconst other = "private";\nfunction b(){}\n'
                          '/// keep\nfunction c(){} function d(){}\n'}
        rows = self.docs(self.stream('on',files,'--docs'))
        self.assertEqual([(r['name'],r['summary']) for r in rows],[('c','keep')])
        self.assertNotIn('NEVER_COPY',str(rows))

    def test_docstrings(self):
        """A multiline header and decorator must not alter the selected suite."""
        files = {'calc.py': '''class Price:
    """A total in cents."""
    @decorate("IGNORED_DECORATOR")
    async def scale(
        self, value: int,
        unit="x:y",  # not a body
    ) -> int:
        # comment before first statement
        """Scale an item.

        Args:
            value (int): Original amount
                in cents.
            unit: Scale key.
        Returns:
            int: Final amount.
        Raises:
            ValueError: INVALID
        """
        return value
''' + """
# fallback
def one(x):
    r'''A raw path C:\\home.
    :param int x: Size
    :type x: int
    :return: A number.
    '''
    return x

def inline(): '''Same line'''
"""}
        rows = {r['name']:r for r in self.docs(self.stream('on',files,'--docs','--semantic'))}
        self.assertEqual(set(rows),{'Price','scale','one','inline'})
        self.assertEqual(rows['Price']['summary'],'A total in cents.')
        self.assertEqual(rows['scale']['summary'],'Scale an item.')
        self.assertEqual(rows['scale']['params'],{'value':'Original amount in cents.','unit':'Scale key.'})
        self.assertEqual(rows['scale']['returns'],'int: Final amount.')
        self.assertEqual(rows['one']['summary'],r'A raw path C:\home.')
        self.assertEqual(rows['one']['params'],{'x':'Size'})
        self.assertEqual(rows['one']['returns'],'A number.')
        self.assertEqual(rows['inline']['summary'],'Same line')
        self.assertNotIn('IGNORED_DECORATOR',str(rows))

    def test_docstring_exclusions(self):
        """Embedded text, assignments, byte strings and expressions are never docstrings."""
        files = {'other.py': '''@decorate("""NOT_DOC""")
def trail():
    pass
    """ordinary string"""
def data():
    x = """assigned"""
def interpolation(x):
    f"""value {x}"""
def byte_string():
    b"""bytes"""
def concat():
    """one""" + """two"""
def header(x="""default"""):
    return """result"""
class Empty:
    pass
"""outside suite"""
''', 'invalid.py':'def broken():\n    """unclosed'}
        self.assertEqual(self.docs(self.stream('on',files,'--docs')),[])

    def test_python_comment_edits(self):
        """Docstring-only edits follow the index and remain opt-in."""
        files = {'note.py':'def value():\n    """OLD_NOTE"""\n    return 1'}
        off = self.stream('off',files,'--index')
        self.assertFalse((off/'docs.ndjson').exists())
        folder = self.stream('on',files,'--index','--docs')
        self.assertEqual(self.docs(folder)[0]['summary'],'OLD_NOTE')
        edits = {'note.py':files['note.py'].replace('OLD_NOTE','NEW_NOTE')}
        invoke(CLI,'update',folder,self.root/'edit',data=b''.join(frames(edits)))
        self.assertEqual(self.docs(self.root/'edit')[0]['summary'],'NEW_NOTE')
        self.assertEqual(self.docs(self.root/'edit'),self.docs(self.stream('cold',edits,'--index','--docs')))

    def test_directory_runs(self):
        """Resized and removed docs keep adjacent prefix-compressed rows byte-exact."""
        names = [f'проект/shared/very-long-prefix/{i:03}.py' for i in range(131)]
        files = {name:f'# Note {i}\ndef f{i}(): pass' for i,name in enumerate(names)}
        flags = ('--semantic','--incremental','--docs')
        base = self.stream('original',files,*flags)
        # Change first and last entries and both sides of the 64-frame boundary.
        # A second revision must still find the untouched files between them.
        for step,notes in enumerate(({130:'end',64:'',0:'Заметка '*80,63:'x'*450},
                                     {1:'',64:'restored',129:'y'*650,62:'left'})):
            changes = {}
            for index,note in notes.items():
                comment = '# '+note if note else ''
                changes[names[index]] = f'{comment}\ndef f{index}(): pass'
            target = self.root/f'edited{step}'
            stats = invoke(CLI,'update',base,target,data=b''.join(frames(changes)))
            self.assertEqual(stats['parsed'],len(changes))
            self.assertLessEqual(stats['decodedFiles'],len(changes))
            files.update(changes)
            cold = self.stream(f'oracle{step}',files,*flags)
            for name in ('graph.ctg','facts.cti','symbols.cts','bindings.ctb','docs.ndjson'):
                self.assertEqual((target/name).read_bytes(),(cold/name).read_bytes(),name)
            docs = {row['file']:row['summary'] for row in self.docs(target)}
            for index,note in notes.items():
                self.assertEqual(docs.get(names[index]),note.strip() or None)
            base = target

    def test_updates(self):
        """Keep untouched rows, replace comment-only edits and remove stale records."""
        files = {'z.py':'# Remains\ndef z(): pass','a.py':'# Old\ndef a(): pass'}
        folder = self.stream('base',files,'--docs','--index')
        for i,changes in enumerate([{}, {'a.py':'# New\ndef a(): pass'}, {'z.py':None},
                                    {'a.py':'def a(): pass'}]):
            target = self.root/f'update{i}'
            invoke(CLI,'update',folder,target,data=b''.join(frames(changes)))
            files.update(changes)
            files = {k:v for k,v in files.items() if v is not None}
            fresh = self.stream(f'cold{i}',files,'--docs','--index')
            self.assertEqual(self.docs(target),self.docs(fresh))
            self.assertEqual((target/'docs.ndjson').read_bytes(),(fresh/'docs.ndjson').read_bytes())
            folder = target


if __name__=='__main__':
    CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
