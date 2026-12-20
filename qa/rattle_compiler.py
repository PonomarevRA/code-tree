"""Check an offline, pinned sample of Rattle's own compiler and proofs via Code Tree."""
import argparse
from collections import Counter, defaultdict
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import tempfile

from stream import MAGIC, frames, invoke


REVISION = '3237c1496bb7566637d2bacf51c67d8c984d4e56'
DIGEST = 'b502da0b77c439c8b9a899b39cd6fe548fbc3d1e7c738e6d46afcd07a2bbba13'
PARSER = 'compiler/syntax/src/parser.rt'
CHUNKS = 'examples/chunks/src/lib.rt'
SPECS = 'examples/chunks/specs/Lib.antt'
PROOFS = 'examples/chunks/proofs/Lib.antt'
PARSING = 'compiler/syntax/specs/Parsing.antt'

# These narrow patterns cover the line-oriented forms in this pinned source sample.
DECL = re.compile(r'\s*(?:(?:pub(?:\(\w+\))?|unsafe|const)\s+)*(fn|struct|enum|type|trait)\s+(\w+)')
CLAUSE = re.compile(r'\s*(requires|ensures|panics_only_if)\b')
ANTT = re.compile(r'\s*(?:abbrev |unfoldable )?pub ([\w-]+)(?: \{.*?\})? :')

# Reviewed caller, use site and target declaration. Keep the full spelling for
# qualified terms because the column belongs to the start of the expression.
SITES = (
    (PARSER, 68, 73, 'too_long', PARSER, 79),
    (PARSER, 68, 75, 'read_file', PARSER, 107),
    (PARSER, 79, 83, 'read_file', PARSER, 107),
    (PARSER, 91, 95, 'read_file', PARSER, 107),
    (PARSER, 100, 103, 'read_file', PARSER, 107),
    (PARSER, 107, 111, 'new', 'compiler/syntax/src/tree.rt', 48),
    (PARSER, 107, 112, 'new', PARSER, 454),
    (PARSER, 107, 112, 'source', 'compiler/syntax/src/input.rt', 210),
    (PARSER, 107, 113, 'find_forbidden', 'compiler/syntax/src/scan.rt', 516),
    (PARSER, 107, 115, 'file', 'compiler/syntax/src/parser/items.rt', 59),
    (PARSER, 121, 128, 'read_body', PARSER, 141),
    (PARSER, 132, 138, 'read_body', PARSER, 141),
    (CHUNKS, 10, 20, 'between', CHUNKS, 26),
    (CHUNKS, 56, 63, 'each_chunk', CHUNKS, 10),
    (SPECS, 22, 25, 'chunk', SPECS, 14),
    (SPECS, 28, 30, 'HasChunks', SPECS, 18),
    (SPECS, 28, 30, 'AllReady', SPECS, 22),
    (PARSER, 69, 69, 'IsFile', PARSING, 20),
    (PARSER, 122, 122, 'IsBody', PARSING, 33),
    (CHUNKS, 15, 15, 'specs.AllReady', SPECS, 22),
    (CHUNKS, 16, 16, 'specs.AllDone', SPECS, 33),
    (CHUNKS, 30, 30, 'specs.MayStart', SPECS, 28),
)


def corpus(root):
    """Include regular parser sources and selected companion files without following vendor links."""
    base = (root / 'rattle').resolve()
    paths = [p for p in (base / 'compiler/syntax/src').rglob('*.rt') if not p.is_symlink()]
    paths.extend(base / p for p in (CHUNKS, PARSING, SPECS, PROOFS))
    digest = sha256()
    files = {}
    for path in sorted(paths):
        if path.resolve() != path or not path.is_file():
            raise ValueError(f'expected regular source file at {path}')
        name = path.relative_to(base).as_posix()
        data = path.read_bytes()
        digest.update(name.encode() + b'\0' + data + b'\0')
        files[name] = data.decode()
    if digest.hexdigest() != DIGEST:
        raise ValueError(f'expected the Rattle repository root at {REVISION} with LF endings')
    return files


def expected(files):
    """Derive one-based identifier and contract keyword positions independently of the graph."""
    groups = defaultdict(set)
    for path, source in files.items():
        for number, line in enumerate(source.splitlines(), 1):
            if path.endswith('.antt'):
                match = ANTT.match(line)
                kind = 'antt-proof' if path == PROOFS else 'antt-definition'
            else:
                match = DECL.match(line)
                if match:
                    kind = 'function' if match[1] == 'fn' else match[1]
                else:
                    match = CLAUSE.match(line)
                    kind = 'contract'
            if match:
                groups[kind].add((path, number, match.start(match.lastindex) + 1, match[match.lastindex]))
    counts = {'function': 832, 'struct': 64, 'enum': 36, 'type': 2, 'trait': 2,
              'contract': 918, 'antt-definition': 9, 'antt-proof': 5}
    if {k: len(v) for k, v in groups.items()} != counts:
        raise ValueError('reference patterns no longer cover the pinned declarations')
    return groups


