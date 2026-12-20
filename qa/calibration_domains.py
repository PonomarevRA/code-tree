"""Audit masked standard library and compiler sources with file-disjoint calibration."""
import argparse
import json
from hashlib import sha256
from pathlib import Path
from tempfile import TemporaryDirectory
from urllib.request import urlopen

from calibration_i7 import SOURCES as EARLIER, run
from gleam_sites import GLEAM


# Each source is a separate snapshot so there are no artificial cross-language links.
RAW = 'https://raw.githubusercontent.com/'
TRAIN = ('crystal.cr', 'dlang.d', 'gleam.gleam', 'nim.nim', 'vlang.v', 'zig.zig')
HOLDOUT = ('elixir.ex', 'haskell.hs', 'haxe.hx', 'julia.jl', 'ocaml.ml', 'scala.scala')
SOURCES = {
    'crystal.cr': ('crystal-lang/crystal/1.14.0/src/uri.cr',
        '37365fd11435a47c2ebba884abc3825a93fc5adf7f2da690ee22f31d691540cb'),
    'dlang.d': ('dlang/dmd/v2.110.0/compiler/src/dmd/identifier.d',
        '2374d3284c3b605187448a54a656bc44270eefff891c3e21f324ba3ba982e8ec'),
    'elixir.ex': ('elixir-lang/elixir/v1.18.2/lib/elixir/lib/list.ex',
        '1ed300311e5e79c4544a1a3f10141bac19a35bd8d5707813dfd934769b4a2b0e'),
    'gleam.gleam': ('gleam-lang/stdlib/v0.44.0/src/gleam/list.gleam',
        '2ce8b3b30a9afac9bb816be3cf8b877c7d88df173a1416ef6ef1bdeeea091270'),
    'haskell.hs': ('ghc/ghc/ghc-9.8.1-release/compiler/GHC/Utils/Misc.hs',
        '851504f51ddeab406b2a34217354fa810a19ba9d2530f393a960b074ca1e96fc'),
    'haxe.hx': ('HaxeFoundation/haxe/4.3.6/std/haxe/Json.hx',
        '630bae5f03966c6542e74e4dcd7ef36fb3886e1809b38d925374417e10024dce'),
    'julia.jl': ('JuliaLang/julia/v1.11.3/base/parse.jl',
        '0da73f63182d578af43defe760754c7a2931f3a64b55a05148ab84dee5120c27'),
    'nim.nim': ('nim-lang/Nim/v2.2.0/lib/pure/strutils.nim',
        '3c0ff678aa8139b0a1d1534f51eae804281df9514c797750b72bb97be41509ab'),
    'ocaml.ml': ('ocaml/ocaml/5.3.0/stdlib/list.ml',
        '97ababb7b14ec415c6c86e2f3f98e9c1900c0ab1a5af695321ba76c26eeca8f1'),
    'scala.scala': ('scala/scala/v2.13.15/src/library/scala/collection/immutable/List.scala',
        '441d7e7ee14d4b93556cab0e1191a3d53df9cc3d1ee9287633217d34cb0addf8'),
    'vlang.v': ('vlang/v/0.4.8/vlib/strconv/atoi.v',
        '84b9876d44eb2d7a8f262e50a5cf2f549b736857d16b5aa3af2ee22c95033439'),
    'zig.zig': ('ziglang/zig/0.13.0/lib/std/fmt.zig',
        '7aa2c853b57d2fa9ef3a4314b49873caacf894b5616d55b516c4e5b6e386f1fe'),
}

