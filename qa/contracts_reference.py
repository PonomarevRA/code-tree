"""Compare the source scanner with a solc Standard JSON pair on identical inputs."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import tempfile

from stream import frames, invoke


def facts(graph):
    """Match declarations by source identity and edges by both endpoints and use site."""
    nodes = {n['id']: (n['file'], n['line'], n['column'], n['kind'], n['name'])
             for n in graph['nodes'] if n['kind'] != 'module'}
    edges = Counter()
    for item in graph['links']:
        if item['source'] in nodes and item['target'] in nodes:
            edges[(item['relation'], nodes[item['source']], nodes[item['target']],
                   item['line'], item['column'])] += 1
    return Counter(nodes.values()), edges


def counts(items):
    """Keep multiplicity, even for repeated references on one line."""
    result = Counter()
    for key, number in items.items():
        result[key[0]] += number
    return dict(sorted(result.items()))


def compare(cli, request, output, root):
    """Build two isolated snapshots without following compiler-provided paths."""
    sources = json.loads(request.read_text(encoding='utf8'))['sources']
    files = {name: data['content'] for name, data in sources.items()}
    compiled, native = root/'compiled', root/'native'
    stats = invoke(cli, 'solc', request, output, compiled)
    invoke(cli, 'stream', native, '--semantic', data=b''.join(frames(files)))
    for folder in (compiled, native):
        if not invoke(cli, 'verify', folder)['verified']:
            raise ValueError('snapshot failed verification')
    raw = invoke(cli, 'export', native)
    if raw['metadata']['providers'] != {'native-solidity': {'files': len(files), 'errors': 0}}:
        raise ValueError('unexpected native providers or source errors')
    ref, expected = facts(invoke(cli, 'export', compiled))
    actual, edges = facts(raw)
    return {'files': len(files), 'inputSha256': sha256(request.read_bytes()).hexdigest(),
            'outputSha256': sha256(output.read_bytes()).hexdigest(), 'compilerGraph': stats,
            'graphBytes': (compiled/'graph.ctg').stat().st_size,
            'declarations': {'solc': sum(ref.values()), 'native': sum(actual.values()),
                             'matched': sum((ref & actual).values())},
            'relationsExcludingModules': {'solc': counts(expected), 'native': counts(edges),
                                          'matched': counts(edges & expected), 'nativeOnly': counts(edges - expected)}}


def main():
    """The comparison is descriptive on arbitrary projects. Pin a report for regression checks."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli')
    parser.add_argument('request', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--check', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        result = compare(args.cli, args.request, args.output, Path(tmp))
    print(json.dumps(result, indent=2))
    if args.check and result != json.loads(args.check.read_text(encoding='utf8')):
        raise SystemExit('contract corpus or comparison changed')


if __name__ == '__main__':
    main()
