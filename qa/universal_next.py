"""Unknown suffix controls and optional offline replay of the compiler manifest."""
import argparse
from collections import Counter
import json
from pathlib import Path
import tempfile
import unittest

import compiler_plugins
import stream


HEADERS = """func take(n int) *ast.Node { return nil }
func split(n int) (*ast.Node, error) { return take(n), nil }
func (r *Reader) read(n int) *ast.Node { return split(n) }
func run(n int) { read(n); obj.take(n); take(); take(n); }
func shadow(take) { take(1) }
"""


class UniversalNext(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def check_calls(self, source, expected):
        """Require the same local call sites in the strict graph and the optional profile."""
        self.flags = ['--probabilistic', '--incremental', '--segmented']
        self.step({'sample.unknown': source})
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(graph['metadata']['inference']['rejected'], 0)
        profile = stream.invoke(stream.BINARY, 'profile', self.snapshot)['profiles']
        candidates = [edge for group in profile for edge in group['links']]
        for edges in (graph['links'], candidates):
            self.assertCountEqual([(edge['line'], edge['name']) for edge in edges], expected)
        return [n['name'] for n in graph['nodes']]

    def test_results(self):
        """Keep receiver methods separate from free functions and honor shadowing and arity."""
        names = self.check_calls(HEADERS, [(2, 'take'), (3, 'split'), (4, 'take')])
        self.assertCountEqual(names, ['take', 'split', 'read', 'run', 'shadow'])
        changed = HEADERS.replace('*ast.Node { return nil }', '*ast.Node;')
        names = self.check_calls(changed, [(3, 'split')])
        self.assertNotIn('take', names)

    def test_multiple_values(self):
        """A public function returning two values still receives three input arguments."""
        source = """pub fn convert(s string) !u64 {
    value, err := digits(s, 10, 64)
    return value
}
pub fn digits(s string, base int, bits int) (u64, int) { return 0, 1 }
"""
        self.assertCountEqual(self.check_calls(source, [(2, 'digits')]), ['convert', 'digits'])

    def test_expressions(self):
        """Reject prototypes, calls followed by arithmetic, and incomplete result lists."""
        source = """func a(x) * T {}
func b(x) *T;
func c(x) (T) {}
func d(x) (a+b, T) {}
func e(x) (T,) {}
func f(x) (T, make()) {}
func g(x) (T, T);
h() *T {}
factory()(x,y) {}
Invoice count = received
"""
        self.assertFalse(self.check_calls(source, []))

    def test_members(self):
        """Only an explicit dereference inside a block can override comment syntax."""
        source = """fn leaf(x){return x;}
fn run(p) {
 (*p)->leaf(0);
 (*p)->field = leaf(1);
 if (ready &&
     (*p)->field) { leaf(2); }
 (* comment (* leaf(3) *) leaf(4) *)
 (*p) now a comment with leaf(5) *)
 leaf(6);
}
(*p)->field is documentation for fn ghost() { leaf(7); } *)
"""
        names = self.check_calls(source, [(4, 'leaf'), (6, 'leaf'), (9, 'leaf')])
        self.assertCountEqual(names, ['leaf', 'run'])

    def test_incomplete(self):
        """Unterminated comments and delimiters must invalidate the complete file."""
        self.flags = ['--infer']
        self.step({'a.unknown': HEADERS + '(*note',
                   'b.unknown': HEADERS + 'fn run() {\n (*p)->value = take(1);'})
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        self.assertEqual(graph['metadata']['inference']['rejected'], 2)
        self.assertFalse(graph['nodes'] or graph['links'])


# Source-inspected pairs of call and definition lines, independent of node identifiers.
SITES = {
    'blocks.c': {(89, 72), (1016, 376), (1040, 745)},
    'parser.go': {(263, 98), (576, 98), (2419, 113), (2629, 2676), (2688, 2676)},
    'scanner.go': {(244, 299), (261, 299)},
}


def scan(cli, files):
    """Use one transient snapshot per scan. Preserve the source bytes on the wire."""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'snapshot'
        stream.invoke(cli, 'stream', path, '--infer', data=b''.join(stream.frames(files)))
        if not stream.invoke(cli, 'verify', path)['verified']:
            raise ValueError('invalid snapshot')
        return stream.invoke(cli, 'export', path)


def positions(graph, original):
    """Compare exact declaration and call positions across providers, including duplicates."""
    nodes = {}
    for node in graph['nodes']:
        nodes[node['id']] = (original[node['file']], node['line'], node['column'], node['name'])
    calls = Counter()
    for edge in graph['links']:
        if edge['relation'] == 'calls':
            calls[nodes[edge['source']], edge['line'], edge['column'], nodes[edge['target']]] += 1
    return {'nodes': Counter(nodes.values()), 'links': calls}


def additions(previous, after, originals):
    """Group added positions by file, checking that every baseline record survived intact."""
    old = positions(previous, originals)
    current = positions(after, originals)
    changed = {}
    for key in current:
        compiler_plugins.preserved(previous, after, key)
        for site, count in (current[key] - old[key]).items():
            path = site[0] if key == 'nodes' else site[0][0]
            if path not in changed:
                changed[path] = {'nodes': Counter(), 'links': Counter()}
            changed[path][key][site] = count
    return changed


def comparison(before, after, originals, files):
    """Compare only new positions. Isolate each repository for the provider cross-check."""
    previous = scan(before, files)
    changed = additions(previous, after, originals)
    report = {}
    for name, path in originals.items():
        if path not in changed:
            continue
        native = positions(scan(before, {path: files[name]}), {path: path})
        row = {}
        for key, sites in changed[path].items():
            row['added_' + key] = sum(sites.values())
            row['unmatched_' + key] = sum((sites - native[key]).values())
        report[path] = row
    return dict(inference=previous['metadata']['inference'], preserved_nodes=len(previous['nodes']),
                preserved_links=len(previous['links']), changes=report)


def replay(cli, directory, before):
    """Keep every old masked fact. Provider agreement is a cross-check, not ground truth."""
    compiler_plugins.inputs(directory, False)
    paths = sorted(directory.iterdir())
    originals = {f'{i}.unknown': path.name for i, path in enumerate(paths)}
    files = {name: (directory / path).read_bytes().decode() for name, path in originals.items()}
    after = scan(cli, files)
    facts = positions(after, originals)
    observed = {(target[0], line, target[1]) for _, line, _, target in facts['links']}
    expected = {(path, line, target) for path, pairs in SITES.items() for line, target in pairs}
    if expected - observed:
        raise ValueError(sorted(expected - observed))
    report = dict(files=len(paths), sampled_sites=len(expected), inference=after['metadata']['inference'],
                  nodes=len(after['nodes']), links=len(after['links']))
    if before:
        report['baseline'] = comparison(before, after, originals, files)
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('--compilers', type=Path)
    parser.add_argument('--before', type=Path)
    args = parser.parse_args()
    stream.BINARY = args.binary
    if args.compilers:
        print(json.dumps(replay(args.binary, args.compilers, args.before), indent=2))
    else:
        unittest.main(argv=[__file__])
