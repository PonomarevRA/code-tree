"""Edit comments inside a live Tree-sitter session across all bundled grammars."""
import sys
import unittest

import local
from comments import MATRIX, pair, semantic


class LiveComments(unittest.TestCase):
    setUp = local.Local.setUp
    put = local.Local.put
    start = local.Local.start
    command = local.Local.command
    refresh = local.Local.refresh
    finish = local.Local.finish

    def check_edits(self, languages):
        """
        Compare both directions of the edits for a space-separated list of languages.

        Keep each session within the parser's eight-tree limit so the test
        exercises real incremental edits and fails on a silent full reparse.
        """
        control, edited = {}, {}
        for name in languages.split():
            clean, comments = pair(name, MATRIX[name])
            for path, text in clean.items():
                key = name + '/' + path
                control[key], edited[key] = text, comments[path]
        if 'typescript/lib.ts' in control:
            control['ui.tsx'] = control['typescript/lib.ts']
            edited['ui.tsx'] = edited['typescript/lib.ts']
        for path, text in control.items():
            self.put(path, text)
        options = ('--incremental', '--structure', '--docs')
        initial = self.start(*options)
        self.assertEqual(initial['full'], len(control))
        self.assertEqual(initial['syntaxErrors'], 0)
        expected = semantic(local.NATIVE, self.base)
        for dest, contents in (('annotated', edited), ('restored', control)):
            for path, text in contents.items():
                self.put(path, text)
            report = self.refresh(dest, *options)
            # The shared C-family preprocessor masks comments with equal-width spaces.
            # Their cached syntax trees already match the edited parser input.
            hits = sum(path.startswith(('c/', 'cpp/', 'objc/', 'metal/')) for path in control)
            self.assertEqual(report['hits'], hits)
            self.assertEqual(report['incremental'], len(control) - hits)
            self.assertEqual(report['full'], 0)
            self.assertEqual(report['syntaxErrors'], initial['syntaxErrors'])
            self.assertEqual(expected, semantic(local.NATIVE, self.root / dest))
            for artifact in ('symbols.cts', 'bindings.ctb', 'docs.ndjson'):
                fresh = self.root / (dest + '-cold') / artifact
                self.assertTrue(fresh.read_bytes() == (self.root / dest / artifact).read_bytes(), artifact)

    def test_sources(self):
        """
        Exercise seven language grammars plus TSX in one session.
        """
        self.check_edits('javascript typescript python c cpp java csharp')

    def test_configuration(self):
        """
        Include cross-file heading links and Helm values in the edited set.
        """
        self.check_edits('yaml toml markdown helm')

    def test_apple_branch_visibility(self):
        """
        The syntax outline must not put an inactive kernel back into the graph.
        """
        self.put('x.metal', '#ifdef FAST\nkernel void active() {}\n#else\nkernel void hidden() {}\n#endif')
        self.start('--define', 'FAST')
        graph = semantic(local.NATIVE, self.base)
        labels = {node['name'] for node in graph['nodes']}
        self.assertIn('active', labels)
        self.assertNotIn('hidden', labels)

    def test_apple(self):
        """
        Update both sides of a local import and a Metal shader.
        """
        self.check_edits('objc metal')


if __name__ == '__main__':
    local.LOCAL, local.NATIVE = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
