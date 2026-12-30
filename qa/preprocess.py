"""C/C++ preprocessing through the public build, stream and update commands."""
from pathlib import Path
import subprocess
import sys
import unittest

from cache_check import rows
import stream


class Preprocess(unittest.TestCase):
    """Reuse the streamed update checker, including a bytewise independent rebuild."""

    def setUp(self):
        """Keep one isolated index per test. Delta calls inherit the initial flags."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--define', 'ENABLED']

    def step(self, edits):
        """Apply path edits and return sorted relations with names and original source positions."""
        self.activity = stream.Streaming.step(self, edits)
        self.graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertNotIn('BODY_MARKER', str(self.graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'BODY_MARKER', row)
        self.nodes = {node['id']: node['name'] for node in self.graph['nodes']}
        return sorted((e['relation'], self.nodes[e['source']], self.nodes[e['target']],
                       e['line'], e['column']) for e in self.graph['links'])

    def test_native_diagnostics(self):
        """Keep lexical rejection sites through an unrelated delta and an independent rebuild."""
        files = {
            'bad.c': '#if 0\r\n#error hidden\r\n#endif\r\n/*😀*/ #error BODY_MARKER',
            'bad.pl': 'sub f {\n  ]',
            'bad.pm': "sub f {\n  'BODY_MARKER",
            'bad.sh': 'echo "BODY_MARKER',
            'bad.sql': 'select (1',
            'bad.xsl': '<?xml version="1.0"?>\n<!DOCTYPE root>',
            'bad.xml': "<!-- doc's -->",
        }
        self.flags.append('--infer')
        self.step(files)
        expected = {
            'bad.c': ('CPP_ACTIVE_ERROR', 4, 8),
            'bad.pl': ('UNMATCHED_DELIMITER', 2, 3),
            'bad.pm': ('UNTERMINATED_LITERAL', 2, 3),
            'bad.sh': ('UNTERMINATED_SHELL_REGION', 1, 6),
            'bad.sql': ('UNMATCHED_DELIMITER', 1, 8),
            'bad.xsl': ('XML_DOCTYPE', 2, 1),
            'bad.xml': ('UNTERMINATED_LITERAL', 1, 9),
        }
        for edits in (None, {'ok.c': 'int ok(void) { return 0; }'}):
            if edits:
                self.step(edits)
            issues = self.graph['metadata']['diagnostics']['issues']
            self.assertEqual(len(issues), len(files))
            for issue in issues:
                self.assertEqual(issue['code'], 'NATIVE_ANALYSIS')
                self.assertEqual((issue['reason'], issue['line'], issue['column']), expected[issue['path']])

    def test_header_replay(self):
        """Only an active error triggers a retry, with flags entering at the include site."""
        self.flags += ['--incremental', '--segmented', '--jobs', '4']
        source = 'src/backend/choose.c'
        header = 'src/include/config/feature.h'
        declaration = '#ifndef CONF_H\n#define CONF_H\n#define FEATURE\n#endif\n'
        body = ('#ifdef FEATURE\n#error BODY_MARKER\n#endif\n'
                '#include "config/feature.h"\n'
                '#if !defined(FEATURE) && \\\n    !defined(OTHER)\n#error BODY_MARKER\n#endif\n'
                'int found(void) { return 1; }\n')
        files = {source: body.replace('\n', '\r\n'), header: declaration,
                 'src/backend/use.c': 'int use(void) { return found(); }\n',
                 'src/backend/ok.cpp': '#include "config/feature.h"\n#ifdef FEATURE\n#error unchanged\n#endif'}
        self.assertIn(('calls', 'use', 'found', 1, 24), self.step(files))
        self.assertNotIn('diagnostics', self.graph['metadata'])
        found = next(n for n in self.graph['nodes'] if n['name'] == 'found')
        self.assertEqual((found['line'], found['column']), (9, 5))
        self.step({'other.h': '#define UNRELATED\n'})
        self.assertIn('found', self.nodes.values())
        self.step({source: '\n' + body})
        self.assertIn('found', self.nodes.values())

        # The previous index has no source body. An incomplete update must
        # not publish stale declarations or affect the previous snapshot.
        destination = self.root / 'incomplete'
        change = b''.join(stream.frames({header: None}))
        result = subprocess.run([stream.BINARY, 'update', self.snapshot, destination],
                                input=change, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 75, result.stderr)
        self.assertIn(b'CT_REPLAY_REQUIRED', result.stderr)
        self.assertFalse(destination.exists())
        self.step({header: None, source: body})
        self.assertNotIn('found', self.nodes.values())
        self.step({source: body, header: declaration})
        self.assertIn('found', self.nodes.values())

    def test_header_replay_declines_uncertainty(self):
        """Neither a guessed platform nor an unrelated flag may hide active errors."""
        source = 'dir/probe.cpp'
        header = 'include/a.h'
        body = '#include "a.h"\n#ifndef READY\n#error stop\n#endif\nint leak() { return 1; }'
        enabled = '#define READY\n'
        files = [
            {source: body, header: '#if 0\n#define READY\n#endif\n'},
            {source: body, header: '#ifndef PLATFORM\n#define READY\n#endif\n'},
            {source: body, header: '#define READY\n#undef READY\n'},
            {source: body, header: '/* #define READY */'},
            {source: body, header: enabled + '#error broken'},
            {source: body, header: enabled, 'dir/include/a.h': ''},
            {source: body, header: enabled, 'dir/a.h': ''},
            {source: body.replace('"a.h"', '<a.h>'), header: enabled},
            {source: body.replace('#ifndef READY', '#undef READY\n#ifndef READY'), header: enabled},
            {source: body.replace('#ifndef READY', '#if !defined(READY) || UNKNOWN(1)'), header: enabled},
            {source: body.replace('#ifndef READY', '#include "off.h"\n#ifndef READY'),
             header: enabled, 'dir/off.h': '#undef READY\n'},
            {source: body + '\n#error second', header: enabled},
            {source: '#include "a.h"\n#undef READY\n' + body,
             header: '#ifndef A_H\n#define A_H\n' + enabled + '#endif\n'},
            {source: '#define A_H\n' + body, header: '#ifndef A_H\n#define A_H\n' + enabled + '#endif\n'},
        ]
        for index, inputs in enumerate(files):
            with self.subTest(index=index):
                # Independent cold roots avoid carrying absent fixture files into the next case.
                target = self.root / f'guard-{index}'
                stream.invoke(stream.BINARY, 'stream', target, '--semantic', data=b''.join(stream.frames(inputs)))
                graph = stream.invoke(stream.BINARY, 'export', target)
                self.assertNotIn('leak', [n['name'] for n in graph['nodes']])
                issues = graph['metadata']['diagnostics']['issues']
                self.assertTrue(any(d['path'] == source and d['reason'] == 'CPP_ACTIVE_ERROR' for d in issues))

    def test_header_replay_requires_complete_evidence(self):
        """Reject omitted side effects, conflicting guards and a truncated include list."""
        first = '#include "a.h"\n'
        check = '#ifndef READY\n#error stop\n#endif\n'
        later = '#ifdef FORBID\n#error stop2\n#endif\n'
        enabled = '#define READY\n'
        guard = '#ifndef A_H\n#define A_H\n'
        probes = {
            'side_flag': (first + check + later, {'a.h': enabled + '#define FORBID\n'}),
            'conditional_undef': (first + '#include "off.h"\n' + check,
                                  {'a.h': enabled, 'off.h': '#ifdef READY\n#undef READY\n#endif\n'}),
            'include_overflow': (first + '#include "empty.h"\n' * 127 + '#include "off.h"\n' + check,
                                 {'a.h': enabled, 'empty.h': '', 'off.h': '#undef READY\n'}),
            'shared_guard': (first + '#include "x.h"\n' + check,
                             {'a.h': guard + '#define SENTINEL\n#endif\n', 'x.h': guard + enabled + '#endif\n'}),
            'guard_only': (first + '#include "x.h"\n' + check,
                           {'a.h': guard + '#endif\n', 'x.h': guard + enabled + '#endif\n'}),
            'side_value': (first + check + later, {'a.h': enabled + '#define FORBID 1\n'}),
            'pragma_once': (first + '#undef READY\n' + first + check, {'a.h': '#pragma once\n' + enabled}),
            'new_include': (first + check + '#include "b.h"\n' + later,
                            {'a.h': enabled, 'b.h': '#define FORBID\n'}),
        }
        for case, (source, headers) in probes.items():
            with self.subTest(case=case):
                files = {'probe.c': source + 'int leak(void) { return 1; }\n', **headers}
                target = self.root / case
                stream.invoke(stream.BINARY, 'stream', target, '--semantic', data=b''.join(stream.frames(files)))
                graph = stream.invoke(stream.BINARY, 'export', target)
                self.assertNotIn('leak', [n['name'] for n in graph['nodes']])
                issues = graph['metadata']['diagnostics']['issues']
                self.assertTrue(any(d['path'] == 'probe.c' and d['reason'] == 'CPP_ACTIVE_ERROR' for d in issues))

    def test_conditions(self):
        """Select a nested elif with macro precedence, short circuits and an explicit numeric flag."""
        self.flags += ['--define', 'LEVEL=2']
        code = r'''#define BASE 1 + 2
#define OFF
#undef OFF
#ifdef OFF
#error stale
#elif defined(ENABLED) && !defined (OFF) && \
      BASE * LEVEL == 5 && (0x10UL >> 2) == 4 && ~0 != 0
#if 0 && (1 / 0)
#error unreachable
#elif (1 || (1 / 0)) && (0 ? 1 / 0 : ((7 & 3) == 3))
int selected(void) { return 1; }
#elif 1 / 0
#error unreachable
#endif
#else
int BODY_MARKER(void) { return 0; }
#endif
#if 0
#define DISABLED
#undef ENABLED
#if unavailable_function(42)
#error skipped
#endif
#endif
#if DISABLED || !ENABLED || UNKNOWN
#error leaked
#endif
'''
        self.step({'unit.c': code})
        self.assertIn('selected', self.nodes.values())
        self.step({'unit.c': code.replace('selected', 'updated')})
        self.assertIn('updated', self.nodes.values())
        self.assertNotIn('selected', self.nodes.values())

    def test_character_conditions(self):
        """Preserve the selected branch in a continued execution-character-set check."""
        code = r"""#define FIRST 'A'
