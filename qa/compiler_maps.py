"""Build source-only compiler maps, comparing repeated call sites across CLI revisions."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import tempfile

from compiler_plugins import inputs
from open_corpus import measure
from stream import invoke


def sources(root, compilers, research, luau):
    """Keep independent projects isolated, even when they share names and suffixes."""
    inputs(compilers, False)
    yield 'compilers', compilers
    yield 'core', root
    if research:
        yield 'pegen', research / 'cpython/Tools/peg_generator/pegen'
        yield 'cpython', research / 'cpython/Parser'
        yield 'javac', research / 'openjdk/src/jdk.compiler/share/classes/com/sun/tools/javac/parser'
        yield 'go', research / 'go/src/cmd/compile/internal/syntax'
        yield 'v8', research / 'v8/src/parsing'
    if luau:
        yield 'luau-ast', luau / 'Ast'
        yield 'luau-compiler', luau / 'Compiler'


def calls(graph):
    """Separate a changed caller from a changed target, retaining repeated physical sites."""
    nodes = {node['id']: (node['file'], node['line'], node['column'], node['name'])
             for node in graph['nodes']}
    sites, exact = Counter(), Counter()
    for link in graph['links']:
        if link['relation'] != 'calls':
            continue
        caller = nodes[link['source']]
        site = (caller[0], link['line'], link['column'], nodes[link['target']])
        sites[site] += 1
        exact[site, caller] += 1
    return sites, exact


def analyze(cli, name, source, destination, reference):
    """Retain raw snapshots for inspection and report only counts and digests."""
    flags = ['--semantic', '--incremental', '--segmented', '--docs']
    if name == 'compilers':
        flags.append('--probabilistic')
    stats = measure(cli, source, destination, flags)
    if 'failed' in stats:
        raise ValueError(f'{name} contains unsupported text')
    graph = invoke(cli, 'export', destination)
    stats['manifest'] = graph['metadata']['manifestFnv64']
    stats['files'] = sum(row['files'] for row in stats['providers'].values())
    stats['errors'] = sum(row['errors'] for row in stats.pop('providers').values())
    if not stats['files']:
        raise ValueError(f'empty compiler map {name}')
    with (destination / 'docs.ndjson').open('rb') as stream:
        stats['documented'] = sum(1 for line in stream if line.strip())
    sites, exact = calls(graph)
    if reference is None:
        reference = (stats['manifest'], sites, exact)
    manifest, prior, old_exact = reference
    if stats['manifest'] != manifest:
        raise ValueError(f'source drift in {name}')
    stats['calls'] = sum(sites.values())
    stats['newSites'] = sum((sites - prior).values())
    stats['lostSites'] = sum((prior - sites).values())
    stats['callerChanges'] = sum((old_exact - exact).values()) - stats['lostSites']
    return stats, reference


def compare(args):
    """Only the last revision persists. Never replace a previously published map."""
    projects = list(sources(args.core, args.compilers, args.research, args.luau))
    for name, source in projects:
        if not source.is_dir() or args.maps.resolve().is_relative_to(source.resolve()):
            raise ValueError(f'check input and output roots for {name}')
    args.maps.mkdir(parents=True, exist_ok=False)
    references = {}
    for index, cli in enumerate(args.binaries):
        with tempfile.TemporaryDirectory() as work:
            root = args.maps if index == len(args.binaries)-1 else Path(work)
            stats = {}
            for name, source in projects:
                stats[name], references[name] = analyze(cli, name, source, root/name, references.get(name))
            yield dict(iteration=index, binary=sha256(cli.read_bytes()).hexdigest(),
                       version=invoke(cli, '--version'), projects=stats)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--core', type=Path, default=Path('src'))
    parser.add_argument('--compilers', type=Path, required=True)
    parser.add_argument('--maps', type=Path, required=True)
    parser.add_argument('--research', type=Path)
    parser.add_argument('--luau', type=Path)
    parser.add_argument('binaries', nargs='+', type=Path)
    options = parser.parse_args()
    data = json.dumps(list(compare(options)), indent=2, sort_keys=True)
    (options.maps / 'analysis.json').write_text(data + '\n', encoding='utf-8')
    print(data)
