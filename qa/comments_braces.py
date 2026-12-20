"""Guard comment and literal boundaries through native full and incremental scans."""
import sys
import unittest

import kernel
from stream import invoke


class CommentBoundaries(unittest.TestCase):
    """Verify the actual surviving call and its physical source coordinates."""

    edit = kernel.Kernel.edit

    def start(self, files, *flags):
        """
        Create a fresh temporary snapshot for each combination of files and flags.
        """
        kernel.Kernel.setUp(self)
        kernel.Kernel.start(self, files, *flags)

    def call(self):
        """
        Require one real call, no invented declarations and no skipped input.

        Return the call site with its one-based line and UTF-16 column.
        """
        graph = invoke(kernel.CLI, 'export', self.current)
        self.assertNotIn('ghost', str(graph))
        for provider in graph['metadata']['providers'].values():
            self.assertEqual(provider['errors'], 0)
        nodes = {n['id']: n['name'] for n in graph['nodes']}
        calls = [e for e in graph['links'] if e['relation'] == 'calls']
        self.assertEqual(len(calls), 1, graph)
        site = calls[0]
        self.assertEqual((nodes[site['source']], nodes[site['target']]), ('run', 'leaf'))
        return site['line'], site['column']

    def test_unicode_terminators(self):
        """
        Line and paragraph separators close ECMAScript and C# comments.
        NEXT LINE additionally ends a C# comment.
        """
        for suffix in ('js', 'ts', 'cs'):
            path = 'Demo.' + suffix
            source = 'function leaf() {} function run() { // ghost() }\n leaf(); }'
            if suffix == 'cs':
                source = 'class Demo { void leaf() {} void run() { // ghost() }\n leaf(); }}'
            self.start({path: source}, '--semantic', '--structure')
            for newline in ('\u2028', '\u2029', '\x85' if suffix == 'cs' else '\r\n'):
                with self.subTest(path=path, newline=repr(newline)):
                    self.edit({path: source.replace('\n', newline)})
                    self.assertEqual(self.call(), (2, 2))

    def test_java_line_escape(self):
        """
        Java translates eligible escaped line terminators before scanning comments.

        Keep even runs of raw backslashes opaque and report physical positions
        after a repeated u, a translated backslash and an escaped CRLF pair.
        """
        source = 'class Demo { void leaf() {} void run() { // '
        hidden = r'\\u000a ghost(); '
        self.start({'Demo.java': source + hidden + '\nleaf(); }}'}, '--semantic')
        self.assertEqual(self.call(), (2, 1))
        for marker in (r'\u000a', r'\uuu000A', r'\\\u000d', r'\u005c\u000a', r'\u000D\uu000A'):
            with self.subTest(marker=marker):
                prefix = source + hidden + marker + ' '
                self.edit({'Demo.java': prefix + 'leaf(); }}'})
                self.assertEqual(self.call(), (1, len(prefix) + 1))

    def test_directive(self):
        """
        Hide the complete replacement list even when its comment crosses lines.
        Preserve the next declaration and leave literal delimiters opaque.
        """
        source = '''#define URL "https://example.test/*"
#define SKIP /* ghost()
void ghost1() {}
*/ void ghost2() {}
void leaf() {}
void run() { leaf(); }
'''
        for path in ('lib.c', 'lib.cpp'):
            for flags in ((), ('--semantic', '--structure')):
                with self.subTest(path=path, flags=flags):
                    self.start({path: source}, *flags)
                    self.assertEqual(self.call(), (6, 14))
                    self.edit({path: source.replace('\n', '\r\n')})
                    self.assertEqual(self.call(), (6, 14))

    def test_prefix_macro(self):
        """
        An identifier ending in R must not turn the next quote into a raw string.
        """
        source = ('#define PREFIXR "hi"\n#define TEXT PREFIXR"/*"\n'
                  'void leaf(){} void run(){leaf();}\nconst char* s=TEXT;\n')
        self.start({'lib.cpp': source})
        self.call()
        self.edit({'lib.cpp': source.replace('PREFIXR"/*"', 'u8R"tag(/*)tag"')})
        self.call()

    def test_macro(self):
        """
        Keep the alias on the physical line after a comment in a directive.
        """
        source = '''#define CALL /*\n*/ leaf
void leaf() {}
void run() { CALL(); }
'''
        self.start({'lib.cpp': source}, '--semantic')
        self.assertEqual(self.call(), (4, 14))
        self.edit({'lib.cpp': source.replace('/*\n*/', '/*\n\n*/')})
        self.assertEqual(self.call(), (5, 14))

    def test_swift_callback(self):
        """
        A nested Swift comment may separate a function and its trailing closure.
        """
        source = 'func leaf(_ cb: () -> Void) {}\nfunc run() { leaf { } }'
        self.start({'lib.swift': source}, '--semantic', '--structure')
        expected = self.call()
        self.edit({'lib.swift': source.replace('leaf {', 'leaf /*\n /* ghost() */\n*/ {')})
        self.assertEqual(self.call(), expected)


if __name__ == '__main__':
    kernel.CLI, = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
