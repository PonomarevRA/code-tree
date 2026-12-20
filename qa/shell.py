"""Stream-only shell tests. The fixture text is data and is never executed."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

from cache_check import rows
from stream import frames, invoke

BINARY = Path(sys.argv.pop(1)).resolve()


def scan(folder, files, previous=None):
    """Publish a verified snapshot and inspect even compressed rows for leaked text."""
    args = ('stream', folder, '--index') if previous is None else ('update', previous, folder)
    activity = invoke(BINARY, *args, data=b''.join(frames(files)))
    if not invoke(BINARY, 'verify', folder)['verified']:
        raise AssertionError('snapshot verification failed')
    graph = invoke(BINARY, 'export', folder)
    if 'BODY_MARKER' in json.dumps(graph) or any(b'BODY_MARKER' in row for row in rows(folder)):
        raise AssertionError('source retained in shell graph or cache')
    return graph, activity


def calls(graph):
    """Project edges to caller, target and the physical line of each invocation."""
    names = {n['id']: n['name'] for n in graph['nodes']}
    return sorted((names[e['source']], names[e['target']], e['line']) for e in graph['links'])


class Shell(unittest.TestCase):
    """Check lexical boundaries, source isolation and deterministic updates."""

    def setUp(self):
        """Keep snapshots for the current test only."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def test_template(self):
        """Retain original paths, require a shell marker, and refuse ambiguous imports."""
        source = '#!/usr/bin/env sh\n. "$LIBDIR/api.sh"\nrun() { work; }'
        first = self.root/'old'
        scan(first,{'main.in':source})
        f = 'work() { echo ok; }'
        second = self.root/'new'
        graph,_ = scan(second,{'api.sh.in':f},first)
        self.assertEqual(calls(graph),[('run','work',3)])
        graph,_ = scan(self.root/'duplicate',{'lib/api.sh':f},second)
        self.assertEqual(calls(graph),[])
        invoke(BINARY,'stream',self.root/'reject',data=b''.join(frames({'x.in':'key=@VALUE@'})),fail=True)

    def test_literal_path(self):
        """A literal relative path cannot bind to a different file with the same basename."""
        files = {'bin/main.in': '#!/bin/sh\nsource "../lib/api.sh"\nrun() { leaf; }',
                 'other/api.sh': 'leaf() { :; }'}
        base = self.root/'base'
        graph,_ = scan(base,files)
        self.assertFalse(calls(graph))
        lib = {'lib/api.sh.in':'leaf() { :; }'}
        linked = self.root/'linked'
        graph,_ = scan(linked,lib,base)
        self.assertEqual(calls(graph),[('run','leaf',3)])
        self.assertEqual(graph['links'][0]['target'],'lib/api.sh.in:1:1')
        graph,_ = scan(self.root/'removed', {'lib/api.sh.in':None},linked)
        self.assertFalse(calls(graph))

    def test_variable_library_identity(self):
        """Even a duplicate exporting no commands makes a basename lookup ambiguous."""
        files = {'main.sh': '. "${LIB}/api.sh"\nrun() { leaf; }',
                 'one/api.sh': 'leaf() { :; }'}
        base = self.root/'base'
        graph,_ = scan(base,files)
        self.assertEqual(calls(graph),[('run','leaf',2)])
        duplicate = self.root/'duplicate'
        edit = {'two/api.sh.in':'# no functions'}
        graph,_ = scan(duplicate,edit,base)
        self.assertFalse(calls(graph))
        scan(self.root/'clean', {**files, **edit})
        for name in ('graph.ctg', 'facts.cti'):
            self.assertEqual((duplicate/name).read_bytes(), (self.root/'clean'/name).read_bytes())
        graph,_ = scan(self.root/'removed',{'two/api.sh.in':None},duplicate)
        self.assertEqual(calls(graph),[('run','leaf',2)])

    def test_substitution_heredoc(self):
        """Quotes or parentheses inside nested heredocs cannot close a command substitution."""
        script = """leaf() { :; }
run() {
  x=$(cat <<EOF
)
BODY_MARKER() { :; }
EOF
)
  text="$(cat <<'A' <<-B
) " BODY_MARKER
A
\tBODY_MARKER() { leaf; }
\tB
)"
  y=$((1 << 2))
  leaf
}
"""
        graph, meta = scan(self.root/'nested', {'app.sh':script})
        self.assertEqual(meta['providers']['native-shell']['errors'], 0)
        self.assertEqual(calls(graph), [('run','leaf',15)])
        self.assertEqual([n['name'] for n in graph['nodes']], ['leaf', 'run'])

    def test_document_continuation(self):
        """An apparent delimiter following a continued line is still document data."""
        source = "run() {\n  cat <<END\ncontinued\\\nEND\nBODY_MARKER() { :; }\nEND\n}\n"
        graph, _ = scan(self.root/'continued', {'main.sh':source})
        self.assertEqual([n['name'] for n in graph['nodes']], ['run'])

    def test_commands(self):
        """Resolve direct commands after assignments, guards, separators and pipes."""
        source = """function run {
  x=foo do-it a b | do-it && do-it || do-it
  if do-it; then do-it; else do-it; fi
  while do-it; do do-it; done
  case "$1" in
    do-it|other) do-it ;;
    *) : ;;
  esac
  >do-it do-it
  { do-it; } && (do-it)
}
do-it ()
{
  :
}
"""
        graph, meta = scan(self.root/'s', {'task.bash': source})
        self.assertEqual(meta['providers'], {'native-shell': {'files': 1, 'errors': 0}})
        self.assertEqual(calls(graph), [('run', 'do-it', i) for i in [2]*4+[3]*3+[4]*2+[6,9,10,10]])

    def test_opaque(self):
        """Ignore literals, arguments, paths, comments, substitutions and heredocs."""
        source = r'''leaf() { :; }
use() {
  # BODY_MARKER() { leaf; }
  echo leaf 'BODY_MARKER; leaf' "BODY_MARKER; leaf"
  BODY_MARKER=leaf
  cmd=$({ echo 'BODY_MARKER; leaf'; })
  eval 'leaf'; command leaf; ./leaf; "$cmd"
  echo \
    leaf
  cat <<'END' <<-"NEXT"
BODY_MARKER() { leaf; }
END
	leaf
	NEXT
  cat <<\DONE
leaf; BODY_MARKER
DONE
  leaf
}
'''
        graph, _ = scan(self.root/'s', {'entry.sh': source})
        self.assertEqual([n['name'] for n in graph['nodes']], ['leaf', 'use'])
        self.assertEqual(calls(graph), [('use', 'leaf', 18)])
        self.assertEqual(graph['metadata']['unresolved'], 0)

    def test_scope(self):
        """A second script or sourced path cannot supply a local command target."""
        files = {'repo/APKBUILD': 'build() { . util.sh; leaf; package; }\npackage() { :; }',
                 'util.sh': 'leaf() { :; }\npackage() { :; }',
                 'APKBUILD': 'package() { :; }'}
        graph, _ = scan(self.root/'s', files)
        self.assertEqual(calls(graph), [('build', 'package', 1)])
        self.assertTrue(graph['links'][0]['target'].startswith('repo/APKBUILD:'))
        self.assertEqual({n['provider'] for n in graph['nodes']}, {'native-shell'})

    def test_ambiguous(self):
        """Never select an arbitrary target from conditional redefinitions."""
        source = "a() { :; }\na() { :; }\nrun() { a; }"
        graph, _ = scan(self.root/'s', {'task.sh': source})
        self.assertFalse(graph['links'])
        self.assertEqual(graph['nodes'][-1]['unresolved'][0]['reason'], 'ambiguous')

    def test_coordinates(self):
        """Count UTF-16 columns and CRLF lines."""
        source = 'leaf() { :; }\r\nuse() { echo "😀"; leaf; }\r\n'
        graph, _ = scan(self.root/'s', {'task.sh': source})
        self.assertEqual(calls(graph), [('use', 'leaf', 2)])
        self.assertEqual(graph['links'][0]['column'], 20)

    def test_bash_expressions(self):
        """Skip array elements, arithmetic, ANSI-C quotes and conditional operands."""
        source = r"""leaf() { :; }
use() {
  local names=(leaf "BODY_MARKER")
  if [[ -n "$1" || leaf ]]; then :; fi
  (( leaf + 2 ))
  printf '%s' $'it\'s; leaf; BODY_MARKER'
  leaf
}
"""
        graph, _ = scan(self.root/'s', {'a.bash': source})
        self.assertEqual(calls(graph), [('use', 'leaf', 7)])

    def test_broken(self):
        """Discard partial facts from malformed input and excessively deep expansions."""
        failed = ['echo "BODY_MARKER', 'cat <<END\nBODY_MARKER', 'b() { a;', 'echo ' + '$('*80 + ')'*80]
        files = {f'{i}.sh': 'a() { :; }\n'+text for i, text in enumerate(failed)}
        graph, meta = scan(self.root/'s', files)
        self.assertEqual(meta['providers']['native-shell']['errors'], len(files))
        self.assertFalse(graph['nodes'])

    def test_delta(self):
        """A renamed local definition invalidates only its file, even with duplicate names."""
        files = {'a.sh': 'run() { leaf; }\nleaf() { :; }', 'b.sh': 'leaf() { :; }'}
        base, _ = scan(self.root/'base', files)
        self.assertEqual(calls(base), [('run', 'leaf', 1)])
        edit = {'a.sh': 'run() { leaf; }\nnew() { :; }'}
        delta, activity = scan(self.root/'delta', edit, self.root/'base')
        self.assertEqual((activity['parsed'], activity['rebound'], activity['reused']), (1, 1, 1))
        self.assertFalse(delta['links'])
        scan(self.root/'fresh', {**files, **edit})
        for name in ('graph.ctg', 'facts.cti'):
            self.assertEqual((self.root/'delta'/name).read_bytes(), (self.root/'fresh'/name).read_bytes())


if __name__ == '__main__':
    unittest.main()
