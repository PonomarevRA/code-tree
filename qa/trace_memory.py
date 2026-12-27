"""Profile retained memory of C# flow sessions in fresh macOS processes."""
from contextlib import ExitStack
import ctypes as c
from hashlib import sha256
import json
from math import ceil
import os
from pathlib import Path
import resource
from statistics import median
import subprocess
import sys
from time import perf_counter_ns

from flow_api import Handle, Read, library
from trace_bench import measure

LIBC = c.CDLL(None)
PROC_PIDTASKINFO = 4
METRICS = ('openUs', 'firstUs', 'medianUs', 'rss', 'peak', 'rssDelta',
           'heapDelta', 'fourRss', 'closedRss')


def rss():
    """
    Read process residency from Darwin's proc_taskinfo.

    Return the resident byte count. Raise OSError on a short kernel response.
    """
    info = (c.c_uint64 * 32)()
    if LIBC.proc_pidinfo(os.getpid(), PROC_PIDTASKINFO, 0, info, c.sizeof(info)) < 16:
        raise OSError('cannot read resident size')
    return info[1]


def allocated():
    """
    Read allocator statistics for this process.

    Return bytes in use across all malloc zones, excluding file mappings.
    """
    # On 64-bit macOS the leading block count is padded to one size_t.
    stats = (c.c_size_t * 4)()
    LIBC.malloc_zone_statistics(None, c.byref(stats))
    return stats[1]


def open_session(api, snapshot, root, cleanup):
    """
    Open snapshot via api with root supplying the original sources.

    Return the handle owned by cleanup. Raise RuntimeError if opening fails.
    """
    handle = Handle()
    if api.ct_flow_open(os.fsencode(snapshot), os.fsencode(root), Read(), None, c.byref(handle)):
        raise RuntimeError(api.ct_last_error())
    cleanup.callback(api.ct_flow_close, handle)
    return handle


def sample(binary, snapshot, root, point):
    """
    Compare one and four live handles in a fresh process.

    Load binary and open snapshot against root. Return memory in bytes and
    microsecond timings for one cold and 51 warm queries of point. Raise
    RuntimeError on API failure or AssertionError on inconsistent results.
    """
    api = library(binary)
    with ExitStack() as cleanup:
        before_rss = rss()
        before_heap = allocated()
        start = perf_counter_ns()
        handle = open_session(api, snapshot, root, cleanup)
        opened = (perf_counter_ns() - start) / 1000
        heap = allocated()
        current = rss()
        peak = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
        result = measure(api, handle, [point], 51)
        # Freed blocks may only show up as lower RSS when later opens reuse them.
        for _ in range(3):
            open_session(api, snapshot, root, cleanup)
        four_rss = rss()
    return dict(openUs=round(opened, 1), heapDelta=heap-before_heap, rss=current,
                rssDelta=current-before_rss, peak=peak, fourRss=four_rss, closedRss=rss(), **result)


def inputs(runtime, count, folder):
    """
    Yield count deterministic C# sources and write the queried probes to folder.

    Yield relative names and source bytes. Fill the large cohort from
    runtime/src/libraries. Raise ValueError if the slice is too small.
    """
    probe = ('class Probe%d {\n /// <summary>Preserve an independent cursor.</summary>\n'
             ' int F(int x) { return x; }\n}\n')
    for index in range(min(count, 65)):
        name = f'A{index:03}.cs'
        data = (probe % index).encode()
        (folder / name).write_bytes(data)
        yield name, data
    if count > 65:
        sources = sorted((runtime / 'src/libraries').rglob('*.cs'))
        if len(sources) < count - 65:
            raise ValueError('not enough .NET runtime sources')
        for path in sources[:count-65]:
            yield path.relative_to(runtime).as_posix(), path.read_bytes()


def write_input(runtime, count, folder):
    """
    Stream count inputs from probes and runtime into folder.

    Return the input path and SHA-256 digest of the exact CTSTREAM1 bytes.
    Raise ValueError if runtime lacks enough C# files.
    """
    source = folder / 'input'
    digest = sha256()
    with source.open('wb') as sink:
        sink.write(b'CTSTREAM1\n')
        for name, data in inputs(runtime, count, folder):
            key = name.encode()
            sink.write(f'PUT {len(key)} {len(data)}\n'.encode())
            sink.write(key)
            sink.write(data)
        sink.write(b'END\n')
    with source.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b''):
            digest.update(chunk)
    return source, digest.hexdigest()


