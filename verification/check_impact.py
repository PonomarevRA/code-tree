"""Translate Code Tree exports and reported witnesses into closed AnTT obligations."""
from collections import Counter
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

MODEL = Path(__file__).with_name('Impact.antt')
METADATA = {'test_case', 'test_hook', 'test_fixture'}


class Refused(ValueError):
    """AnTT reported an error while checking the generated project."""


def check(antt, declarations):
    """
    Check a fresh project. No source paths or identifiers become AnTT syntax.

    Invoke the executable antt on trusted declarations generated below.
    Raise Refused for a rejected project, RuntimeError for a tool failure,
    FileNotFoundError for a missing binary or TimeoutExpired after 120 seconds.
    """
    binary = shutil.which(str(antt))
    if not binary:
        raise FileNotFoundError(f'AnTT executable not found: {antt}')
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        config = {'name': 'impact', 'native-extensions': ['nat']}
        (root / 'antt-project.json').write_text(json.dumps(config), encoding='utf8')
        (root / 'src').mkdir()
        with (root / 'src/Lib.antt').open('w', encoding='utf8') as source:
            source.write(MODEL.read_text(encoding='utf8'))
            for decl in declarations:
                source.write('\n' + decl + '\n')
        result = subprocess.run([Path(binary).resolve(), 'check', '--no-cache', 'src'],
                                cwd=root, capture_output=True, text=True, timeout=120)
        if result.returncode:
            details = (result.stderr + result.stdout)[:2000]
            if result.returncode == 1:
                raise Refused(f'AnTT rejected the certificate: {details}')
            raise RuntimeError(f'AnTT failed ({result.returncode}): {details}')
        if 'declaration(s) admitted, 0 rejected, 0 with holes' not in result.stderr:
            raise RuntimeError('missing AnTT admission summary')


def index(items):
    """
    Keep graph identifiers unambiguous, including when names are overloaded.

    Return items keyed by snapshot ID. Duplicate IDs raise ValueError.
    """
    by_id = {item['id']: item for item in items}
    if len(by_id) != len(items):
        raise ValueError('duplicate vertex')
    return by_id


def distance(row):
    """
    Encode an absent row separately from the distance of a seed.

    Return an AnTT term for row, using None for an absent vertex.
    An invalid depth raises ValueError before any code is written for the row.
    """
    if row is None:
        return 'absent'
    depth = row['depth']
    if type(depth) is not int or not 0 <= depth < 2**32:
        raise ValueError('invalid distance')
    return f'(found {depth})'


def bit(flag):
    """
    Allow only JSON booleans in proof terms.

    Return a closed AnTT term. A non-boolean flag raises ValueError.
    """
    if type(flag) is not bool:
        raise ValueError('invalid test label')
    return 'yes' if flag else 'no'


def obligation(name, predicate):
    """
    Only a predicate reducing to yes admits the constructor ok.

    Return a declaration using a generated name and a closed predicate.
    """
    return f'{name} : Holds ({predicate})\n{name} = ok'


def dependencies(links, rows):
    """
    Slice by target from the independent forward export, retaining omitted callers.

    Read forward links whose target is in rows. Return constructor indices
    for unique hops, discovered tests and visits including parallel links.
    """
    edges, cases = {}, set()
    visits = 0
    for link in links:
        target = link['target']
        if target not in rows:
            continue
        visits += 1
        relation = link['relation']
        if relation == 'test_case':
            cases.add(target)
        elif relation not in METADATA:
            edges.setdefault((link['source'], target, relation), len(edges))
    return edges, cases, visits


def witness(key, row, seeds, rows, ids, edges):
    """
    Select the declared incoming edge. Route typing checks the depth of each hop.

    For key and its row, use seeds and the reported rows to select a term
    from vertex ids and edge constructors in edges. Return the proof text.
    Raise ValueError for a fabricated edge or origin.
    """
    via = row['via']
    if via is None:
        if key not in seeds:
            raise ValueError('non-root has no witness')
        return f'seed{ids[key]}'
    arc = via['source'], via['target'], via['relation']
    if arc[0] != key or arc not in edges or arc[1] not in rows:
        raise ValueError('witness is not an exported dependency')
    return f'edge{edges[arc]} path{ids[arc[1]]}'


