"""Compare semantic graphs across comment edits, including metadata and unresolved calls."""
from pathlib import Path
import sys
import tempfile
import unittest

import formats
import language_samples
import template_ir
from language_matrix import CASES
from stream import frames, invoke

FLAGS = ('--incremental', '--semantic', '--structure', '--infer', '--docs')
PAYLOAD = 'Русский 中文 العربية café 😀 ghost(); if (x) { leaf(); } " ('
EXTRA = {
    'erlang': {'m.erl': '-module(m).\nrun() -> leaf().\nleaf() -> ok.'},
    'racket': {'lib.rkt': '#lang racket/base\n(define (leaf) 1)\n(define (run) (leaf))'},
    'scheme': {'lib.scm': '(define (leaf) 1)\n(define (run) (leaf))'},
    'lisp': {'lib.lisp': '(defun leaf () 1)\n(defun run () (leaf))'},
    'clojure': {'lib.clj': '(defn leaf [] 1)\n(defn run [] (leaf))'},
    'objc': {p: formats.SAMPLE[p] for p in ('Worker.h', 'Worker.m')},
    'metal': {'render.metal': formats.SAMPLE['render.metal']},
    'arduino': {'sketch.ino': 'void blink(){}\nvoid setup(){blink();}'},
    'verilog': {'test.v': 'module cell_a; endmodule\nmodule top; cell_a inst(); endmodule'},
    'systemverilog': {'test.sv': 'module cell_a; endmodule\nmodule top; cell_a inst(); endmodule'},
    'vhdl': {'test.vhd': 'entity demo is end entity;\narchitecture rtl of demo is begin end rtl;'},
    'il': {'Example.il': template_ir.LOW['Example.il']},
    'llvm': {p: template_ir.LOW[p] for p in ('entry.ll', 'tools.ll')},
    'wat': {'code.wat': template_ir.LOW['code.wat']},
    'antlr': language_samples.ANTLR,
    'bison': language_samples.BISON,
    'ant': language_samples.ANT,
    'tex': {k: v for k, v in language_samples.LATEX.items() if not k.endswith('.bib')},
    'markdown': {p: formats.SAMPLE[p] for p in ('README.md', 'docs/intro.md')},
    'yaml': {'values.yaml': formats.SAMPLE['values.yaml']},
    'toml': {'config.toml': formats.SAMPLE['config.toml']},
    'helm': {p: v for p, v in formats.SAMPLE.items() if p.startswith(('values', 'templates'))},
    'liquid': {p: v for p, v in template_ir.TEMPLATES.items() if p.startswith('shop/')},
    'jinja': {p: v for p, v in template_ir.TEMPLATES.items() if p.endswith('.j2')},
    'inferred': {'lib.unknown': 'fn leaf() { return 1; }\nfn run() { leaf(); }'},
}
MATRIX = CASES | EXTRA
STYLES = {
    '#': 'python shell powershell ruby r perl gdscript elixir graphql yaml toml',
    '//': 'javascript typescript go c cpp java csharp rust kotlin php dart swift groovy scala '
          'delphi bsl oscript 1cquery objc metal arduino verilog systemverilog il antlr inferred',
    '--': 'lua sql vhdl', '%': 'matlab erlang tex', "'": 'vbnet vba',
    ';': 'assembly lisp racket scheme clojure llvm', ';;': 'wat', '*': 'abap',
    '<!--|-->': 'markdown markup ant', '/*|*/': 'bison', '{{/*|*/}}': 'helm',
    '{% comment %}|{% endcomment %}': 'liquid', '{#|#}': 'jinja',
}
MARKERS = {name: style for style, names in STYLES.items() for name in names.split()}


