"""Optional compiler checks for the fixed Walk fixture and pre-generated Probe listings."""
import argparse
from collections import Counter
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from stream import frames, invoke
from template_ir import edges


def check(binary, path, snapshot, provider):
    """Verify a fresh stream and check that its file used the intended native scanner."""
    data = b''.join(frames({path.name: path.read_text()}))
    invoke(binary, 'stream', snapshot, '--semantic', '--incremental', '--segmented', data=data)
    if not invoke(binary, 'verify', snapshot)['verified']:
        raise AssertionError(snapshot)
    graph = invoke(binary, 'export', snapshot)
    if graph['metadata']['providers'] != {provider: {'files': 1, 'errors': 0}}:
        raise AssertionError(graph['metadata'])
    print(path.name, dict(Counter(e['relation'] for e in graph['links'])))
    return graph


def walk(args, folder):
    """Lower the same loop to multiple dialects and instruction sets without running it."""
    source = Path(__file__).parent / 'compiler_inputs' / 'Walk.mlir'
    normal, lowered, ll = [folder / name for name in ('normal.mlir', 'lowered.mlir', 'walk.ll')]
    subprocess.run([args.opt, source, '-o', normal], check=True, timeout=60)
    subprocess.run([args.opt, normal, '--convert-func-to-llvm', '--convert-cf-to-llvm',
                    '--convert-arith-to-llvm', '--reconcile-unrealized-casts', '-o', lowered],
                   check=True, timeout=60)
    subprocess.run([args.translate, '--mlir-to-llvmir', lowered, '-o', ll], check=True, timeout=60)
    stages = [(normal, 'native-mlir'), (lowered, 'native-mlir'), (ll, 'native-llvm')]
    for i, target in enumerate(args.target or ['']):
        dest = folder / f'walk-{i}.s'
        flags = ['-target', target] if target else []
        print(dest.name, target or 'host')
        subprocess.run([args.clang, '-S', '-Wno-override-module', '-O0', *flags, '-x', 'ir',
                        ll, '-o', dest], check=True, timeout=60)
        stages.append((dest, 'native-assembly'))
    for path, provider in stages:
        graph = check(args.binary, path, folder / (path.name + '.snapshot'), provider)
        pairs = [(a['name'].lstrip('_'), b['name'].lstrip('_')) for a, b in edges(graph)]
        if pairs != [('walk', 'leaf')] or graph['metadata']['unresolved']:
            raise AssertionError((path.name, pairs, graph['metadata']))
        if len(edges(graph, 'may_repeat')) != 1 or len(edges(graph, 'jumps_to')) < 2:
            raise AssertionError((path.name, 'loop lost'))


def jit(args, folder):
    """Inspect captures as data. A register-only call has no required static callee."""
    for i, capture in enumerate(args.jit):
        graph = check(args.binary, capture, folder / f'jit-{i}', 'native-jit')
        names = {n['name'] for n in graph['nodes'] if n['kind'] == 'jit_method'}
        if names != {'Probe:Main():int', 'Probe:Sum(int):int', 'Probe:Leaf(int):int'}:
            raise AssertionError((capture.name, names))
        owners = {b['id']: a['name'] for a, b in edges(graph, 'contains')}
        loops = edges(graph, 'may_repeat')
        if not loops or any(owners[n['id']] != 'Probe:Sum(int):int' for pair in loops for n in pair):
            raise AssertionError((capture.name, 'wrong loop owner'))
        valid = {('Probe:Main():int', 'Probe:Sum(int):int'), ('Probe:Sum(int):int', 'Probe:Leaf(int):int')}
        for a, b in edges(graph):
            if (a['name'], b['name']) not in valid:
                raise AssertionError((a, b))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary')
    parser.add_argument('--opt', default='mlir-opt')
    parser.add_argument('--translate', default='mlir-translate')
    parser.add_argument('--clang', default='clang')
    parser.add_argument('--target', action='append', default=[])
    parser.add_argument('--jit', action='append', default=[], type=Path)
    options = parser.parse_args()
    with TemporaryDirectory() as tmp:
        walk(options, Path(tmp))
        jit(options, Path(tmp))
