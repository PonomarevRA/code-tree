"""Replay independently sampled C# cursors on a fixed real snapshot. Run each pass in a fresh process."""
import argparse
from collections import Counter
import ctypes as c
from hashlib import sha256
import json
import math
from pathlib import Path
import random
import re
import resource
from statistics import median
import sys
from time import perf_counter_ns

from flow_api import Handle, PathBytes, Read, Write, library


def positions(root):
    """Sample textual checks only. The native engine decides which are traceable."""
    pattern = re.compile(r'^\s*(?:if\s*\(\s*(\w+)\s*(?:is\s+(?:not\s+)?|[=!]=\s*)null\s*\)'
                         r'|ArgumentNullException\.ThrowIfNull\(\s*(\w+)\s*\))')
    for path in sorted(root.rglob('*.cs')):
        if path.is_symlink() or path.stat().st_size > 16 << 20:
            continue
        try:
            source = path.read_text(encoding='utf-8-sig')
        except UnicodeDecodeError:
            continue
        if '\0' in source:
            continue
        for line, text in enumerate(source.splitlines(), 1):
            match = pattern.match(text)
            if match:
                col = len(text[:match.start(match.lastindex)].encode('utf-16-le'))//2+1
                yield f'{path.relative_to(root).as_posix()}:{line}:{col}'


class Session:
    """Use the public ABI. Only the native call and copying its bytes are timed."""

    def __init__(self, binary, root, snapshot):
        self.api = library(binary.resolve())
        self.handle = Handle()
        self.capture = Write(self.receive)
        self.data = None
        start = perf_counter_ns()
        code = self.api.ct_flow_open(bytes(snapshot), bytes(root), Read(), None, c.byref(self.handle))
        self.open_ms = (perf_counter_ns()-start)/1e6
        if code:
            raise RuntimeError(self.api.ct_last_error())

    def receive(self, context, view):
        """Copy the transient buffer before returning from the callback."""
        self.data = c.string_at(view.data, view.size)
        return 0

    def query(self, points, direction, budget, screening=False):
        """Do not time Python setup, JSON parsing or digest calculation."""
        self.data = None
        args = (PathBytes*len(points))(*(p.encode() for p in points))
        start = perf_counter_ns()
        code = self.api.ct_flow_query(self.handle, args, len(points), direction, budget, self.capture, None)
        elapsed = (perf_counter_ns()-start)/1000
        if code:
            reason = self.api.ct_last_error()
            if screening and code == -1 and (reason == b'no traceable value at point' or
                                              reason.startswith(b'source absent from snapshot:')):
                return None
            raise RuntimeError((points, code, reason))
        return elapsed, json.loads(self.data)

    def close(self):
        self.api.ct_flow_close(self.handle)
        self.capture = None


def prepare(session, root, manifest, limit):
    """Freeze the sample once, recording rejected cursors instead of changing it per build."""
    candidates = list(positions(root))
    random.Random(38).shuffle(candidates)
    accepted = []
    rejected = 0
    for point in candidates:
        result = session.query([point], 0, 1, screening=True)
        if result is None or result[1]['nodes'][0]['kind'] != 'check':
            rejected += 1
            continue
        accepted.append(point)
        if len(accepted) >= limit:
            break
    if len(accepted) < 8:
        raise ValueError('need at least eight valid positions')
    with manifest.open('x') as out:
        json.dump(accepted, out, indent=2)
    print(json.dumps(dict(candidates=len(candidates), rejected=rejected, accepted=len(accepted))))


def workload(points):
    """Random navigation, repeats, both directions and batches spanning several files."""
    for p in points:
        yield 'navigate', [p], 0
        for _ in range(4):
            yield 'repeat', [p], 0
        yield 'both', [p], 2
    for i in range(0, len(points)-7, 8):
        batch = points[i:i+8]
        yield 'batch', batch, 2
        yield 'repeatBatch', batch, 2


def run(session, manifest, budget=250):
    """Hash complete results excluding just the diagnostic counter for new parses."""
    digest = sha256()
    by_workload = {}
    series, parses, statuses, sizes = {}, Counter(), Counter(), Counter()
    data = manifest.read_bytes()
    points = json.loads(data)
    for label, locations, direction in workload(points):
        elapsed, doc = session.query(locations, direction, budget)
        series.setdefault(label, []).append(elapsed)
        parses[label] += doc.pop('parsedFiles')
        statuses[doc['status']] += 1
        by_workload.setdefault(label, Counter())[doc['status']] += 1
        sizes[label] += len(doc['nodes'])
        digest.update(json.dumps(doc, sort_keys=True, separators=(',', ':')).encode())
    metrics = {}
    for name, times in series.items():
        times.sort()
        metrics[name] = dict(n=len(times), totalMs=round(sum(times)/1000, 2),
                             p50Us=round(median(times), 2), p95Us=round(times[math.ceil(.95*len(times))-1], 2),
                             parsed=parses[name], nodes=sizes[name])
    rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    print(json.dumps(dict(input=sha256(data).hexdigest(), result=digest.hexdigest(), status=statuses,
                          budget=budget, statusByWorkload=by_workload,
                          openMs=round(session.open_ms, 2), peakMiB=round(rss/(1048576 if sys.platform=='darwin' else 1024), 2),
                          totalMs=round(sum(sum(s) for s in series.values())/1000, 2), metrics=metrics)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('library', 'root', 'snapshot', 'manifest'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--prepare', type=int, metavar='POINTS')
    parser.add_argument('--budget', type=int, default=250, help='transitions per request (default 250)')
    args = parser.parse_args()
    if not 1 <= args.budget <= 100000:
        parser.error('--budget must be between 1 and 100000')
    session = Session(args.library, args.root, args.snapshot)
    try:
        if args.prepare:
            prepare(session, args.root, args.manifest, args.prepare)
        else:
            run(session, args.manifest, args.budget)
    finally:
        session.close()


if __name__ == '__main__':
    main()
