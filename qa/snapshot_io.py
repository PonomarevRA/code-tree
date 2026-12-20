"""Check packed call replay and immutable publication across scratch limits."""
import json
import os
from pathlib import Path
from random import Random
import subprocess
import sys
from tempfile import TemporaryDirectory

from blocks import check_io
from stream import frames, invoke


def build(binary, folder, stream, limit):
    """Check that only the overflow is written once and replayed once."""
    env = dict(os.environ, CT_SCRATCH_BYTES=str(limit), CT_SCRATCH_STATS='1')
    child = subprocess.run([binary, 'stream', folder, '--index'], env=env, input=stream,
                           capture_output=True, check=True, timeout=40)
    records = [json.loads(line) for line in child.stderr.splitlines() if line.startswith(b'{')]
    facts, = [r for r in records if r.get('scratch') == 'facts' and r['bytes']]
    if facts['written'] != max(0, facts['bytes'] - limit):
        raise AssertionError((limit, facts))
    calls, = [record for record in records if record.get('scratch') == 'calls']
    spilled = max(0, calls['bytes'] - limit)
    if calls['bytes'] <= 2 * 65536 or (calls['written'], calls['read']) != (spilled, spilled):
        raise AssertionError((limit, calls))
    if not invoke(binary, 'verify', folder)['verified']:
        raise AssertionError(folder)
    return json.loads(child.stdout), calls


def exercise(binary, root):
    """Cross several call batches with varied destinations, then shrink the clone."""
    for invalid in ('', '-1', '4MiB', '268435457'):
        env = dict(os.environ, CT_SCRATCH_BYTES=invalid)
        child = subprocess.run([binary, 'stream', root/'invalid', '--index'], env=env,
                               input=b''.join(frames({})), capture_output=True, timeout=10)
        if child.returncode != 1 or b'CT_SCRATCH_BYTES' not in child.stderr or (root/'invalid').exists():
            raise AssertionError((invalid, child.stderr))
    random = Random(1)
    declarations = ''.join(f'def f{i}(): return {i}\n' for i in range(256)) + 'def run():\n'
    files = {}
    for i in range(16):
        calls = ''.join(f'    f{random.randrange(256)}()\n' for _ in range(4096))
        files[f'p{i:04}.py'] = declarations + calls
    stream = b''.join(frames(files))
    names = {'graphIO': 'graph.ctg', 'indexIO': 'facts.cti'}
    base = root/'resident'
    full, resident = build(binary, base, stream, 4 << 20)
    if full['edges'] != 65536 or resident['written']:
        raise AssertionError(full)
    original = {key: (base/name).read_bytes() for key, name in names.items()}

    # Force a split inside a compressed block, and separately spill every batch.
    for limit in (65537, 0):
        dest = root/str(limit)
        rebuilt, calls = build(binary, dest, stream, limit)
        if rebuilt != full or calls['bytes'] != resident['bytes']:
            raise AssertionError((limit, rebuilt))
        for key, name in names.items():
            if (dest/name).read_bytes() != original[key]:
                raise AssertionError((limit, name))

    reduced = {name: declarations + '    f1()\n' for name in files}
    short = root/'short'
    clean = root/'clean'
    data = b''.join(frames(reduced))
    info = invoke(binary, 'update', base, short, data=data)
    invoke(binary, 'stream', clean, '--index', data=data)
    if info['snapshot']['edges'] != len(files) or not invoke(binary, 'verify', short)['verified']:
        raise AssertionError(info)
    for key, name in names.items():
        result = (short/name).read_bytes()
        if (base/name).read_bytes() != original[key] or result != (clean/name).read_bytes():
            raise AssertionError(name)
        if len(result) >= len(original[key]):
            raise AssertionError(('expected shorter file', name))
        check_io(original[key], result, info[key])
    return dict(edges=full['edges'], reduced=info['snapshot']['edges'],
                graphIO=info['graphIO'], calls=resident)


if __name__ == '__main__':
    with TemporaryDirectory() as temp:
        print(json.dumps(exercise(Path(sys.argv[1]).resolve(), Path(temp))))