# One emitted column per annotated line. Each tuple gives call lines, enclosing
# definition, and valid target definition lines. Ambiguity counts once per site.
VALID = {
    'crystal.cr': [
        ((332,), 330, (595,)), ((358,), 350, (330,)), ((443,), 424, (604,)),
        ((450,), 424, (457,)), ((466,), 457, (604,)), ((503,), 487, (508,)),
    ],
    'vlang.v': [
        ((152,), 151, (20,)), ((187,), 158, (20,)), ((217,), 216, (158,)), ((249,), 222, (216,)),
    ],
    'nim.nim': [
        ((394,), 387, (378, 381, 384)), ((449,), 421, (387,)), ((506,), 451, (387,)),
        ((537,), 508, (387,)), ((549,), 540, (378, 381, 384)), ((589,), 564, (540,)),
        ((619,), 591, (540,)), ((651,), 621, (540,)), ((742,), 704, (402,)),
        ((1002, 1005, 1007), 987, (976,)), ((1015, 1018, 1020), 1009, (976,)),
        ((1300,), 1289, (312,)), ((2637,), 2589, (2543,)),
        ((2774,), 2645, (2718,)), ((2788,), 2785, (349,)),
    ],
    'elixir.ex': [
        ((716,), 714, (719, 723, 730, 731)), ((727,), 723, (719, 723, 730, 731)),
    ],
    'julia.jl': [
        ((59, 62, 70, 75, 84), 58, (51,)), ((193,), 185, (112,)),
        ((304,), 303, (282, 287)), ((306,), 305, (292, 297)),
    ],
}

# runnableExamples are standalone documentation tests, not executable calls
# made by the surrounding routine. These positions have no valid caller here.
NIM_EXAMPLES = (
    297, 999, 1000, 1012, 1013, 1078, 1079, 1080, 1081, 1101, 1102, 1103, 1104,
    1124, 1125, 1126, 1127, 1298, 1318, 1319, 1321, 1338, 1339, 1340, 1425,
    1832, 1833, 1845, 1846, 1847, 1848, 1882,
)

# Explicit counterexamples to interpreting an empty profile as a correct parse.
# These missed local calls have no prediction to calibrate.
MISSES = {
    'dlang.d': (155, 'generateId', 197),
    'gleam.gleam': (58, 'length_loop', 61),
    'zig.zig': (286, 'cacheString', 209),
    'haskell.hs': (396, 'atLength', 379),
    'ocaml.ml': (25, 'length_aux', 21),
    'scala.scala': (212, 'loop', 208),
}


def load(folder, fetch):
    """Check source identity and prevent overlap before collecting scores."""
    names = TRAIN + HOLDOUT
    if set(names) != SOURCES.keys() or len(names) != len(SOURCES):
        raise ValueError('splits must partition all sources')
    seen = {digest for _, digest in EARLIER.values()}
    files = {}
    for name in names:
        source, digest = SOURCES[name]
        if digest in seen:
            raise ValueError('reused source ' + name)
        seen.add(digest)
        path = folder / name
        if fetch and not path.exists():
            with urlopen(RAW + source, timeout=30) as response:
                data = response.read()
        else:
            data = path.read_bytes()
        if sha256(data).hexdigest() != digest:
            raise ValueError('wrong SHA-256 for ' + name)
        if not path.exists():
            folder.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        files[name] = {'masked.opaque': data.decode('utf-8')}
    return files


def label_sites(name, sites, text):
    """Require an explicit decision for every emitted position in the baseline."""
    truth = {}
    for lines, caller, targets in VALID.get(name, ()):
        for line in lines:
            truth[line] = (caller, targets)
    if name == 'nim.nim':
        for line in NIM_EXAMPLES:
            truth[line] = (None, ())
    # Gleam has multiple calls on one line. Its complete source labels
    # include unobserved calls, which cannot contribute a confidence score.
    complete = name == 'gleam.gleam'
    if not complete and (len(sites) != len(truth) or {line for _, line, _ in sites} != truth.keys()):
        raise ValueError('review changed positions in ' + name)
    rows = []
    source = text.splitlines()
    for (_, line, column), edges in sorted(sites.items()):
        if complete:
            caller, target = GLEAM[line, column]
            targets = (target,)
        else:
            caller, targets = truth[line]
        callee = edges[0]['name']
        if not source[line - 1].startswith(callee, column - 1):
            raise ValueError(f'review callee at {name}:{line}:{column}')
        if not all(callee in source[target - 1] for target in targets):
            raise ValueError(f'review declaration at {name}:{line}')
        hit = any(edge['callerLine'] == caller and edge['targetLine'] in targets for edge in edges)
        rows.append(dict(line=line, column=column, caller=caller, valid_targets=targets,
                         documentation_example=caller is None,
                         predicted_caller=edges[0]['callerLine'], callee=callee,
                         predicted_targets=sorted(edge['targetLine'] for edge in edges),
                         label=int(hit), raw=sum(edge['confidence'] for edge in edges)))
    return rows