def pair(language, files):
    """
    Produce control and commented files with identical line numbers for language.

    Preserve interpreter headers and choose syntax by file in mixed projects.
    """
    control, edited = {}, {}
    for path, source in files.items():
        style = MARKERS[language]
        if path.endswith('.css'):
            style = '/*|*/'
        if language == 'helm' and path == 'values.yaml':
            style = '#'
        start, _, end = style.partition('|')
        at = source.index('\n') + 1 if source.startswith(('#!', '#lang', '<?php')) else 0
        note = start + ' ' + PAYLOAD + ' ' + end
        # Markdown anchors its page at the end of line one, in UTF-16 units.
        spaces = ' ' * (len(note.encode('utf-16-le')) // 2)
        control[path] = source[:at] + spaces + '\r\n' + source[at:]
        edited[path] = source[:at] + note + '\r\n' + source[at:]
    return control, edited


def semantic(cli, snapshot):
    """
    Export snapshot with cli, removing only the source fingerprint.

    Preserve positions, multiplicity, diagnostics and test annotations.
    """
    result = invoke(cli, 'export', snapshot)
    result['metadata'].pop('manifestFnv64')
    return result


def build(cli, directory, files):
    """
    Build files from a stream with cli and return the graph from directory.
    """
    invoke(cli, 'stream', directory, *FLAGS, data=b''.join(frames(files)))
    return semantic(cli, directory)


class CommentMatrix(unittest.TestCase):
    def test_language_selection(self):
        """
        A comment cannot turn a MATLAB file or a C++ header into Objective-C.
        """
        cases = {
            'unit.m': ('%{\n@interface Ghost\n%}\nfunction y=f()\ny=2;\nend', 'native-matlab'),
            'unit.h': ('int z; /*\n@interface Ghost\n*/\nint f(){return 1;}', 'native-cpp'),
        }
        for path, (source, provider) in cases.items():
            with self.subTest(path=path), tempfile.TemporaryDirectory() as tmp:
                graph = build(CLI, Path(tmp) / 'base', {path: source})
                self.assertEqual(set(graph['metadata']['providers']), {provider})
                self.assertIn('f', {n['name'] for n in graph['nodes']})

    def test_header_text(self):
        """
        Raw literals and continued line comments cannot change a header's provider.
        """
        bodies = ["int x=1'000; /*\n@interface Ghost\n*/",
                  'const char* s="re' + chr(92) + '\ns"; /*\n@interface Ghost\n*/',
                  'const char *s = R"tag(\n@interface Ghost\n)tag";',
                  '// note ' + chr(92) + '\n@interface Ghost']
        for body in bodies:
            with self.subTest(body=body), tempfile.TemporaryDirectory() as tmp:
                files = {'lib.h': body + '\nvoid leaf(){} void run(){leaf();}'}
                graph = build(CLI, Path(tmp) / 'base', files)
                self.assertEqual(graph['metadata']['providers'], {'native-cpp': {'files': 1, 'errors': 0}})
                calls = [edge['name'] for edge in graph['links'] if edge['relation'] == 'calls']
                self.assertEqual(calls, ['leaf'])

    def test_adjacent_directives(self):
        """
        Block comments alone can separate a directive and the next token.
        """
        files = {'Good.h': '@interface/* note */ Good\n-(void)work;\n@end',
                 'app.m': '#import/* note\n */ "Good.h"'}
        with tempfile.TemporaryDirectory() as tmp:
            graph = build(CLI, Path(tmp) / 'base', files)
            self.assertEqual(graph['metadata']['providers'], {'native-objc': {'files': 2, 'errors': 0}})
            self.assertEqual([e['name'] for e in graph['links'] if e['relation'] == 'includes'], ['Good.h'])

    def test_import(self):
        """
        Ignore hidden imports and keep UTF-16 columns after a leading comment.
        """
        directive = '/* 😀 */ #import /* foo */ "Good.h"'
        text = ['const char *s = "/*";', 'int z; /*', '#import "Fake.h"', '*/',
                directive, '@implementation Work', '@end']
        files = {'x.mm': '\r\n'.join(text), 'Fake.h': '@interface Fake\n@end',
                 'Good.h': '@interface Good\n@end'}
        with tempfile.TemporaryDirectory() as tmp:
            graph = build(CLI, Path(tmp) / 'base', files)
            actual = [(e['name'], e['line'], e['column']) for e in graph['links']
                      if e['relation'] == 'includes']
            column = len(directive.split('Good.h')[0].encode('utf-16-le')) // 2 + 1
            self.assertEqual(actual, [('Good.h', 5, column)])

    def test_equivalence(self):
        """
        Replace a blank line by a comment and compare full exports and every index.
        """
        self.assertEqual(set(MARKERS), set(MATRIX))
        for language, files in MATRIX.items():
            with self.subTest(language=language), tempfile.TemporaryDirectory() as tmp:
                base, cold, update = (Path(tmp) / name for name in ('base', 'cold', 'update'))
                control, edited = pair(language, files)
                expected = build(CLI, base, control)
                self.assertTrue(expected['links'], 'control must contain a real edge')
                self.assertFalse(any(p['errors'] for p in expected['metadata']['providers'].values()))
                self.assertEqual(expected, build(CLI, cold, edited))
                invoke(CLI, 'update', base, update, data=b''.join(frames(edited)))
                self.assertTrue(invoke(CLI, 'verify', update)['verified'])
                self.assertEqual(sorted(p.name for p in update.iterdir()), sorted(p.name for p in cold.iterdir()))
                for ref in cold.iterdir():
                    self.assertTrue((update / ref.name).read_bytes() == ref.read_bytes(), ref.name)


if __name__ == '__main__':
    CLI, = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
