"""Replay fixed open repositories through one native CLI on macOS or Linux."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

import compiler_plugins

# Full trees (no .git required). Two small controls use fixed inputs across rounds.
REVISIONS = {
    'lua': 'lua/lua@febad3d2559631411aaa9916597617ed5a76a185',
    'luau': 'luau-lang/luau@658989e5a686c2983fc47bbf28c20a4733aef232',
    'roact': 'Roblox/roact@1676d95c4886d51ee2b21bfcd55c6e50ece799e5',
    'rodux': 'Roblox/rodux@734fcc6ae0969d3ac736e7c37851cc237b38c7a1',
    'react-lua': 'Roblox/react-lua@c4038b2766230200b4676a704c391949a667ca13',
    'core': 'Code Tree src (fixed local input)',
    'compilers': 'reports/release/compiler-inputs.json',
    'nats-server': 'nats-io/nats-server@1d46c4915de5fbed38993454baa9f0d9e9cca09d',
    'postgres': 'postgres/postgres@16951c4ef81fb923448c2ff14a9f3a831a0289ff',
    'kafka': 'apache/kafka@26d2ece734c348dee339871cccffc6db5ccb763c',
    'vscode': 'microsoft/vscode@2de9b7417d5825cfcea72f5da649d77d413fc261',
}
FLAGS = ['--semantic', '--incremental', '--segmented', '--jobs', '4']


def measure(cli, root, destination, flags):
    """Measure only the build child. Verify the snapshot in a separate process."""
    command = [cli, 'build', root.resolve(strict=True), destination, *flags]
    with tempfile.TemporaryFile() as output, tempfile.TemporaryFile() as diagnostics:
        start = time.monotonic()
        with subprocess.Popen(command, stdout=output, stderr=diagnostics) as process:
            _, status, usage = os.wait4(process.pid, 0)
            process.returncode = os.waitstatus_to_exitcode(status)
        elapsed = time.monotonic() - start
        output.seek(0)
        diagnostics.seek(0)
        messages = diagnostics.read().decode().splitlines()
        if process.returncode:
            if (process.returncode == 1 and '--skip-nontext' not in flags
                    and len(messages) == 1 and messages[0].startswith('code-tree: ')
                    and messages[0].endswith(': invalid UTF-8 sequence') and not destination.exists()):
                return dict(failed=messages[0])
            raise RuntimeError((command, process.returncode, messages))
        meta = json.load(output)
    if not json.loads(subprocess.check_output([cli, 'verify', destination]))['verified']:
        raise RuntimeError(f'invalid snapshot {destination}')
    graph = destination / 'graph.ctg'
    skipped = sorted((json.loads(line) for line in messages), key=lambda item: item['skipped'])
    return dict(ms=round(elapsed * 1000, 1), rssBytes=usage.ru_maxrss * (1 if sys.platform == 'darwin' else 1024),
                graphBytes=graph.stat().st_size, snapshotBytes=sum(p.stat().st_size for p in destination.rglob('*') if p.is_file()),
                graphSha256=sha256(graph.read_bytes()).hexdigest(), nodes=meta['nodes'], edges=meta['edges'],
                unresolved=meta['unresolved'], providers=meta['providers'], skipped=skipped)


def main():
    """Create independent maps in a fresh output folder and print the run record."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli', type=Path)
    parser.add_argument('projects', type=Path)
    parser.add_argument('maps', type=Path)
    parser.add_argument('--strict', action='store_true', help='use for older CLIs without --skip-nontext')
    args = parser.parse_args()
    compiler_plugins.inputs(args.projects / 'compilers', fetch=False)
    args.maps.mkdir()
    flags = FLAGS if args.strict else [*FLAGS, '--skip-nontext']
    results = {}
    for project in REVISIONS:
        results[project] = measure(args.cli, args.projects / project, args.maps / project, flags)
        print(project, results[project].get('edges', 'failed'), file=sys.stderr, flush=True)
    print(json.dumps(dict(cliSha256=sha256(args.cli.read_bytes()).hexdigest(), flags=flags,
                          expectedInputs=REVISIONS, projects=results), indent=2))


if __name__ == '__main__':
    main()