def certificate(graph, report, files):
    """
    Check all roots, all incoming edges, every reported path and all test labels.

    Yield declarations from the exported graph, native report and selected
    files. Invalid rows and incomplete traversal raise ValueError during
    iteration. The type checker validates the generated claims separately.
    """
    if report['status'] != 'complete':
        raise ValueError('incomplete impact traversal')
    nodes, rows = index(graph['nodes']), index(report['rows'])
    ids = {key: i for i, key in enumerate(nodes)}
    requested = set(files)
    seeds = {key for key, node in nodes.items() if node['file'] in requested}
    missing = requested.difference(nodes[key]['file'] for key in seeds)
    tests = set(report['tests'])
    if sorted(missing) != sorted(report['missing']):
        raise ValueError('inconsistent missing files')
    if len(tests) != len(report['tests']) or not tests.issubset(rows):
        raise ValueError('invalid test list')
    for row in rows.values():
        distance(row)
    edges, cases, count = dependencies(graph['links'], rows)
    actual = report['visitedEdges']
    if type(actual) is not int or not 0 <= actual < 2**32:
        raise ValueError('invalid edge count')
    yield f'visits : Same {count} {actual}\nvisits = equal'
    # Constructors come only from the independent export and the input paths.
    # Node, depth and edge indices are integers. A proof cannot invent a hop.
    if seeds or edges:
        yield 'data Route : ℕ → ℕ → Type 0 where'
        for key in sorted(seeds):
            i = ids[key]
            yield f'  seed{i} : Route {i} 0'
        for (src, dst, _), i in edges.items():
            yield f'  edge{i} : {{d : ℕ}} → Route {ids[dst]} d → Route {ids[src]} (suc d)'
    for key in sorted(seeds):
        yield obligation(f'root{ids[key]}', f'root {distance(rows.get(key))}')
    for (src, dst, _), i in edges.items():
        yield obligation(f'close{i}', f'closed {distance(rows.get(src))} {distance(rows[dst])}')
    for key, row in sorted(rows.items(), key=lambda pair: pair[1]['depth']):
        if key not in nodes or any(nodes[key][f] != row[f] for f in ('file', 'name', 'kind')):
            raise ValueError('impact vertex does not match export')
        proof = witness(key, row, seeds, rows, ids, edges)
        name = f'path{ids[key]}'
        yield f"{name} : Route {ids[key]} {row['depth']}\n{name} = {proof}"
        flags = bit(key in cases), bit(row['test']), bit(key in tests)
        yield obligation(f'label{ids[key]}', 'classified ' + ' '.join(flags))


def verify(antt, graph, report, files):
    """
    Require an AnTT verdict on one complete native impact query.

    Run antt against graph and report for the requested files.
    Raise ValueError on invalid input or refusal, RuntimeError on tool failure.
    """
    check(antt, certificate(graph, report, files))


def records(graph):
    """
    Intern complete graph records by value, preserving duplicates without digest collisions.

    Return a multiset of canonical node and link records from graph.
    """
    result = Counter()
    for field in ('nodes', 'links'):
        for row in graph[field]:
            result[field, json.dumps(row, sort_keys=True)] += 1
    return result


def parity(updated, cold):
    """
    Compare each record's multiplicity in a fresh rebuild and an update.

    Yield obligations for metadata and per-record counts in the updated
    and cold graph exports. Record order has no effect on the counts.
    """
    # A literal edit may preserve every edge. Include the source manifest,
    # provider diagnostics and analysis settings independently of the records.
    yield obligation('metadata', bit(updated['metadata'] == cold['metadata']))
    left, right = records(updated), records(cold)
    for i, record in enumerate(sorted(left.keys() | right.keys())):
        yield f'count{i} : Same {left[record]} {right[record]}\ncount{i} = equal'
