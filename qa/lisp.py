"""Public graph contracts for Lisp readers, lexical calls and incremental imports."""
import json
import sys
import unittest

from cache_check import rows
import stream
from stream import invoke


class Lisp(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Read nodes and edge coordinates as an ordinary graph client."""
        return invoke(stream.BINARY, 'export', self.snapshot)

    def calls(self):
        """Retain repeated call sites and both endpoints, excluding structural links."""
        graph = self.graph()
        nodes = {node['id']: node for node in graph['nodes']}
        return [(nodes[link['source']], link, nodes[link['target']])
                for link in graph['links'] if link['relation'] == 'calls']

    def names(self):
        """Project calls to name pairs for unambiguous fixtures."""
        return sorted((source['name'], target['name']) for source, _, target in self.calls())

    def assert_cold(self):
        """Compare optional profile and secondary indexes against a separate rebuild."""
        cold = self.root / ('cold-' + str(next(self.serial)))
        data = b''.join(stream.frames(self.files))
        invoke(stream.BINARY, 'stream', cold, '--index', *self.flags, data=data)
        self.assertEqual({p.name for p in cold.iterdir()}, {p.name for p in self.snapshot.iterdir()})
        for path in cold.iterdir():
            self.assertEqual(path.read_bytes(), (self.snapshot / path.name).read_bytes(), path.name)

    def test_registered_routes(self):
        """Common Lisp-like spellings route natively without opting into inference."""
        examples = {
            'native-racket': (('rkt', 'rktl'), '#lang racket/base\n(define (again x) (again x))'),
            'native-scheme': (('scm', 'ss', 'sld', 'sls'), '(define (again x) (again x))'),
            'native-lisp': (('lisp', 'lsp', 'cl', 'el'), '(defun again (x) (again x))'),
            'native-clojure': (('clj', 'cljs', 'cljc'), '(defn again [x] #_(again 0) (again x))'),
        }
        files, providers = {}, {}
        for provider, (suffixes, text) in examples.items():
            for suffix in suffixes:
                path = 'sample.' + suffix
                files[path] = text
                providers[path] = provider
        self.step(files)
        self.assertEqual({n['file']: n['provider'] for n in self.graph()['nodes']}, providers)
        endpoints = [(s['file'], t['file']) for s, _, t in self.calls()]
        self.assertEqual(sorted(endpoints), [(p, p) for p in sorted(files)])

    def test_clojure_discards(self):
        """Discarded definitions and shadowed Clojure variables never create direct links."""
        self.step({'core.clj': '(ns sample.core)\n'
                               '#_(defn ghost [x] (ghost x))\n'
                               '(defn- step! [x] x)\n'
                               '(defn run "doc" [x]\n'
                               '  #_(step! 0)\n'
                               '  (let [step! (step! x)] (step! x)))'})
        self.assertEqual(sorted(n['name'] for n in self.graph()['nodes']), ['run', 'step!'])
        self.assertEqual(self.names(), [('run', 'step!')])
        self.assertEqual(self.calls()[0][1]['line'], 6)

    def test_punctuation_and_coordinates(self):
        """Count UTF-16 columns after astral characters, CRLF and bar identifiers."""
        line = '  (list "😀" (even-count? n) (|two words| n)))'
        self.step({'names.rkt': '#lang racket/base\r\n(define (even-count? n) n)\r\n'
                                '(define (|two words| n) n)\r\n(define (run! n)\r\n' + line})
        self.assertEqual(self.names(), [('run!', 'even-count?'), ('run!', '|two words|')])
        for source, link, target in self.calls():
            self.assertEqual((source['line'], link['line']), (4, 5))
            before = line[:line.index(target['name'])]
            self.assertEqual(link['column'], len(before.encode('utf-16-le')) // 2 + 1)

    def test_reader_boundaries(self):
        """Comments, vectors, strings and quoted data cannot publish executable code."""
        src = r'''#!/usr/bin/env racket
#lang racket/base
#| #| nested |# (define (ghost1 x) x) |#
#; #; (define (ghost2 x) x) (define (ghost3 x) x)
'(define (ghost4 x) x)
(define (leaf x) x)
(define (run x)
  (list #\) "PRIVATE_SENTINEL \" (leaf 1)" ; (leaf 2)
        #;(leaf 3) '(leaf 4) (quote (leaf 5)) #'(leaf 6)
        #; #0=(leaf 8) #| nested #| (leaf 9) |# |#
        #<<TEXT
(leaf 10)
TEXT
        #((leaf 7)) (leaf x)))
'''
        self.step({'data.rkt': src})
        self.assertEqual(sorted(n['name'] for n in self.graph()['nodes']), ['leaf', 'run'])
        self.assertEqual(self.names(), [('run', 'leaf')])
        self.assertNotIn('PRIVATE_SENTINEL', json.dumps(self.graph()))
        for row in rows(self.snapshot):
            self.assertNotIn(b'PRIVATE_SENTINEL', row)

    def test_chez_symbols(self):
        """Standalone quoted braces and backslash symbols are data in Chez sources."""
        self.step({'literal.ss': r"""(define (leaf x) x)
(define (run n) (list (list '{) (list '}) (list '|\|) (leaf n)))"""})
        self.assertEqual(self.names(), [('run', 'leaf')])

    def test_quasiquote(self):
        """Only expressions escaping to the active quotation depth are executable."""
        self.step({'data.scm': '(define (leaf x) x)\n'
                               '(define (run x)\n'
                               '  `((leaf 0)\n'
                               '    ,(leaf 1)\n'
                               '    ,@(leaf 2)\n'
                               '    `(,(leaf 3))))'})
        self.assertEqual(sorted(e['line'] for _, e, _ in self.calls()), [4, 5])

    def test_lexical_bindings(self):
        """Parallel let initializers see the enclosing scope, unlike let* and letrec."""
        self.step({'let.scm': '(define (pick x) x)\n'
                              '(define (as-arg pick) (pick 0))\n'
                              '(define (run f)\n'
                              '  (let ((pick f) (x (pick 1))) (pick x))\n'
                              '  (let* ((pick f) (x (pick 2))) (pick x))\n'
                              '  (letrec ((pick f) (x (pick 3))) (pick x))\n'
                              '  (lambda (pick) (pick 4))\n'
                              '  (pick 5))'})
        self.assertEqual(sorted(e['line'] for _, e, _ in self.calls()), [4, 8])

    def test_nested_scope(self):
        """Resolve local recursion, forward references and an identical outer spelling."""
        self.step({'nested.rkt': '(define (work n) n)\n'
                                 '(define (outer n)\n'
                                 '  (define (first n) (work n))\n'
                                 '  (define (work n) (work n))\n'
                                 '  (first n))\n'
                                 '(define (other n) (first n) (work n))'})
        sites = [(s['line'], t['line']) for s, _, t in self.calls()]
        self.assertEqual(sorted(sites), [(2, 3), (3, 4), (4, 4), (6, 1)])

    def test_named_lambda_and_arity(self):
        """Optional, disjoint and rest arguments admit only supported positional arities."""
        self.step({'arity.rkt': '(define one (lambda (x) x))\n'
                                '(define two (λ (x [y 1]) x))\n'
                                '(define (many x . tail) x)\n'
                                '(define gap (case-lambda [() 0] [(x y) 2]))\n'
                                '(define (run)\n'
                                '  (one) (one 1) (one 1 2)\n'
                                '  (two) (two 1) (two 1 2) (two 1 2 3)\n'
                                '  (many) (many 1) (many 1 2 3)\n'
                                '  (gap) (gap 1) (gap 1 2) (gap 1 2 3))'})
        sites = [(e['line'], e['column'], t['name']) for _, e, t in self.calls()]
        self.assertEqual(sorted(sites), [(6, 10, 'one'), (7, 10, 'two'), (7, 18, 'two'),
                                         (8, 11, 'many'), (8, 20, 'many'),
                                         (9, 4, 'gap'), (9, 18, 'gap')])

    def test_named_let(self):
        """A recursive loop word stays inside its named let body."""
        self.flags = ['--probabilistic']
        text = ('(define (loop n) n)\n'
                '(define (start n)\n'
                '  (let loop ((x (loop n)))\n'
                '    (if (> x 0) (loop (- x 1)) x))\n'
                '  (loop n))')
        self.step({'loop.scm': text, 'loop.zzq': text})
        expected = [(3, 1), (4, 3), (5, 1)]
        for name in self.files:
            sites = [(e['line'], t['line']) for s, e, t in self.calls() if s['file'] == name]
            self.assertEqual(sorted(sites), expected)
        group = invoke(stream.BINARY, 'profile', self.snapshot)['profiles'][0]
        self.assertEqual(sorted((e['line'], e['targetLine']) for e in group['links']), expected)

    def test_overlapping_arities(self):
        """Multiple alternatives of a single procedure are one target."""
        self.step({'many.rkt': '(define many (case-lambda [(x) x] [(x . rest) x]))\n'
                               '(define (run) (many 1) (many 2 3) (many))'})
        self.assertEqual(self.names(), [('run', 'many'), ('run', 'many')])

    def test_loop_bindings(self):
        """Loop bindings shadow procedure names after their initializers."""
        self.step({'for.rkt': '(define (f x) x)\n'
                              '(define (run n)\n'
                              '  (for/list ([f (f n)]) (f n))\n'
                              '  (for*/list ([f (f n)] [z (f n)]) (f n))\n'
                              '  (do ((f (f n) (f n))) ((f n) (f n)) (f n))\n'
                              '  (f n))'})
        sites = [(e['line'], e['column']) for _, e, _ in self.calls()]
        self.assertEqual(sorted(sites), [(3, 18), (4, 19), (5, 12), (6, 4)])

    def test_inferred_prefix_data(self):
        """A hidden suffix and a leading comment must still preserve quote boundaries."""
        self.flags = ['--infer']
        src = '; preface\n(define (leaf x) x)\n(define (run x) (list (leaf x) (quote (leaf 0))))'
        self.step({'sample.qq': src})
        self.assertEqual(self.names(), [('run', 'leaf')])
        self.assertEqual(self.calls()[0][1]['reason'], 'inferred-local')
        self.step({'sample.qq': src.replace('(leaf x) (quote', '#;(leaf x) (quote')})
        self.assertFalse(self.calls())

    def test_unrelated_inference(self):
        """A hash comment or a shebang must not redirect brace syntax to a Lisp reader."""
        self.flags = ['--probabilistic']
        self.step({'a.zzq': '# define terms\nfn foo(x) { return foo(x); }',
                   'b.zzq': '#!/usr/bin/env mylang\nfn go(x) {return defined(x);} fn defined(x){return x;}'})
        self.assertEqual(self.names(), [('foo', 'foo'), ('go', 'defined')])
        group = invoke(stream.BINARY, 'profile', self.snapshot)['profiles'][0]
        self.assertEqual(sorted(e['name'] for e in group['links']), ['defined', 'foo'])

    def test_bad_datums(self):
        """Malformed input discards earlier observations in that file only."""
        errors = ['([)]', '(dangling', '"escaped\\', '#| never', '#;', "'", '|never']
        files = {f'bad{i}.scm': '(define (early x) x)\n' + bad for i, bad in enumerate(errors)}
        files['good.scm'] = '(define (ok n) (ok n))'
        self.step(files)
        self.assertEqual(self.graph()['metadata']['providers']['native-scheme']['errors'], len(errors))
        self.assertEqual([n['name'] for n in self.graph()['nodes']], ['ok'])
        self.assertEqual(self.names(), [('ok', 'ok')])

    def test_module_delta(self):
        """Changing one export rebinds untouched importers and preserves all snapshot files."""
        self.flags = ['--semantic', '--incremental', '--segmented']
        body = '(define (public x) x)\n(define (private x) x)\n'
        lib = '(provide public)\n' + body
        self.step({'pkg/lib.rkt': lib,
                   'pkg/main.rkt': '(require "lib.rkt")\n(define (run n) (public n) (private n))',
                   'other/lib.rkt': lib,
                   'other/peer.rkt': '(define (peer n) (public n))'})
        self.assertEqual(self.names(), [('run', 'public')])
        self.assertEqual(self.calls()[0][2]['file'], 'pkg/lib.rkt')
        for text in (body, lib, None, lib):
            with self.subTest(export=text):
                self.step({'pkg/lib.rkt': text})
                self.assertEqual(self.names(), [('run', 'public')] if text == lib else [])
                self.assert_cold()

    def test_racket_renames(self):
        """The external name, import alias and prefix must select the actual definition."""
        self.flags = ['--semantic', '--incremental', '--segmented']
        files = {
            'mod/lib.rkt': '(provide (rename-out [foo bar]) also)\n'
                           '(define (foo x) x)\n(define (also x) x)',
            'mod/use.rkt': '(require (only-in "lib.rkt" [bar alias]))\n'
                           '(define (use n) (alias n) (bar n) (foo n) (also n))',
            'app.rkt': '(require (prefix-in p: "mod/lib.rkt"))\n'
                       '(define (app n) (p:bar n) (foo n) (p:foo n) (bar n))',
        }
        self.step(files)
        self.assertEqual(self.names(), [('app', 'foo'), ('use', 'foo')])
        self.step({'mod/lib.rkt': files['mod/lib.rkt'].replace('[foo bar]', '[foo changed]')})
        self.assertFalse(self.calls())
        self.assert_cold()

    def test_import_collision(self):
        """Competing module exports suppress the call until one source withdraws its name."""
        self.flags = ['--semantic', '--incremental', '--segmented']
        first = '(provide hit) (define (hit x) x)'
        second = '(provide hit) (define (hit x y) x)'
        self.step({'a.rkt': first, 'b.rkt': second,
                   'client.rkt': '(require "a.rkt" "b.rkt") (define (use n) (hit n))'})
        self.assertFalse(self.calls())
        self.step({'b.rkt': '(define (hit x y) x)'})
        self.assertEqual(self.names(), [('use', 'hit')])
        self.assert_cold()
        self.step({'b.rkt': second})
        self.assertFalse(self.calls())
        self.assert_cold()

    def test_import_filters(self):
        """Scheme import sets and relative Racket paths preserve alias and exclusion rules."""
        self.step({
            'lib.sld': '(define-library (my api) (export (rename f g) h)\n'
                       '  (begin (define (f n) n) (define (h n) n)))',
            'only.scm': '(import (only (my api) g)) (define (a x) (g x) (f x) (h x))',
            'except.scm': '(import (except (my api) g)) (define (b x) (g x) (h x))',
            'rename.scm': '(import (rename (my api) (g k))) (define (c x) (k x) (g x) (h x))',
            'prefix.scm': '(import (prefix (my api) p:)) (define (d x) (p:g x) (p:f x) (g x))',
            'lib.rkt': '(provide (all-defined-out)) (define (f n) n) (define (h n) n)',
            'app/use.rkt': '(require (rename-in "../lib.rkt" [f k])) (define (e n) (k n) (f n))',
            'app/except.rkt': '(require (except-in "../lib.rkt" f)) (define (j n) (f n) (h n))',
        })
        self.assertEqual(self.names(), [('a', 'f'), ('b', 'h'), ('c', 'f'), ('c', 'h'),
                                        ('d', 'f'), ('e', 'f'), ('j', 'h')])

    def test_scheme_library(self):
        """Only a matching library identity and an explicit export can create a remote call."""
        self.flags = ['--semantic', '--incremental', '--segmented']
        lib = '(define-library (test math)\n  (export odd-sum?)\n  (import (scheme base))\n' \
              '  (begin (define (odd-sum? x) x) (define (hidden x) x)))'
        self.step({'mod.sld': lib,
                   'main.scm': '(import (scheme base) (test math))\n'
                               '(define (run n) (odd-sum? n) (hidden n))',
                   'wrong.scm': '(import (elsewhere math))\n(define (wrong n) (odd-sum? n))'})
        self.assertEqual(self.names(), [('run', 'odd-sum?')])
        self.step({'duplicate.sld': lib.replace('(odd-sum? x)', '(odd-sum? x y)')})
        self.assertFalse(self.calls())
        self.assert_cold()
        self.step({'duplicate.sld': None})
        self.assertEqual(self.names(), [('run', 'odd-sum?')])
        self.assert_cold()

    def test_unknown_prefix_profile(self):
        """Keep experimental candidates isolated from registered provider outputs."""
        self.flags = ['--probabilistic', '--incremental', '--segmented']
        text = '(define (half-value x) x)\n(define (sum! x) (half-value x))'
        self.step({'lib.zzq': text, 'lib.rkt': text, 'lib.scm': text})
        self.assertEqual(self.names(), [('sum!', 'half-value')] * 3)
        groups = invoke(stream.BINARY, 'profile', self.snapshot)['profiles']
        self.assertEqual([p['language'] for p in groups], ['zzq'])
        self.assertTrue({'declaration', 'call'} <= {r['kind'] for r in groups[0]['rules']})
        self.assertEqual([e['name'] for e in groups[0]['links']], ['half-value'])
        self.step({'lib.zzq': text.replace('(half-value x))', "'(half-value x))")})
        self.assertEqual(self.names(), [('sum!', 'half-value')] * 2)
        self.assertEqual(invoke(stream.BINARY, 'profile', self.snapshot)['profiles'][0]['links'], [])
        self.assert_cold()

    def test_weak_prefix_rule(self):
        """A novel definition convention needs independent support in its language group."""
        self.flags = ['--probabilistic', '--incremental', '--segmented']
        self.step({'first.zzq': '(def-task (half-value x) x)'})
        initial = invoke(stream.BINARY, 'profile', self.snapshot)['profiles'][0]
        self.assertFalse(initial['nodes'])
        self.step({'second.zzq': '(def-task (run x) (half-value x))'})
        learned = invoke(stream.BINARY, 'profile', self.snapshot)['profiles'][0]
        self.assertEqual(sorted(n['name'] for n in learned['nodes']), ['half-value', 'run'])
        self.assertEqual([(e['caller'], e['name'], e['crossFile']) for e in learned['links']],
                         [('run', 'half-value', True)])
        self.assertFalse(self.calls())
        self.assert_cold()
        self.step({'second.zzq': None})
        self.assertEqual(invoke(stream.BINARY, 'profile', self.snapshot)['profiles'][0], initial)
        self.assert_cold()

    def test_prefix_control(self):
        """Passing a variable called define or showing syntax in a comment is insufficient."""
        self.flags = ['--probabilistic']
        self.step({'a.zzq': '# example\nfn run(define) { return run(define); }',
                   'b.zzq': '# (define (foo x) x)\nfn run(x) { return run(x); }'})
        self.assertEqual(self.names(), [('run', 'run')] * 2)

    def test_recursive_shadow(self):
        """The loop name shadows the outer parameter only inside the body."""
        self.step({'one.scm': '(define (outer f) (let f ((n (f 1))) (f n)) (f 1))',
                   'two.scm': '(define (outer f) (let f ((f 1)) (f 1)))'})
        self.assertEqual(self.names(), [('f', 'f')])
        self.assertEqual(self.calls()[0][0]['file'], 'one.scm')

    def test_inner_procedure_shadow(self):
        """An internal definition supersedes an outer parameter inside its own body scope."""
        self.flags = ['--probabilistic']
        text = '(define (outer f) (define (inner) (define (f n) n) (f 1)) (inner) (f 2))'
        self.step({'one.zzq': text, 'two.scm': text})
        expected = [('inner', 'f'), ('outer', 'inner')]
        self.assertEqual(self.names(), sorted(expected * 2))
        group = invoke(stream.BINARY, 'profile', self.snapshot)['profiles'][0]
        self.assertEqual(sorted((e['caller'], e['name']) for e in group['links']), expected)

    def test_collection_values(self):
        """Vector and map elements are evaluated without invoking the first value."""
        self.flags = ['--infer']
        text = ('(defn leaf [x] x)\n'
                '(defn run [x] (do [leaf x] {leaf x} [(leaf x)]\n'
                '  (loop [leaf (leaf x)] (leaf x))))')
        self.step({'mod.clj': text, 'other.zzq': text})
        for name in self.files:
            self.assertEqual([e['line'] for s, e, _ in self.calls() if s['file'] == name], [2, 3])


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
