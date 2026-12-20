"""Compare binaries on identical compiler inputs, native sources and provider controls."""
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import sys
import tempfile

import coverage_i7
import language_v1
from stream import invoke


def corpus(binary, source, target, reference, flags):
    """Count exact retained sites, including multiple edges with the same endpoints."""
    invoke(binary, 'build', source, target, '--semantic', '--incremental', '--segmented', *flags)
    if not invoke(binary, 'verify', target)['verified']:
        raise ValueError('graph validation failed')
    graph = invoke(binary, 'export', target)
    meta = graph['metadata']
    stats = meta['providers'].values()
    keys = ('source', 'line', 'column', 'target', 'relation')
    sites = Counter(tuple(edge[k] for k in keys) for edge in graph['links'])
    if reference is None:
        reference = sites
    report = dict(files=sum(p['files'] for p in stats), errors=sum(p['errors'] for p in stats),
                  nodes=meta['nodes'], edges=meta['edges'], unresolved=meta['unresolved'],
                  retained=sum((sites & reference).values()), added=sum((sites-reference).values()),
                  missing=sum((reference-sites).values()), graph_bytes=(target/'graph.ctg').stat().st_size,
                  fact_bytes=(target/'facts.cti').stat().st_size)
    return report, reference


def controls(binary, root, baseline):
    """Check the historical matrix and both byte orders on the expanded matrix."""
    observed, parity = coverage_i7.run(binary, root)
    if baseline is None:
        baseline = observed
    report = coverage_i7.summarize(observed, parity, baseline)
    providers = set()
    wide = Counter()
    for name, files, flags in language_v1.inputs():
        graph = coverage_i7.build(binary, root / (name+'-utf8'), files, flags)
        providers.update(graph['metadata']['providers'])
        for order in ('le', 'be'):
            inputs = language_v1.encoded(files, order)
            try:
                other = coverage_i7.build(binary, root / (name+'-'+order), inputs, flags)
            except AssertionError as error:
                if error.args[0][1] != 1:
                    raise
                wide['rejected'] += 1
            else:
                wide['equal' if graph == other else 'different'] += 1
    return dict(controls=report['totals'], identical_deltas=all(parity.values()),
                providers=sorted(providers), utf16=wide), baseline


def replay(src, compilers, *binaries):
    """Reject drift in the external corpus before running any candidate."""
    path = Path(__file__).resolve().parents[1] / 'reports/release/compiler-inputs.json'
    manifest = json.loads(path.read_text())
    if set(p.name for p in compilers.iterdir()) != set(manifest):
        raise ValueError('expected an isolated compiler directory')
    for name, item in manifest.items():
        if sha256((compilers / name).read_bytes()).hexdigest() != item['sha256']:
            raise ValueError(name)
    matrix = native = external = None
    stages = []
    for index, binary in enumerate(binaries):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            result, matrix = controls(binary, root, matrix)
            result['iteration'] = index
            result['self'], native = corpus(binary, src, root/'self', native, ['--docs'])
            result['compilers'], external = corpus(binary, compilers, root/'external', external, ['--probabilistic'])
            stages.append(result)
    return stages


if __name__ == '__main__':
    print(json.dumps(replay(*map(Path, sys.argv[1:])), indent=2))