#if FIRST == 65 && (' ' == 32) && ('\'' == 39) && ('\\' == 92) && \
    ('#' == 35) && ('"' == 34) && ('\n' == 10) && ('\0' == 0)
int selected(void) { return 1; }
#else
int alternate(void) { return 2; }
#endif"""
        for suffix in ['c', 'cpp']:
            name = 'unit.' + suffix
            self.step({name: code})
            self.assertIn('selected', self.nodes.values())
            self.step({name: code.replace('== 65', '== 66')})
            self.assertNotIn('selected', self.nodes.values())
            self.assertIn('alternate', self.nodes.values())
            self.step({name: None})

    def test_unsupported_characters(self):
        """Do not assign implementation-specific values to unsupported character constants."""
        for token in ["'ab'", "''", r"'\q'", "'β'"]:
            source = f'#if {token}\nint wrong(void) {{}}\n#endif\n'
            self.step({'broken.c': source})
            self.assertNotIn('wrong', self.nodes.values())
            self.assertEqual(self.graph['metadata']['providers']['native-c']['errors'], 1)

    def test_alias_positions(self):
        """Object chains, transparent wrappers, splices, UTF-16 coordinates and CRLF."""
        code = r'''#define A much_longer_name
#define F(x) \
  A((x))
#define V(...) A(__VA_ARGS__)
int much_longer_name(int x) { return x; }
int last(void) { return 5; }
int go(void) { /*😀*/ return F(1)+A(2)+V(3)+last()+la\
st(); }
#undef A
int after(void) { return A(2); }
'''
        line = code.splitlines()[6]
        expected = []
        for token in ('F(', 'A(', 'V(', 'last(', 'la\\'):
            column = 1 + len(line[:line.index(token)].encode('utf-16-le')) // 2
            target = 'last' if token.startswith('la') else 'much_longer_name'
            expected.append(('calls', 'go', target, 7, column))
        self.assertEqual(self.step({'a.c': '\ufeff' + code.replace('\n', '\r\n')}), sorted(expected))

    def test_unavailable_macros(self):
        """Skip opaque paths and undecidable groups. Preserve independent calls and known probes."""
        code = '''#include MAKE_HEADER(part.hxx)
#include MAKE_HEADER(INNER("BODY_MARKER)"))
#include "known.h"
#define HAS(x) 0
#if HAS(test)
#error bad fallback
#elif EXT_VERSION >= EXTERNAL(5, 15, 0)
int BODY_MARKER_1(void) { return 1; }
#elif 1
int BODY_MARKER_2(void) { return 2; }
#else
int BODY_MARKER_3(void) { return 3; }
#endif
#if 1 || EXTERNAL("anything")
int target(void) { return 0; }
#endif
#if !HAS(test)
int caller(void) { return target(); }
#endif
'''
        edges = self.step({'a.cpp': code, 'part.hxx': '', 'known.h': ''})
        self.assertEqual(edges, [('calls', 'caller', 'target', 18, 27),
                                 ('includes', 'a.cpp', 'known.h', 3, 11)])
        self.assertEqual(self.graph['metadata']['providers']['native-cpp']['errors'], 0)
        changed = code.replace('HAS(x) 0', 'HAS(x) 1')
        changed = changed.replace('#error bad fallback', 'int enabled(void) { return 0; }')
        self.assertEqual(self.step({'a.cpp': changed}), [('includes', 'a.cpp', 'known.h', 3, 11)])
        self.assertIn('enabled', self.nodes.values())
        self.assertNotIn('caller', self.nodes.values())

    def test_includes(self):
        """Inactive and system includes never resolve through a local sibling by accident."""
        code = r'''#ifdef ENABLED
#include "api.h"
#define HDR "other.h"
#include HDR
#include \
  "extra.h"
#include <system.h>
#else
#include "BODY_MARKER.h"
#endif
'''
        guard = '''#ifndef API_H
#define API_H
int guarded(void) { return 0; }
#endif
#ifndef API_H
int BODY_MARKER(void) { return 1; }
#endif
'''
        self.assertFalse(self.step({'app/a.c': code, 'app/system.h': ''}))
        edges = [('includes', 'app/a.c', 'app/api.h', 2, 11),
                 ('includes', 'app/a.c', 'app/extra.h', 6, 4),
                 ('includes', 'app/a.c', 'app/other.h', 4, 10)]
        files = {'app/api.h': guard, 'app/other.h': '', 'app/extra.h': ''}
        self.assertEqual(self.step(files), edges)
        self.assertEqual(self.activity['parsed'], 3)
        self.assertIn('guarded', self.nodes.values())
        self.assertEqual(self.step({'app/api.h': None}), edges[1:])
        self.assertNotIn('guarded', self.nodes.values())

    def test_comments_and_literals(self):
        """C++ raw strings and continued comments shield fake directives and calls."""
        code = r'''#ifndef __cplusplus
#error not cpp
#endif
const char* text = R"tag(
#error hidden
#include "BODY_MARKER.h"
" /* #undef __cplusplus
)tag";
int target() { return 1; }
int run() {
   // hide the next line \
   BODY_MARKER();
   /\
*  BODY_MARKER();
#error hidden
*\
/  return target();
}'''
        self.assertEqual(self.step({'opaque.cpp': code}), [('calls', 'run', 'target', 17, 11)])

    def test_build(self):
        """The directory producer and stream producer share an identical semantic graph."""
        files = {'main.c': '#ifdef ENABLED\n#include "x.h"\n#endif\n', 'x.h': ''}
        self.assertEqual(self.step(files), [('includes', 'main.c', 'x.h', 2, 11)])
        source = self.root / 'source'
        source.mkdir()
        for path, text in files.items():
            (source / path).write_text(text, encoding='utf-8')
        built = self.root / 'built'
        stream.invoke(stream.BINARY, 'build', source, built, '--index', *self.flags)
        self.assertTrue(stream.invoke(stream.BINARY, 'verify', built)['verified'])
        for name in ('graph.ctg', 'facts.cti'):
            self.assertEqual((built / name).read_bytes(), (self.snapshot / name).read_bytes())

    def test_project(self):
        """A configured search root wins over a sibling for angle-bracket includes."""
        files = {
            'CMakeLists.txt': 'add_compile_definitions(LEVEL=3)\ninclude_directories(headers)\n',
            'app/main.c': '#if LEVEL == 3\n#include <api.h>\nint caller(void){return hfn();}\n#endif',
            'app/api.h': '',
            'headers/api.h': 'static int hfn(void){return 1;}',
        }
        # Configuration frames must precede the sources that use them.
        folder = self.root / 'project'
        stream.invoke(stream.BINARY, 'stream', folder, '--index', *self.flags,
                      data=b''.join(stream.frames(files)))
        self.assertTrue(stream.invoke(stream.BINARY, 'verify', folder)['verified'])
        graph = stream.invoke(stream.BINARY, 'export', folder)
        edges = {(e['relation'], e['target'], e['line'], e['column']) for e in graph['links']}
        nodes = {n['name']: n['id'] for n in graph['nodes']}
        self.assertEqual(edges, {('calls', nodes['hfn'], 3, 25),
                                 ('includes', nodes['headers/api.h'], 2, 11)})

    def test_rejection(self):
        """Reject explicit errors and bound nested, recursive and expanding directives per file."""
        cases = ['#if 1\n', '#else\n', '#if 1\n#else\n#else\n#endif\n', '#error bad\n',
                 '#if 1/0\n#endif\n', '#if 1<<64\n#endif\n', '/* unclosed', '#include "unterminated',
                 '#define TEXT R"(\nint BODY_MARKER(void){}\n)"\n',
                 '#include HEADER(a.h', '#include HEADER(a.h) trailing',
                 '#if FEATURE(unclosed\n#endif\n', '#if FEATURE(a) +\n#endif\n',
                 '#if 1\n' * 257 + '#endif\n' * 257, '#if ' + '!' * 99 + '1\n#endif\n',
                 '#define LOOP LOOP\n#if LOOP\n#endif\n', '#if ' + '0+' * 4100 + '1\n#endif\n']
        prefix = '#include "ok.h"\nint BODY_MARKER(void) { return 0; }\n'
        files = {f'broken{i}.c': prefix + bad for i, bad in enumerate(cases)}
        files['ok.h'] = ''
        self.assertFalse(self.step(files))
        self.assertEqual(self.graph['metadata']['providers']['native-c']['errors'], len(cases))
        self.assertEqual(self.step({'broken0.c': '#include "ok.h"\n'}),
                         [('includes', 'broken0.c', 'ok.h', 1, 11)])


if __name__ == '__main__':
    stream.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