def sample_edges(files, graph):
    """Verify both endpoints and the reference position, including the two uses on a single line."""
    nodes = {n['id']: n for n in graph['nodes']}
    edges = defaultdict(list)
    parents = Counter()
    for link in graph['links']:
        source, target = nodes[link['source']], nodes[link['target']]
        if link['relation'] == 'contains' and target['kind'] == 'contract':
            if source['kind'] in ('function', 'method') and source['file'] == target['file']:
                parents[target['id']] += 1
        site = (source['file'], link['line'], link['column'], link['relation'])
        edges[site].append((source['line'], target['file'], target['line'], target['name']))
    mismatched = []
    for path, source, site, name, dest, target in SITES:
        relation = 'calls' if dest.endswith('.rt') else 'uses'
        column = files[path].splitlines()[site - 1].index(name) + 1
        expected_edge = (source, dest, target, name.split('.')[-1])
        if edges[path, site, column, relation] != [expected_edge]:
            mismatched.append(f'{path}:{site}:{column} {relation} {name}')
    owned = sum(count == 1 for count in parents.values())
    return {'checked': len(SITES), 'mismatched': mismatched, 'contractsWithSingleParent': owned}


def measure(cli, files, groups):
    """Build a private temporary index, verify it and measure the public JSON export."""
    with tempfile.TemporaryDirectory() as directory:
        dest = Path(directory) / 'graph'
        stats = invoke(cli, 'stream', dest, '--semantic', '--incremental', '--segmented', '--infer',
                       data=b''.join(frames(files)))
        if not invoke(cli, 'verify', dest)['verified']:
            raise ValueError('snapshot failed verification')
        graph = invoke(cli, 'export', dest)
    observed = defaultdict(set)
    emitted = Counter()
    for node in graph['nodes']:
        kind = 'function' if node['kind'] == 'method' else node['kind']
        emitted[kind] += 1
        observed[kind].add((node['file'], node['line'], node['column'], node['name']))
    coverage = {}
    for kind, reference in sorted(groups.items()):
        missing = reference - observed[kind]
        matched = len(reference) - len(missing)
        coverage[kind] = {'expected': len(reference), 'matched': matched,
                          'extra': emitted[kind] - matched, 'missingExamples': sorted(missing)[:3]}
    return {'providers': graph['metadata']['providers'], 'nodes': len(graph['nodes']),
            'edges': len(graph['links']), 'relations': Counter(link['relation'] for link in graph['links']),
            'unresolved': stats['unresolved'], 'coverage': coverage, 'sites': sample_edges(files, graph)}


def compiler_snapshot(cli, root, dest):
    """Stream regular compiler sources one at a time and verify a reusable graph."""
    base = root.resolve() / 'rattle/compiler'
    if not base.is_dir() or base.resolve() != base:
        raise ValueError('expected a regular rattle/compiler directory')
    counts = Counter()
    digest = sha256()
    command = [cli, 'stream', dest, '--semantic', '--jobs', '3']
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
        child.stdin.write(MAGIC)
        for path in sorted(base.rglob('*')):
            if path.suffix not in ('.rt', '.antt') or path.is_symlink() or not path.is_file():
                continue
            name = path.relative_to(base).as_posix().encode()
            data = path.read_bytes()
            counts[path.suffix] += 1
            header = f'PUT {len(name)} {len(data)}\n'.encode()
            for part in (header, name, data):
                digest.update(part)
                child.stdin.write(part)
        child.stdin.write(b'END\n')
        output = child.communicate()[0]
        if child.returncode:
            raise subprocess.CalledProcessError(child.returncode, command)
    stats = json.loads(output)
    for ext, provider in (('.rt', 'native-rattle'), ('.antt', 'native-antt')):
        if not counts[ext] or stats['providers'].get(provider, {}).get('files') != counts[ext]:
            raise ValueError(f'incomplete {provider} input')
    if not invoke(cli, 'verify', dest)['verified']:
        raise ValueError('compiler snapshot failed verification')
    return {'putSha256': digest.hexdigest(), 'files': sum(counts.values()),
            'bytes': (dest / 'graph.ctg').stat().st_size, 'stats': stats}


def main():
    """Optionally compare a second executable against the identical byte stream."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary')
    parser.add_argument('root', type=Path, help='upstream repository containing rattle/compiler')
    parser.add_argument('--before', help='baseline executable')
    parser.add_argument('--report', type=Path)
    parser.add_argument('--compiler-snapshot', type=Path, help='save a graph of all compiler .rt and .antt sources')
    args = parser.parse_args()
    files = corpus(args.root)
    groups = expected(files)
    current = measure(args.binary, files, groups)
    report = {'revision': REVISION, 'sha256': DIGEST, 'files': len(files), 'current': current}
    if args.before:
        report['before'] = measure(args.before, files, groups)
    if args.compiler_snapshot:
        report['compiler'] = compiler_snapshot(args.binary, args.root, args.compiler_snapshot)
    data = json.dumps(report, indent=2, ensure_ascii=False) + '\n'
    print(data, end='')
    if args.report:
        args.report.write_text(data, encoding='utf-8')
    providers = {'native-rattle': {'files': 49, 'errors': 0}, 'native-antt': {'files': 3, 'errors': 0}}
    if args.compiler_snapshot and any(v['errors'] for v in report['compiler']['stats']['providers'].values()):
        raise SystemExit('compiler sources have parser errors')
    if current['providers'] != providers:
        raise SystemExit('unexpected Rattle compiler providers or parser errors')
    if current['sites']['mismatched'] or current['sites']['contractsWithSingleParent'] != len(groups['contract']):
        raise SystemExit('Rattle compiler edge check failed')
    if any(c['matched'] != c['expected'] or c['extra'] for c in current['coverage'].values()):
        raise SystemExit('Rattle compiler declaration check failed')


if __name__ == '__main__':
    main()
