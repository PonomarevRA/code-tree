"""Check immutable page updates independently of native counters on each filesystem."""
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from stream import frames, invoke


def check_io(before, after, stats):
    """Prove both the number and size of pages requiring writes."""
    blocks = written = 0
    for pos in range(0, len(after), 4096):
        part = after[pos:pos+4096]
        prior = before[pos:pos+len(part)] if stats['cloned'] else b''
        if part != prior:
            changed = [i for i, byte in enumerate(part) if i >= len(prior) or prior[i] != byte]
            blocks += 1
            written += changed[-1] - changed[0] + 1
    if (stats['bytes'], stats['blocks'], stats['written']) != (len(after), blocks, written):
        raise AssertionError((stats, len(after), blocks, written))


def exercise(binary, root, count):
    """Measure independent changes against one immutable graph, including shifted tails."""
    body = 'def left(): return 1\ndef next(): return 2\ndef run(): return left()\n'
    files = {f'p{i:05d}.py':body.replace('run()', f'run_{i*7919:08d}()') for i in range(count)}
    base = root/'base'
    invoke(binary, 'stream', base, '--index', data=b''.join(frames(files)))
    names = {'graphIO':'graph.ctg', 'indexIO':'facts.cti'}
    original = {k:(base/name).read_bytes() for k,name in names.items()}
    for name in names.values():
        (base/name).chmod(0o444)
    mid = f'p{count//2:05d}.py'
    body = files[mid]
    edits = {'noop': {}, 'literal': {mid:body.replace('return 1', 'return 3')},
             'retarget': {mid:body.replace('return left()', 'return next()')},
             'append': {mid:body+'def extra(): return left()\n'},
             'remove': {mid:None}}
    results = {}
    for name, change in edits.items():
        target = root/name
        full = root/(name+'-rebuild')
        record = invoke(binary, 'update', base, target, data=b''.join(frames(change)))
        expected = {k:v for k,v in (files | change).items() if v is not None}
        invoke(binary, 'stream', full, '--index', data=b''.join(frames(expected)))
        if not invoke(binary, 'verify', target)['verified']:
            raise AssertionError(name)
        for key, filename in names.items():
            raw = (target/filename).read_bytes()
            if raw != (full/filename).read_bytes() or original[key] != (base/filename).read_bytes():
                raise AssertionError((name, filename))
            if (base/filename).stat().st_mode & 0o222:
                raise AssertionError('read-only base was modified')
            check_io(original[key], raw, record[key])
        results[name] = {k:v for k,v in record.items() if k != 'snapshot'}
    if results['retarget']['graphIO']['written'] == 0:
        raise AssertionError('call change was lost')
    return dict(files=count, results=results)


if __name__ == '__main__':
    with TemporaryDirectory() as temp:
        result = exercise(Path(sys.argv[1]).resolve(), Path(temp), int(sys.argv[2]))
        print(json.dumps(result, indent=2))
