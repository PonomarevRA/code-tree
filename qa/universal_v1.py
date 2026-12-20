"""Unknown suffix regression tests and optional pinned compiler-source comparison."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
from tempfile import TemporaryDirectory
import unittest

import calibration_i7
from stream import frames, invoke


STYLE = 'typed first argument'
DEFS = 'fn one(p: *Node) !void {}\nfn two(p: *Node, x: int) !void {}\n'
CALLER = 'fn run(p: *Node) error{Lost}!void { p.one(); p.two(1); }'
LEAF = 'fn leaf(x){ return x; }\nfn run(x){\n'
PROBES = {
    'grouped': ('factory(leaf)(x);\nfactory((leaf))(x);\nreturn ((leaf))(x);', [5]),
    'long_comment': ('--[==[ ignored\nleaf(1); ]=]\n]==]\nleaf(2);', [6]),
    'long_literal': ('let text=[=[leaf(1)]=];\nleaf(2);', [4]),
    'backslash': ('const text=\n    \\\\leaf(1)\n;\nleaf(2);', [6]),
    'list': ('let text=[[leaf(1)],[leaf(3)]];\nleaf(2);', [3, 3, 4]),
}
ZIG = [
    (85, 'warnExpected', 'warnMsg', 97),
    (713, 'parseFnProto', 'parseParamDeclList', 3794),
    (714, 'parseFnProto', 'parseByteAlign', 3763),
    (715, 'parseFnProto', 'parseAddrSpace', 3262),
    (716, 'parseFnProto', 'parseLinkSection', 3244),
    (717, 'parseFnProto', 'parseCallconv', 3253),
    (720, 'parseFnProto', 'parseTypeExpr', 1789),
]


def scan(binary, files):
    """Flatten candidate groups while preserving duplicate sites."""
    groups, stats = calibration_i7.run(binary, files)
    return [link for group in groups.values() for link in group], stats


def probe(binary, body):
    """Collect strict graph and profile independently for the same anonymous input."""
    with TemporaryDirectory() as tmp:
        path = Path(tmp) / 'snapshot'
        data = b''.join(frames({'test.unknown': LEAF + body + '\n}'}))
        result = invoke(binary, 'stream', path, '--probabilistic', data=data)
        strict = invoke(binary, 'export', path)['links']
        profiles = invoke(binary, 'profile', path)['profiles']
        inferred = [e for profile in profiles for e in profile['links']]
        return dict(strict=sorted(e['line'] for e in strict),
                    profile=sorted(e['line'] for e in inferred),
                    rejected=result['inference']['rejected'])


class Universal(unittest.TestCase):
    def test_v_and_verilog(self):
        """Switch routes under a stable path and retire previous profile evidence."""
        v = ('// module wrong;\nmodule sample\nimport os\nfn leaf(){}\n'
             'fn (mut p Parser) take() (int, int) { leaf() }\nfn run(){ take() }')
        hdl = 'module sample\n(input wire clk); /* fn leaf() {} */ endmodule'
        for flags in (['--index', '--infer'], ['--semantic', '--incremental', '--probabilistic', '--segmented']):
            with self.subTest(flags=flags), TemporaryDirectory() as tmp:
                root = Path(tmp)
                files = {'lib.v': v, 'a.v': hdl}
                previous = None
                for i, edit in enumerate([files, {'a.v': v}, {'a.v': hdl}, {'lib.v': hdl}]):
                    files.update(edit)
                    target = root / str(i)
                    cold = root / ('cold' + str(i))
                    if previous is None:
                        invoke(CLI, 'stream', target, *flags, data=b''.join(frames(files)))
                    else:
                        invoke(CLI, 'update', previous, target, data=b''.join(frames(edit)))
                    invoke(CLI, 'stream', cold, *flags, data=b''.join(frames(files)))
                    for artifact in cold.iterdir():
                        self.assertEqual(artifact.read_bytes(), (target / artifact.name).read_bytes(), artifact.name)
                    graph = invoke(CLI, 'export', target)
                    for name, content in files.items():
                        route = 'native-inferred' if content == v else 'native-verilog'
                        self.assertIn(route, graph['metadata']['providers'])
                        nodes = [n for n in graph['nodes'] if n['file'] == name]
                        self.assertTrue(nodes)
                        self.assertEqual({n['provider'] for n in nodes}, {route})
                    self.assertEqual([e['name'] for e in graph['links'] if e['relation']=='calls'],
                                     ['leaf'] * list(files.values()).count(v))
                    previous = target

    def test_delimiters(self):
        """Mask comments and literals while keeping nested lists and grouped calls."""
        for key, (body, lines) in PROBES.items():
            with self.subTest(key=key):
                self.assertEqual(probe(CLI, body), dict(strict=lines, profile=lines, rejected=0))

    def test_case_patterns(self):
        """Only calls in results count. Pointer dereferences keep their receiver."""
        body = """case x {
    Some(ptr) ->
      ptr -> leaf(1)
    None -> leaf(2)
    Later(y) -> ptr -> leaf(3)
    Other -> [x, ..leaf(4)]
  }"""
        self.assertEqual(probe(CLI, body), dict(strict=[6, 8], profile=[6, 8], rejected=0))

    def test_pipelines(self):
        """Count implicit arguments, holes and local calls, never pipeline members."""
        body = """x |> leaf
