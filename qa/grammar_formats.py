"""Check native grammar graph semantics and cold versus incremental replay."""
from collections import Counter
from hashlib import sha256
from pathlib import Path
import re
import sys
import tempfile
import unittest

import stream
from formats import edges
from stream import frames, invoke


class GrammarFormats(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Decode the last verified snapshot via the public CLI."""
        return invoke(stream.BINARY, 'export', self.snapshot)

    def test_flex_modes(self):
        """Distinguish definitions, scopes, literal braces and embedded C."""
        self.step({'scanner.l': r"""%top{
#define EARLY "%%"
}
%{
int action() { return 0; }
%}
%x QUOTED
DIGIT [0-9]
INT {DIGIT}{1,5}
%%
<QUOTED>{
{INT}   {
    if (1) { /* {DIGIT} */ return 42; }
    const char *s = "}";
}
<<EOF>> { return 0; }
}
<QUOTED>{DIGIT}   return 1;
"{INT}"    return 2;
[ {DIGIT}]   return 3;
[[:digit:]{INT}] return 4;
%%
{DIGIT} ignored
"""})
        graph = self.graph()
        actual = edges(graph)
        self.assertIn(('INT', 'uses', 'DIGIT'), actual)
        self.assertIn(('<QUOTED>{', 'uses', 'QUOTED'), actual)
        self.assertIn(('<QUOTED>{', 'contains', '{INT}'), actual)
        self.assertIn(('{INT}', 'uses', 'INT'), actual)
        self.assertIn(('<QUOTED>{DIGIT}', 'uses', 'DIGIT'), actual)
        self.assertIn(('<QUOTED>{DIGIT}', 'uses', 'QUOTED'), actual)
        self.assertEqual(sum(e[1]=='uses' for e in actual), 5)
        self.assertEqual(graph['metadata']['unresolved'], 0)
        self.assertFalse(any(n['name']=='action' for n in graph['nodes']))

    def test_lex_aliases(self):
        """Keep files with the same named pattern independent."""
        text = 'NAME [a-z]+\n%%\n{NAME}  return 1;\n'
        self.step({name: text for name in ('a.lex', 'b.flex', 'c.l')})
        graph = self.graph()
        self.assertEqual(edges(graph).count(('{NAME}', 'uses', 'NAME')), 3)
        for link in graph['links']:
            self.assertEqual(link['source'].split(':')[0], link['target'].split(':')[0])

    def test_peg(self):
        """Preserve recursive calls while skipping labels, strings, classes and actions."""
        self.step({'parser.pegjs': """
{ function hidden() { return "Term"; } }
Start "Term"
    = Term:Atom next:("Term" / Term)* { if (next) { return Atom(); } }
    / [Term] // Atom
Atom = "(" Start ")" / 'Term'
Term = Atom
""", 'classic.peg': "x <- y / [x] # x\ny <- 'word'\n",
                   'extra.peggy': "a = b; b = 'a';"})
        graph = self.graph()
        calls = [e for e in edges(graph) if e[1]=='calls']
        self.assertCountEqual(calls, [(a, 'calls', b) for a,b in [
            ('Start','Atom'), ('Start','Term'), ('Atom','Start'), ('Term','Atom'),
            ('x','y'), ('a','b')]])
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_lark(self):
        """Template parameters, aliases and regex flags must stay out of dependencies."""
        self.step({'tokens.lark': """
%declare _IN
%import common.WS
%ignore WS
!start: [items{item}] _IN -> item
items{x}: x ("," x)*
?item: WORD | "items"i
WORD.2: /[a-z]+/i // item
"""})
        graph = self.graph()
        self.assertCountEqual([e for e in edges(graph) if e[1]!='contains'],
                              [('start','calls','items'), ('start','calls','item'),
                               ('start','uses','_IN'), ('item','uses','WORD')])
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_lark_incremental(self):
        """Renaming an imported rule invalidates only its explicit cross-file link."""
        self.flags = ['--semantic','--incremental','--segmented']
        self.step({'g/start.lark': '%import .lib.term -> value\nstart: value\n',
                   'g/lib.lark': 'term: "one"\n', 'other/lib.lark': 'term: "two"\n'})
        original = self.graph()
        self.assertIn(('value','links','term'), edges(original))
        self.assertIn(('start','calls','value'), edges(original))
        self.step({'g/lib.lark': 'other: "one"\n'})
        self.assertNotIn(('value','links','term'), edges(self.graph()))
        self.step({'g/lib.lark': 'term: "one"\n'})
        self.assertEqual(self.graph(), original)

    def test_ebnf(self):
        """Handle ISO and Go productions, optional terms and UTF-16 columns."""
        self.step({'sample.ebnf': '''root ::= "😀" [leaf] { leaf } (* leaf *) ;
leaf = "root" | ? leaf ? | `\\` .
'''.replace('\n', '\r\n')})
        graph = self.graph()
        self.assertEqual(edges(graph).count(('root','calls','leaf')), 2)
        calls = [e for e in graph['links'] if e['relation']=='calls']
        self.assertEqual([(e['line'],e['column']) for e in calls], [(1,16),(1,24)])
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_ebnf_optional(self):
        """Question-mark quantifiers and nested comments do not invent rule names."""
        self.step({'tokens.ebnf': 'value ::= field? (* value (* x *) x *) ; field = "name" ;'})
        graph = self.graph()
        self.assertEqual(graph['metadata']['providers']['native-ebnf']['errors'], 0)
        self.assertEqual([e for e in edges(graph) if e[1]=='calls'], [('value','calls','field')])

    def test_atomic(self):
        """Malformed actions and missing section delimiters publish no partial rules."""
        self.flags = ['--probabilistic','--incremental','--segmented']
        self.step({'bad.peg': 'root = a { missing', 'bad.lex': 'NAME [a-z]',
                   'bad.lark': 'start: /oops', 'bad.ebnf': 'start = (* unfinished'})
        graph = self.graph()
        self.assertFalse([n for n in graph['nodes'] if n['kind']!='module'])
        self.assertEqual(sum(v['errors'] for v in graph['metadata']['providers'].values()), 4)
        archive = self.root/'bad.cta'
        invoke(stream.BINARY, 'pack', self.snapshot, archive)
        edit = {'bad.peg': "root = a\na = 'a'"}
        invoke(stream.BINARY, 'archive-update', archive, data=b''.join(frames(edit)))
        self.step(edit)
        self.assertEqual(invoke(stream.BINARY, 'export', archive), self.graph())


# Optional integration replay. Source downloads and Flex are never run by the CLI.
CORPUS = {
    'scan.l': '663acee84acb0a85de74866b94d6db67b9cbea690f82d72ca36690ddfa0cd6c2',
    'python.lark': '58c6a44e4a730aa39dd2352360e348dcb3a74b2d8a44df4da0bf6916d0196022',
    'arithmetics.pegjs': 'beedb0c9b4ca92f289a8522cde94a97920a7aa58c6dddfbf3472b3321ef19090',
    'go.ebnf': '460172a42e99a6b9ed73aec2f05c5f1d9cffed901accdbafbe4d5614df09f1f4',
}


def replay(folder, scanner):
    """Check pinned grammars against representative calls, Go heads and Flex line markers."""
    files = {}
    for name, digest in CORPUS.items():
        data = (folder/name).read_bytes()
        if sha256(data).hexdigest() != digest:
            raise ValueError(f'source changed for {name}')
        files[name] = data.decode()
    with tempfile.TemporaryDirectory() as temporary:
        path = Path(temporary)/'snapshot'
        invoke(stream.BINARY, 'stream', path, '--semantic', '--incremental', '--segmented',
               data=b''.join(frames(files)))
        invoke(stream.BINARY, 'verify', path)
        graph = invoke(stream.BINARY, 'export', path)
    meta = graph['metadata']
    if meta['unresolved'] or any(v['errors'] for v in meta['providers'].values()):
        raise ValueError(meta)
    actual = edges(graph)
    for link in [('whitespace','uses','space'), ('single_input','calls','simple_stmt'),
                 ('Expression','calls','Term'), ('identifier','calls','unicode_digit')]:
        if link not in actual:
            raise ValueError(link)
    go = set(re.findall(r'^(\w+)\s*=', files['go.ebnf'], re.M))
    if {n['name'] for n in graph['nodes'] if n['kind']=='ebnf-rule'} != go:
        raise ValueError('Go production mismatch')
    marks = set()
    for line in re.findall(r'^#line (\d+) "scan.l"', scanner.read_text(), re.M):
        if 440 < int(line) < 1112:
            marks.add(int(line))
    rules = {n['line'] for n in graph['nodes'] if n['kind'] in ('flex-rule','flex-eof-rule')}
    if len(marks)!=81 or not marks<=rules or rules-marks!={498,593,689}:
        raise ValueError('Flex action locations changed')
    print(meta)
    print(Counter(n['kind'] for n in graph['nodes']))


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    if sys.argv[2:3] == ['--corpus']:
        replay(Path(sys.argv[3]), Path(sys.argv[4]))
    else:
        unittest.main(argv=sys.argv[:1])
