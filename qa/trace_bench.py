"""Measure generation setup and repeated native cursor queries on a fixed synthetic C# input."""
import ctypes as c
from hashlib import sha256
import json
from pathlib import Path
from statistics import median
import sys
from tempfile import TemporaryDirectory
from time import perf_counter_ns

from flow_api import Handle, PathBytes, Read, Write, ingest, library


def fixture(length):
    """Mix a long def-use chain with tiny independent methods late in the same file."""
    lines = ['class Example {', 'static string Long(string x0) {']
    for n in range(1, length+1):
        lines.append(f'var x{n} = x{n-1};')
    lines.extend([f'return x{length};', '}'])
    long_point = f'Bench.cs:{length+3}:8'
    for n in range(length):
        lines.append(f'static string Copy{n}(string arg) {{ return arg; }}')
    cursors = [f'Bench.cs:{len(lines)-n}:{lines[-1-n].rindex("arg")+1}' for n in range(16)]
    lines.append('}')
    return '\n'.join(lines).encode(), {'chain': [long_point], 'cursor': cursors[:1], 'batch': cursors}


def measure(api, handle, points, repetitions):
    """Time query plus JSON production, excluding JSON decoding and hash checks."""
    data = []
    roots = (PathBytes * len(points))(*(p.encode() for p in points))

    @Write
    def capture(context, view):
        data.append(view.read())
        return 0

    durations = []
    expected = None
    for _ in range(repetitions+1):
        start = perf_counter_ns()
        code = api.ct_flow_query(handle, roots, len(points), 0, 100000, capture, None)
        elapsed = (perf_counter_ns()-start)/1000
        if code:
            raise RuntimeError(api.ct_last_error())
        doc = json.loads(data.pop())
        if doc['status'] != 'complete' or len(doc['roots']) != len(points):
            raise AssertionError(doc['status'])
        if expected is None:
            first = elapsed
            expected = doc
        else:
            if doc['parsedFiles'] or doc != expected:
                raise AssertionError('warm result changed')
            durations.append(elapsed)
        expected['parsedFiles'] = 0
    return dict(firstUs=round(first, 1), medianUs=round(median(durations), 1),
                nodes=len(expected['nodes']), edges=len(expected['edges']),
                digest=sha256(json.dumps(expected, sort_keys=True).encode()).hexdigest())


def bench(binary, folder, length=2000):
    """Use one immutable generation and no IDE process or managed runtime."""
    api = library(binary)
    body, groups = fixture(length)
    (folder/'Bench.cs').write_bytes(body)
    snapshot = folder/'snapshot'
    ingest(api, snapshot, [(b'Bench.cs', body)])
    handle = Handle()
    t0 = perf_counter_ns()
    if api.ct_flow_open(bytes(snapshot), bytes(folder), Read(), None, c.byref(handle)):
        raise RuntimeError(api.ct_last_error())
    try:
        result = dict(length=length, openUs=round((perf_counter_ns()-t0)/1000, 1))
        for key, points in groups.items():
            result[key] = measure(api, handle, points, 15 if key == 'chain' else 101)
        print(json.dumps(result))
    finally:
        api.ct_flow_close(handle)


if __name__ == '__main__':
    with TemporaryDirectory() as tmp:
        bench(sys.argv[1], Path(tmp))
