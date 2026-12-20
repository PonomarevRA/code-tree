"""Check the same text against each provider's real comment syntax."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

import coverage_i7
import language_v1
from stream import frames, invoke

CASES = {
    'code.lua': '--- Sheet\nlocal function run() end',
    'a.sql': '-- Sheet\nCREATE PROCEDURE app.run() BEGIN END;',
    'v.vhd': '-- Sheet\nentity Cpu is port(Inp : in bit; Q : out bit); end;',
    'unit.scm': ';;; Sheet\n(define (run) 1)',
    'unit.lisp': ';;; Sheet\n(defun run () 1)',
    'unit.clj': ';; Sheet\n(defn run [] 1)',
    'unit.rkt': '#lang racket\n;; Sheet\n(define (run) 1)',
    'unit.asm': 'section .text\n; Sheet\nrun:\n ret',
    'unit.ll': '; Sheet\ndefine i32 @run() {\n ret i32 0\n}',
    'unit.pio': '; Sheet\n.program pulse\nagain: jmp pin, again',
    'unit.wat': '(module\n;; Sheet\n(func $run))',
    'unit.tex': r'% Sheet'+'\n'+r'\section{Run}',
    'unit.m': '% Sheet\nfunction y = run()\ny = 1;\nend',
    'unit.erl': '-module(unit).\n%% Sheet\nrun() -> ok.',
    'unit.bib': '% Sheet\n@book{Run, title={A}}',
    'unit.bas': "' Sheet\nSub Run()\nEnd Sub",
    'unit.vb': "Module Mod\n''' Sheet\nSub Run()\nEnd Sub\nEnd Module",
    'unit.abap': 'REPORT ztest.\n* Sheet\nFORM run. ENDFORM.',
    'build.xml': '<project name="proj">\n<!-- Sheet -->\n<target name="run"/>\n</project>',
    'unit.md': '<!-- Sheet -->\n## Run',
    'unit.j2': '{# Sheet #}\n{% macro run() %}hi{% endmacro %}',
    'unit.twig': '{# Sheet #}\n{% macro run() %}hi{% endmacro %}',
    'unit.R': "#' Sheet\nrun <- function() { 1 }",
    'a.py': '# Sheet\n@decorator\ndef run(): pass',
    'b.py': 'def run(): "Sheet"',
    'c.py': "def run():\n    r'Sheet'\n",
    'App.cs': 'class App {\n/// Sheet\n[Obsolete("Private")]\nvoid Run(){}\n}',
    'App.java': 'class App {\n/** Sheet */\n@Override\nvoid run(){}\n}',
    'app.rs': '/// Sheet\n#[inline]\nfn run() {}',
    'a.kt': '// Sheet\n@Deprecated("x")\nfun run() {}',
    'd.ts': 'class X {\n/** Sheet */\n@Method()\nrun() {}\n}',
    'e.swift': '/// Sheet\n@MainActor\nfunc run() {}',
    'u.bsl': '// Sheet\nПроцедура Чтение()\nКонецПроцедуры',
}


def build(cli, root, files, with_docs):
    """Keep labels independent of the discovered graph. Assert the parser accepted each file."""
    flags = ['--semantic', '--infer', '--incremental', '--segmented']
    if with_docs:
        flags.append('--docs')
    invoke(cli, 'stream', root, *flags, data=b''.join(frames(files)))
    if not invoke(cli, 'verify', root)['verified']:
        raise ValueError('verification failed')
    graph = invoke(cli, 'export', root)
    if any(p['errors'] for p in graph['metadata']['providers'].values()):
        raise ValueError(graph['metadata']['providers'])
    return graph


def records(path):
    """Read the sidecar without treating a missing file as an empty one."""
    return [json.loads(line) for line in (path / 'docs.ndjson').read_text().splitlines()]


class Families(unittest.TestCase):
    def setUp(self):
        """Each method owns a clean destination tree."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def test_styles(self):
        """One real declaration per file. Enabling docs never changes graph structure."""
        rich = self.root / 'rich'
        graph = build(CLI, rich, CASES, True)
        plain = build(CLI, self.root / 'plain', CASES, False)
        for key in ('nodes', 'links'):
            self.assertEqual(graph[key], plain[key])
        rows = records(rich)
        self.assertCountEqual([row['file'] for row in rows], list(CASES))
        for row in rows:
            self.assertEqual(row['summary'], 'Sheet', row)
            self.assertNotEqual(row['file'], row['name'])
        edits = {k: source.replace('Sheet', 'Updated') for k, source in CASES.items()}
        delta, cold = self.root / 'delta', self.root / 'cold'
        invoke(CLI, 'update', rich, delta, data=b''.join(frames(edits)))
        build(CLI, cold, edits, True)
        self.assertEqual(records(delta), records(cold))
        self.assertEqual({row['summary'] for row in records(delta)}, {'Updated'})

    def test_all_providers(self):
        """Documentation must not change any parsed site, even for binary or project routes."""
        providers = set()
        for label, files, flags in language_v1.inputs():
            with self.subTest(label=label):
                plain = coverage_i7.build(CLI, self.root / label, files, flags)
                dest = self.root / (label + '-rich')
                rich = coverage_i7.build(CLI, dest, files, [*flags, '--docs'])
                self.assertEqual(plain, rich)
                providers.update(rich['metadata']['providers'])
                sites = {(n['file'], n['name'], n['line'], n['column']) for n in rich['nodes']}
                for row in records(dest):
                    self.assertIn((row['file'], row['name'], row['line'], row['column']), sites)
        self.assertGreaterEqual(len(providers), 94)

    def test_doxygen(self):
        """Clang uses a backslash and the plural returns spelling."""
        files = {'lexer.cpp': r"""/// \brief Relex an item.
/// \param[in] x The input
/// \returns true on failure
bool read(int x) { return false; }
"""}
        build(CLI, self.root / 'cpp', files, True)
        row, = records(self.root / 'cpp')
        self.assertEqual(row['summary'], 'Relex an item.')
        self.assertEqual(row['params'], {'x': 'The input'})
        self.assertEqual(row['returns'], 'true on failure')

    def test_boundaries(self):
        """Blank lines, ordinary expressions and text inside blocks cannot bridge a declaration."""
        bad = {
            'App.java': 'class App {\n// private\n@Override\n\nvoid run() {}\n}',
            'app.py': '# private\nvalue = "private"\ndef run(): pass',
            'b.lua': '-- private\n\nlocal function run() end',
            'c.py': 'def run():\n    f"private {name}"',
            'd.py': 'def run():\n    b"private"',
            'e.py': "def run():\n    'ordinary' + 'expression'",
            'f.py': 'def run():\n    x = "private"',
            'a.md': '<!-- private --> trailing\n## Heading',
            'app.js': 'function f() {\n// private\nconst s = "SELECT id FROM orders";\n}',
        }
        build(CLI, self.root / 'negative', bad, True)
        self.assertEqual(records(self.root / 'negative'), [])


if __name__ == '__main__':
    CLI = Path(sys.argv[1]).resolve()
    unittest.main(argv=sys.argv[:1])
