"""Alternate old and experimental TS processes with a cold snapshot oracle."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import signal
import subprocess
import sys
import tempfile
import time

from ts_rebinding import FLAG, FLAGS, frames, independent, run


def continue_core(folder):
    """
    Read only TS sources from Continue core. Change one exported function in
    memory and preserve the line endings of the original input.
    """
    files = {}
    for root, dirs, names in os.walk(folder):
        dirs[:] = sorted(set(dirs) - {'node_modules', 'dist', 'out', 'build', '.git'})
        for name in sorted(names):
            path = Path(root) / name
            if name.endswith('.ts') and not path.is_symlink():
                files[path.relative_to(folder).as_posix()] = path.read_bytes().decode()
    target = 'util/uri.ts'
    declaration = 'export function pathToUriPathSegment('
    if files[target].count(declaration) != 1:
        raise ValueError('expected one Continue URI helper')
    return files, {target: files[target].replace(declaration, 'export function renamedSegment(')}


def digest(path):
    """
    Fingerprint a small input stream, output artifact or executable.
    """
    return hashlib.sha256(path.read_bytes()).hexdigest()


def artifacts(folder):
    """
    Preserve every companion file in the equivalence check.
    """
    return {p.name: digest(p) for p in sorted(folder.iterdir())}


def check_oracles(binary, cold, delta, names):
    """
    The cold writer builds CTSYMB04. Segmented updates may retain old pages
    with a CTSYMB05 translation. Require identical public results and compare
    every later run to the original binary's bytes for the same operation.
    """
    first, second = artifacts(cold), artifacts(delta)
    for name in set(first) | set(second):
        if name != 'symbols.cts' and first.get(name) != second.get(name):
            raise AssertionError(f'cold mismatch in {name}')
    if first['symbols.cts'] != second['symbols.cts']:
        versions = [(folder / 'symbols.cts').read_bytes()[:8] for folder in (cold, delta)]
        if versions != [b'CTSYMB04', b'CTSYMB05']:
            raise AssertionError(f'unexpected symbol formats {versions}')
    for folder in (cold, delta):
        if not json.loads(run(binary, 'verify', folder)[0])['verified']:
            raise AssertionError('verification failed')
    for query, args in [('export', ())] + [('symbol', (key,)) for key in names]:
        if run(binary, query, cold, *args) != run(binary, query, delta, *args):
            raise AssertionError(f'cold mismatch in {query}')
    return {'cold': first, 'update': second}


def expire(*_):
    """
    Interrupt wait4 so the CLI can be stopped and the failure reported.
    """
    raise TimeoutError('30 second trial deadline')


def trial(binary, enabled, source, base, output):
    """
    Time one complete CLI process, excluding input framing and verification.
    Measure its own CPU and peak RSS using wait4.
    """
    env = os.environ.copy()
    env.pop(FLAG, None)
    if enabled:
        env[FLAG] = '1'
    args = ['stream', output, *FLAGS] if base is None else ['update', base, output]
    with source.open('rb') as data, tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        then = time.monotonic_ns()
        with subprocess.Popen([binary, *args], stdin=data, stdout=out, stderr=err, env=env) as proc:
            signal.alarm(30)
            try:
                _, status, usage = os.wait4(proc.pid, 0)
                proc.returncode = os.waitstatus_to_exitcode(status)
            except TimeoutError:
                proc.kill()
                raise
            finally:
                signal.alarm(0)
        elapsed = time.monotonic_ns() - then
        stdout_bytes = out.tell()
        err.seek(0)
        if proc.returncode or err.read():
            raise RuntimeError(f'CLI error or unexpected diagnostics ({proc.returncode})')
        out.seek(0)
        report = json.load(out)
    return dict(wallNs=elapsed, cpuMs=(usage.ru_utime + usage.ru_stime) * 1000,
                peakBytes=usage.ru_maxrss * (1 if sys.platform == 'darwin' else 1024),
                stdoutBytes=stdout_bytes, rebound=report.get('rebound'),
                decodedFiles=report.get('decodedFiles'))


def compare(root, programs, files, changes, names, trials):
    """
    Replay both cold and delta inputs against one immutable base. Run two
    series and retain the first observation separately from warmed pairs.
    """
    base, cold = root / 'base', root / 'cold'
    run(programs[0], 'stream', base, *FLAGS, files=files)
    updated = {**files, **changes}
    run(programs[0], 'stream', cold, *FLAGS, files=dict(reversed(list(updated.items()))))
    delta = root / 'delta'
    run(programs[0], 'update', base, delta, files=changes)
    oracle = check_oracles(programs[0], cold, delta, names)
    report = dict(files=len(files), oracle=oracle, inputs={}, samples=[], errors=[])
    for label, batch in [('base', files), ('cold', updated), ('update', changes)]:
        source = root / f'{label}.frames'
        source.write_bytes(b''.join(frames(batch)))
        report['inputs'][label] = dict(bytes=source.stat().st_size, sha256=digest(source))
        if label == 'base':
            continue
        for series in range(2):
            for index in range(trials + 1):
                for variant in ((1, 0) if (series + index) % 2 else (0, 1)):
                    row = dict(stage=label, series=series, trial=index, enabled=bool(variant))
                    with tempfile.TemporaryDirectory(dir=root) as sub:
                        path = Path(sub) / 'snapshot'
                        try:
                            row.update(trial(programs[variant], variant, source,
                                             base if label == 'update' else None, path))
                            if artifacts(path) != oracle[label]:
                                raise AssertionError('different snapshot bytes')
                        except (AssertionError, RuntimeError, TimeoutError) as error:
                            report['errors'].append({**row, 'error': str(error)})
                            return report
                    report['samples'].append(row)
    return report


def main():
    """
    Report raw samples and input hashes without storing project sources.
    """
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('before', type=Path)
    parser.add_argument('after', type=Path)
    parser.add_argument('core', type=Path)
    parser.add_argument('--trials', type=int, default=30)
    args = parser.parse_args()
    signal.signal(signal.SIGALRM, expire)
    programs = (args.before, args.after)
    report = dict(platform=platform.platform(), programs=[digest(p) for p in programs])
    files = independent()
    synthetic = files, {'f0.ts': files['f0.ts'].replace('value0', 'renamed')}, ('value0', 'renamed')
    real = (*continue_core(args.core), ('pathToUriPathSegment', 'renamedSegment', 'getCleanUriPath'))
    for name, inputs in [('synthetic', synthetic), ('continue', real)]:
        with tempfile.TemporaryDirectory() as tmp:
            report[name] = compare(Path(tmp), programs, *inputs, args.trials)
    print(json.dumps(report))
    return int(any(report[name]['errors'] for name in ('synthetic', 'continue')))


if __name__ == '__main__':
    sys.exit(main())