def prepare(cli, runtime, work):
    """
    Build the immutable fixture matrix in a new work directory with cli.

    Save stream digests, index sizes and query points for the runtime source
    slice. Raise FileExistsError when work exists, RuntimeError on provider
    drift or CalledProcessError on a failed CLI command.
    """
    work.mkdir()
    cases = []
    for count in (63, 64, 65, 4096):
        folder = work / str(count)
        folder.mkdir()
        source, digest = write_input(runtime, count, folder)
        for docs in (False, True):
            target = folder / ('docs' if docs else 'plain')
            archive = target.with_suffix('.cta')
            args = [cli, 'stream', target, '--semantic', '--incremental', '--segmented']
            if docs:
                args.append('--docs')
            with source.open('rb') as stream:
                metadata = json.loads(subprocess.check_output(args, stdin=stream))
            if metadata['providers']['native-csharp'] != {'files': count, 'errors': 0}:
                raise RuntimeError(f'unexpected corpus at {target}')
            subprocess.run([cli, 'pack', target, archive], check=True, stdout=subprocess.DEVNULL)
            sizes = {p.name: p.stat().st_size for p in sorted(target.iterdir())}
            # Pack the exact directory under test so both readers see one generation.
            for snapshot in (target, archive):
                cases.append(dict(snapshot=str(snapshot.relative_to(work)), count=count,
                                  docs=docs, point=f'A{min(count, 65)-1:03}.cs:3:24',
                                  inputSha256=digest, sizes=sizes,
                                  archiveBytes=archive.stat().st_size, metadata=metadata))
    (work / 'cases.json').write_text(json.dumps(cases, indent=2))


def summarize(group):
    """
    Summarize a nonempty group of samples from one library and snapshot.

    Return the median, nearest-rank p95 and maximum for each metric.
    """
    values = {}
    for key in METRICS:
        ordered = sorted(row[key] for row in group)
        values[key] = [median(ordered), ordered[ceil(.95*len(group))-1], ordered[-1]]
    return values


def collect(target, point, runs, hashes):
    """
    Measure point in target for each library path in the hashes mapping.

    Return runs observations per library digest. Raise CalledProcessError
    when a child process fails its open or query checks.
    """
    samples = {key: [] for key in hashes.values()}
    paths = list(hashes)
    for index in range(runs):
        # Alternate order so neither build always follows a fresh file read.
        for path in (paths if index % 2 == 0 else reversed(paths)):
            args = [sys.executable, '-B', __file__, 'sample', path, target, target.parent, point]
            result = json.loads(subprocess.check_output(args))
            samples[hashes[path]].append(result)
    return samples


def profile(work, runs, binaries):
    """
    Print one JSON line per prepared snapshot in work and library in binaries.

    Raise ValueError for non-positive runs or missing or duplicate binaries.
    Raise AssertionError if flow reports differ for the same input cohort.
    """
    cases = json.loads((work / 'cases.json').read_text())
    if runs < 1 or not binaries:
        raise ValueError('profile requires positive runs and at least one library')
    hashes = {path: sha256(Path(path).read_bytes()).hexdigest() for path in binaries}
    if len(set(hashes.values())) != len(binaries):
        raise ValueError('each library must be distinct')
    expected = {}
    for case in cases:
        target = work / case['snapshot']
        samples = collect(target, case['point'], runs, hashes)
        # Each size has one source stream, shared by both layouts and docs modes.
        digests = {row['digest'] for group in samples.values() for row in group}
        reference = expected.setdefault(case['count'], next(iter(digests)))
        if digests != {reference}:
            raise AssertionError('flow result changed')
        for binary, group in samples.items():
            record = dict(snapshot=case['snapshot'], binary=binary, runs=runs,
                          inputSha256=case['inputSha256'], digest=reference,
                          metrics=summarize(group))
            print(json.dumps(record), flush=True)


if __name__ == '__main__':
    if sys.platform != 'darwin' or c.sizeof(c.c_size_t) != 8:
        raise SystemExit('Darwin RSS and malloc counters require macOS')
    if len(sys.argv) == 6 and sys.argv[1] == 'sample':
        print(json.dumps(sample(*sys.argv[2:])))
    elif len(sys.argv) == 5 and sys.argv[1] == 'prepare':
        prepare(sys.argv[2], Path(sys.argv[3]), Path(sys.argv[4]))
    elif len(sys.argv) >= 5 and sys.argv[1] == 'profile':
        profile(Path(sys.argv[2]), int(sys.argv[3]), sys.argv[4:])
    else:
        raise SystemExit('use prepare CLI RUNTIME WORK or profile WORK RUNS LIB [OTHER_LIB]')
