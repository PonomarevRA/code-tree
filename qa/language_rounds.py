"""Replay compiler sources, masked inputs and encoding controls across CLI revisions."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import tempfile

import calibration_domains
import compiler_plugins
import coverage_i7
import language_v1
import replay_v1
import universal_v1
from gleam_sites import GLEAM
from stream import invoke


def wide_controls(cli, root):
    """Measure UTF-32 separately so old binaries can participate in the replay."""
    totals = Counter()
    for name, files, flags in language_v1.inputs():
        expected = invoke(cli, 'export', root / (name + '-utf8'))
        for order in ('le', 'be'):
            target = root / (name + '-32' + order)
            try:
                graph = coverage_i7.build(cli, target, language_v1.encoded(files, order, 32), flags)
            except AssertionError as error:
                if error.args[0][1] != 1:
                    raise
                totals['rejected'] += 1
            else:
                totals['equal' if expected == graph else 'different'] += 1
    return totals


def score_gleam(graph, profiles):
    """Match the site, enclosing function and target. Extra edges count as errors."""
    truth = Counter((line, column, caller, target)
                    for (line, column), (caller, target) in GLEAM.items())
    lines = {n['id']: n['line'] for n in graph['nodes']}
    strict = Counter((e['line'], e['column'], lines[e['source']], lines[e['target']]) for e in graph['links'])
    candidates = Counter((e['line'], e['column'], e['callerLine'], e['targetLine'])
                         for p in profiles for e in p['links'])
    result = {}
    for name, sites in [('strict', strict), ('profile', candidates)]:
        result[name] = dict(matched=sum((sites & truth).values()), extra=sum((sites - truth).values()),
                            missed=sum((truth - sites).values()))
    return result


def masked(cli, domains, root):
    """Count strict calls independently from the profile and keep known misses visible."""
    rows = {}
    for name, files in domains.items():
        graph = coverage_i7.build(cli, root / name, files, ['--probabilistic'])
        meta = graph['metadata']
        row = dict(nodes=meta['nodes'], links=meta['edges'], errors=meta['providers']['native-inferred']['errors'])
        if name == 'gleam.gleam':
            row.update(score_gleam(graph, invoke(cli, 'profile', root / name)['profiles']))
        if name in calibration_domains.MISSES:
            line, callee, target = calibration_domains.MISSES[name]
            targets = {n['id'] for n in graph['nodes'] if n['line'] == target and n['name'] == callee}
            row['found'] = any(e['line'] == line and e['target'] in targets for e in graph['links'])
        rows[name] = row
    return rows


def replay(options):
    """Fail on source drift, lost provider controls or different cold/update outputs."""
    compiler_plugins.inputs(options.compilers, False)
    domains = calibration_domains.load(options.domains, False)
    matrix = native = external = None
    for cli in options.binaries:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            result, matrix = replay_v1.controls(cli, root, matrix)
            result['sha256'] = sha256(cli.read_bytes()).hexdigest()
            result['version'] = invoke(cli, '--version')
            result['utf32'] = wide_controls(cli, root)
            result['self'], native = replay_v1.corpus(cli, options.source, root/'self', native, ['--docs'])
            result['compilers'], external = replay_v1.corpus(
                cli, options.compilers, root/'compilers', external, ['--probabilistic'])
            result['masked_compilers'] = universal_v1.compare(cli, options.compilers, True)['compilers']
            result['masked_domains'] = masked(cli, domains, root)
            if not result['identical_deltas'] or any(
                    value != len(coverage_i7.EXPECTED) for key, value in result['controls'].items()
                    if key != 'lf_matches_before'):
                raise ValueError(result['controls'])
            yield result


if __name__ == '__main__':
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument('source', type=Path)
    args.add_argument('compilers', type=Path)
    args.add_argument('domains', type=Path)
    args.add_argument('binaries', nargs='+', type=Path)
    stages = list(replay(args.parse_args()))
    final = stages[-1]
    for corpus in ('compilers', 'self'):
        if final[corpus]['errors'] or not final[corpus]['files']:
            raise ValueError((corpus, final[corpus]))
    for key in ('strict', 'profile'):
        scores = final['masked_domains']['gleam.gleam'][key]
        if scores['extra'] or scores['missed']:
            raise ValueError((key, scores))
    for key in ('utf16', 'utf32'):
        if final[key] != {'equal': 2 * len(list(language_v1.inputs()))}:
            raise ValueError((key, final[key]))
    print(json.dumps(stages, indent=2, sort_keys=True))
