"""Check both sides of a Code Tree change with a separate, explicitly invoked AnTT process."""
import argparse
from collections import Counter
import json
from pathlib import Path
import subprocess
import sys

from check_impact import check, index, parity, verify


def query(binary, *args):
    """
    Treat each native query as read-only and fail on missing or malformed output.

    Run binary with separate args and return its parsed JSON.
    Raise ValueError on nonzero exit and TimeoutExpired after 120 seconds.
    """
    result = subprocess.run([binary, *args], capture_output=True, timeout=120)
    if result.returncode:
        raise ValueError(result.stderr.decode(errors='replace')[:1000])
    return json.loads(result.stdout)


def stamp(path):
    """
    Detect replacement or concurrent modification between independent CLI invocations.

    Return names, identities, sizes and change times under snapshot path.
    Raise OSError if an input disappears.
    """
    paths = sorted(path.iterdir()) if path.is_dir() else [path]
    result = []
    for entry in paths:
        info = entry.stat()
        result.append((entry.name, info.st_dev, info.st_ino, info.st_size, info.st_ctime_ns))
    return result


def bindings(graph, edited):
    """
    Count links between unchanged files to catch rebinding outside the edited set.

    Return multiplicities by caller, endpoints, relation and site from graph.
    Exclude every edge touching a path in edited.
    """
    nodes = index(graph['nodes'])
    result = Counter()
    for link in graph['links']:
        src, dst = link['source'], link['target']
        path = nodes[src]['file']
        if path not in edited and nodes[dst]['file'] not in edited:
            result[path, src, dst, link['relation'], link['line'], link['column']] += 1
    return result


def rebound(before, after, files):
    """
    Include the source file of a gained or lost dependency between unchanged files.

    Compare exports before and after, excluding edited files at both ends.
    Return sorted unique paths of callers that changed their dependencies.
    """
    edited = set(files)
    old, new = bindings(before, edited), bindings(after, edited)
    return sorted({key[0] for key in old.keys() | new.keys() if old[key] != new[key]})


def revision(args, snapshot, graph, roots):
    """
    A deletion can have callers only in the old snapshot. Check each side separately.

    Use the binaries and budget in args for snapshot. Check against its graph
    export with roots as the set of file paths. Return the report with the
    unresolved count. A partial traversal or rejected proof raises ValueError.
    """
    if roots:
        options = [arg for path in roots for arg in ('--file', path)]
        report = query(args.code_tree, 'impact', snapshot, *options, '--budget', str(args.budget))
    else:
        report = dict(status='complete', rows=[], tests=[], missing=[], visitedEdges=0)
    verify(args.antt, graph, report, roots)
    report['unresolved'] = graph['metadata']['unresolved']
    return report


def graph_file(path):
    """
    Resolve the artifact holding the graph in either storage format.

    Return path for an archive or its graph.ctg child for a directory.
    """
    return path / 'graph.ctg' if path.is_dir() else path


def compare(args):
    """
    Bind the change list and two impact certificates to immutable inputs.

    Read immutable snapshots and verification options from args.
    Return both reports and the input delta. Raise ValueError on a rejected
    check, changed input, or attempted self-comparison.
    """
    inputs = [args.before, args.after]
    if args.cold:
        if graph_file(args.after).samefile(graph_file(args.cold)):
            raise ValueError('cold rebuild must be independent of the updated graph')
        inputs.append(args.cold)
    initial = [stamp(path) for path in inputs]
    files = query(args.code_tree, 'changed-files', args.before, args.after)['files']
    for path in inputs:
        query(args.code_tree, 'verify', path)
    before = query(args.code_tree, 'export', args.before)
    after = query(args.code_tree, 'export', args.after)
    if not files and before['metadata']['manifestFnv64'] != after['metadata']['manifestFnv64']:
        raise ValueError('empty delta for different source manifests')
    extra = rebound(before, after, files)
    roots = files + extra
    left = revision(args, args.before, before, roots)
    right = revision(args, args.after, after, roots)
    if args.cold:
        cold = query(args.code_tree, 'export', args.cold)
        check(args.antt, parity(after, cold))
    if initial != [stamp(path) for path in inputs]:
        raise ValueError('snapshot changed during verification')
    return dict(status='checked', files=files, bindingFiles=extra, before=left, after=right,
                coldChecked=bool(args.cold), scope='resolved-graph')


def main():
    """
    Print a single JSON report only after all requested checks succeeded.
    """
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('before', type=Path)
    parser.add_argument('after', type=Path)
    parser.add_argument('--cold', type=Path, help='independent rebuild of the new revision')
    parser.add_argument('--budget', type=int, default=10000)
    parser.add_argument('--code-tree', default='out/native/code-tree')
    local = Path(__file__).resolve().parents[1] / 'out/verification/antt'
    parser.add_argument('--antt', default=str(local) if local.is_file() else 'antt')
    args = parser.parse_args()
    if not 1 <= args.budget <= 100000:
        parser.error('budget must be between 1 and 100000')
    try:
        result = compare(args)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        sys.exit(f'impact verification failed: {error}')
    print(json.dumps(result, ensure_ascii=False))


if __name__ == '__main__':
    main()
