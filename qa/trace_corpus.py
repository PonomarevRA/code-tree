"""Count simple C# null-test candidates and replay every accepted cursor."""
from collections import Counter
import ctypes as c
import json
from pathlib import Path
import re
import sys

from flow_api import Handle, PathBytes, Read, Write, library


def candidates(root):
    """Textual baseline only. Includes inactive branches and unsupported constructs."""
    pattern = re.compile(r'^\s*if\s*\(\s*(\w+)\s*(?:is\s+(?:not\s+)?|[=!]=\s*)null\s*\)')
    for path in sorted(root.rglob('*.cs')):
        source = path.read_text(encoding='utf-8-sig')
        for number, line in enumerate(source.splitlines(), 1):
            match = pattern.match(line)
            if match:
                column = 1+len(line[:match.start(1)].encode('utf-16-le'))//2
                yield f'{path.relative_to(root).as_posix()}:{number}:{column}'


def inspect(api, handle, point):
    """Only a missing occurrence is an expected rejection on a matching source tree."""
    documents = []

    @Write
    def capture(context, view):
        documents.append(view.read())
        return 0

    args = (PathBytes * 1)(point.encode())
    code = api.ct_flow_query(handle, args, 1, 0, 250, capture, None)
    if code == -1 and api.ct_last_error() == b'no traceable value at point':
        return None
    if code:
        raise RuntimeError((point, api.ct_last_error()))
    return json.loads(documents.pop())


def replay(binary, snapshot, root):
    """Check determinism and count evidence, without treating candidates as ground truth."""
    api = library(binary)
    handle = Handle()
    if api.ct_flow_open(bytes(snapshot), bytes(root), Read(), None, c.byref(handle)):
        raise RuntimeError(api.ct_last_error())
    counts, coverage, status = Counter(), Counter(), Counter()
    try:
        for point in candidates(root):
            counts['candidates'] += 1
            doc = inspect(api, handle, point)
            if not doc or doc['nodes'][0]['kind'] != 'check':
                counts['unavailable'] += 1
                continue
            again = inspect(api, handle, point)
            for result in (doc, again):
                result.pop('parsedFiles')
            if doc != again:
                raise AssertionError(('inconsistent result', point))
            counts['accepted'] += 1
            if any(e['relation'] == 'argument' for e in doc['edges']):
                counts['withCaller'] += 1
            coverage[doc['roots'][0]['coverage']] += 1
            status[doc['status']] += 1
    finally:
        api.ct_flow_close(handle)
    print(json.dumps(dict(counts=counts, coverage=coverage, status=status)))


if __name__ == '__main__':
    replay(*map(Path, sys.argv[1:]))