def candidate(edge):
    """Use caller and target identities independently of score and ordering."""
    return tuple(edge[k] for k in ('caller', 'callerLine', 'name', 'targetFile', 'targetLine'))


def score(cli, files, baseline, rows, model, field):
    """Verify that adjusting probabilities did not add or remove candidates."""
    adjusted, _ = run(cli, files, model)
    if adjusted.keys() != baseline.keys():
        raise ValueError('position set changed')
    for row, key in zip(rows, sorted(baseline)):
        if sorted(map(candidate, baseline[key])) != sorted(map(candidate, adjusted[key])):
            raise ValueError('candidate set changed')
        row[field] = sum(edge['confidence'] for edge in adjusted[key])


def summary(rows, fields):
    """Brier score is conditional on a site being emitted by the profiler."""
    result = dict(sites=len(rows), positives=sum(row['label'] for row in rows))
    for field in fields:
        errors = [(row[field] - row['label']) ** 2 for row in rows]
        result[field + '_brier'] = sum(errors) / len(rows) if rows else None
    return result


def fit(model, rows):
    """Write all scored local training rows, in split order, without weighting."""
    data = ''.join(f"{row['raw']:.17g} {row['label']} local\n" for row in rows)
    model.write_bytes(('CTCAL2\n' + data).encode())
    return dict(**summary(rows, ('raw',)), model_sha256=sha256(model.read_bytes()).hexdigest())


def collect(cli, files, names, split, records, models):
    """Keep empty profiles and known misses separate from the scored positions."""
    examples = []
    for name in names:
        source, digest = SOURCES[name]
        sites, metrics = run(cli, files[name])
        # Storage encoding varies independently of the predictions under test.
        del metrics['graph_bytes']
        rows = label_sites(name, sites, files[name]['masked.opaque'])
        for field, model in models.items():
            score(cli, files[name], sites, rows, model, field)
        metrics.update(summary(rows, ('raw', *models)))
        record = dict(split=split, url=RAW + source, sha256=digest, metrics=metrics, rows=rows)
        if name in MISSES:
            line, callee, target = MISSES[name]
            if not any(row['line'] == line and row['callee'] == callee and
                       target in row['predicted_targets'] and row['label'] for row in rows):
                record['missed_call'] = dict(line=line, callee=callee, target=target)
        records[name] = record
        examples.extend(rows)
    return examples


def evaluate(cli, files, out):
    """Retain the full fit. A temporary diagnostic omits only Nim documentation."""
    out.mkdir(parents=True, exist_ok=True)
    records = {}
    train = collect(cli, files, TRAIN, 'train', records, {})
    primary = out / 'domains.cal'
    report = {'train': fit(primary, train)}
    with TemporaryDirectory() as temp:
        probe = Path(temp) / 'probe.cal'
        subset = [row for row in train if not row['documentation_example']]
        report['train_without_nim_examples'] = fit(probe, subset)
        models = dict(calibrated=primary, without_nim_examples=probe)
        holdout = collect(cli, files, HOLDOUT, 'holdout', records, models)
        report['holdout'] = summary(holdout, ('raw', *models))
    report['files'] = records
    (out / 'domains.json').write_text(json.dumps(report, indent=2) + '\n')
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli', type=Path)
    parser.add_argument('sources', type=Path)
    parser.add_argument('out', type=Path)
    parser.add_argument('--fetch', action='store_true', help='download missing pinned files')
    args = parser.parse_args()
    result = evaluate(args.cli, load(args.sources, args.fetch), args.out)
    print(json.dumps({key: result[key] for key in ('train', 'train_without_nim_examples', 'holdout')}, indent=2))