x |> leaf()
x |> leaf(_)
x |> leaf(1)
x | > leaf
x |> obj.leaf()
x |> leaf |> leaf
let leaf = other
x |> leaf()"""
        lines = [3, 4, 5, 9, 9]
        self.assertEqual(probe(CLI, body), dict(strict=lines, profile=lines, rejected=0))

    def test_initializer_scope(self):
        """A let initializer sees the previous binding, even if it is a local."""
        for body, lines in [('let leaf = leaf(x); leaf(x)', [3]),
                            ('let leaf = other; let leaf = leaf(x); leaf(x)', []),
                            ('let leaf = other; leaf(x)', []),
                            ('{ let leaf = leaf(x); leaf(x) } leaf(x)', [3, 3])]:
            with self.subTest(body=body):
                self.assertEqual(probe(CLI, body), dict(strict=lines, profile=lines, rejected=0))

    def test_tuple_evidence(self):
        """Before a typed tuple result, a hash is still an opaque comment."""
        source = """#(fake(}
fn pair(x) -> #(Int, Int) { #(x, x) }
fn run(x) -> List(Int) {
  case x <= 0 {
    True -> repeat(pair(x))
    False -> [x]
  }
}
fn repeat(y) -> List(Int) { [y] }
"""
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            base = root / 'base'
            flags = ['--probabilistic', '--incremental', '--segmented']
            invoke(CLI, 'stream', base, *flags, data=b''.join(frames({'a.unknown': source})))
            graph = invoke(CLI, 'export', base)
            self.assertEqual({n['name'] for n in graph['nodes']}, {'pair', 'run', 'repeat'})
            self.assertCountEqual([e['name'] for e in graph['links']], ['repeat', 'pair'])
            profile = invoke(CLI, 'profile', base)['profiles']
            self.assertCountEqual([e['name'] for group in profile for e in group['links']], ['repeat', 'pair'])
            data = b''.join(frames({'a.unknown': 'fn run(x) { #(\n x }'}))
            cold, delta = root / 'cold', root / 'delta'
            invoke(CLI, 'update', base, delta, data=data)
            invoke(CLI, 'stream', cold, *flags, data=data)
            for command in ('export', 'profile'):
                self.assertEqual(invoke(CLI, command, delta), invoke(CLI, command, cold))
            self.assertFalse(invoke(CLI, 'export', delta)['links'])

    def test_receiver(self):
        """Use two independent signatures, including forward references and shadowing."""
        extra = ' p.one(1); p::one(); p->one(); let p = none; p.one(); }'
        sources = [CALLER[:-1] + extra + '\n' + DEFS,
                   'proc one(p: var Node) = 1\nproc two(p: var Node, y:int) = y\n'
                   'proc run(p: var Node) =\n  p.one()\n  p.two(1)']
        for source in sources:
            links, stats = scan(CLI, {'a.unknown': source})
            self.assertEqual((stats['edges'], stats['rejected']), (0, 0))
            self.assertEqual([(e['name'], e['type'], e['style'], e['arity']) for e in links],
                             [('one', 'Node', STYLE, 1), ('two', 'Node', STYLE, 2)])

    def test_controls(self):
        """Ordinary values, wrong types, duplicate signatures and repeated uses give no rule."""
        for source in [(DEFS + CALLER).replace('*Node', 'Node'),
                       (DEFS + CALLER).replace('*Node', 'int'),
                       DEFS.replace('*Node', 'Node') + CALLER,
                       DEFS + CALLER.replace('*Node', '*Other'),
                       DEFS + CALLER.replace('p.two(1)', 'p.one()'),
                       DEFS + CALLER.replace('p.two(1)', 'p.two()'),
                       DEFS + 'fn one(p: *Node) !void {}\n' + CALLER]:
            with self.subTest(source=source):
                links, stats = scan(CLI, {'a.unknown': source})
                self.assertEqual((links, stats['edges'], stats['rejected']), ([], 0, 0))
                self.assertGreaterEqual(stats['nodes'], 3)
        links, _ = scan(CLI, {'a.unknown': DEFS, 'b.unknown': CALLER})
        self.assertFalse(links)

    def test_explicit_method(self):
        """An explicit method must not teach a receiver rule for an unrelated function."""
        source = 'class Node { fn one() {} }\n' + DEFS + CALLER
        links, _ = scan(CLI, {'a.unknown': source})
        self.assertEqual([(e['name'], e['owner'], e['style']) for e in links],
                         [('one', 'Node', 'receiver(...)')])

    def test_retraction(self):
        """Changing the signature invalidates evidence even if both calls remain."""
        with TemporaryDirectory() as tmp:
            base, delta, cold = [Path(tmp)/s for s in ('base', 'delta', 'cold')]
            flags = ('--incremental', '--segmented', '--probabilistic')
            peer = {'b.unknown': 'fn skip() {}'}
            source = {'a.unknown': DEFS + CALLER}
            changed = {'a.unknown': DEFS.replace('two(p: *Node', 'two(p: *Other') + CALLER}
            invoke(CLI, 'stream', base, *flags, data=b''.join(frames(source | peer)))
            self.assertEqual(len(invoke(CLI, 'profile', base)['profiles'][0]['links']), 2)
            step = invoke(CLI, 'update', base, delta, data=b''.join(frames(changed)))
            self.assertEqual(step['parsed'], 1)
            invoke(CLI, 'stream', cold, *flags, '--jobs', '2', data=b''.join(frames(peer | changed)))
            self.assertTrue(invoke(CLI, 'verify', delta)['verified'])
            self.assertEqual(invoke(CLI, 'profile', delta)['profiles'][0]['links'], [])
            for name in ('profile.ctp', 'graph.ctg'):
                self.assertEqual((cold/name).read_bytes(), (delta/name).read_bytes())


def zig_match(lines, edge):
    """Check p.method() and both declarations independently against ASCII source locations."""
    site = lines[edge['line']-1][edge['column']-3:]
    caller = lines[edge['callerLine']-1]
    target = lines[edge['targetLine']-1]
    return (edge['receiver'] == 'p' and edge['type'] == 'Parse' and
            site.startswith('p.' + edge['name'] + '(') and 'p: *Parse' in caller and
            re.search(r'\bfn ' + re.escape(edge['name']) + r'\(p: \*Parse\b', target))


def compare(binary, directory, require_new):
    """Check frozen sites without treating all additional predictions as ground truth."""
    report = {}
    for name, (_, digest) in calibration_i7.SOURCES.items():
        raw = (directory/name).read_bytes()
        if sha256(raw).hexdigest() != digest:
            raise ValueError(name + ' digest mismatch')
        text = raw.decode()
        links, row = scan(binary, {'x.unknown': text})
        sites = {(e['line'], e['caller'], e['name'], e['targetLine']) for e in links}
        row['old_sites'] = len(sites.intersection(calibration_i7.SITES[name]))
        if row['old_sites'] != len(calibration_i7.SITES[name]) or row['rejected']:
            raise ValueError((name, row))
        if name == 'Parse.zig':
            typed = [e for e in links if e['style'] == STYLE]
            lines = text.splitlines()
            row['typed'] = len(typed)
            row['concordant'] = sum(1 for e in typed if zig_match(lines, e))
            row['new_sites'] = len(sites.intersection(ZIG))
            if require_new and (row['new_sites'] != len(ZIG) or row['concordant'] != len(typed)):
                raise ValueError((name, row, sorted(set(ZIG)-sites)))
        report[name] = row
    return dict(compilers=report, probes={k: probe(binary, b) for k, (b, _) in PROBES.items()})


if __name__ == '__main__':
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument('binary')
    args.add_argument('--compilers', type=Path)
    args.add_argument('--before')
    options = args.parse_args()
    CLI = options.binary
    if options.compilers:
        results = {'after': compare(CLI, options.compilers, True)}
        if options.before:
            results['before'] = compare(options.before, options.compilers, False)
        print(json.dumps(results, indent=2, sort_keys=True))
    else:
        unittest.main(argv=[__file__])
