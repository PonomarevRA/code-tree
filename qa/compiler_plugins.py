"""Run Code Tree on the pinned compiler corpus and verify additive language behavior."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from stream import invoke

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / 'reports/release/compiler-inputs.json'
FLAGS = ('--semantic', '--incremental', '--segmented', '--probabilistic')


def inputs(directory, fetch):
    """Read exactly the manifest files. Download missing sources only on explicit request."""
    manifest = json.loads(MANIFEST.read_text())
    if fetch:
        directory.mkdir(parents=True, exist_ok=True)
    for name, spec in manifest.items():
        if Path(name).name != name or not spec['url'].startswith('https://raw.githubusercontent.com/'):
            raise ValueError('unexpected manifest entry')
        target = directory / name
        if fetch and not target.exists():
            data = subprocess.check_output(['curl', '-fsS', '--max-time', '45', spec['url']])
            if sha256(data).hexdigest() != spec['sha256']:
                raise ValueError('upstream content changed for '+name)
            with target.open('xb') as output:
                output.write(data)
        if target.is_symlink() or sha256(target.read_bytes()).hexdigest() != spec['sha256']:
            raise ValueError('source mismatch for '+name)
    if set(manifest) != {p.name for p in directory.iterdir()}:
        raise ValueError('use a separate directory with the exact compiler inputs')


def build(cli, source, dest, plugins=()):
    """Create and verify a real, queryable native snapshot for each configuration."""
    invoke(cli, 'build', source, dest, *FLAGS, *plugins)
    if not invoke(cli, 'verify', dest)['verified']:
        raise ValueError('snapshot verification failed')
    return invoke(cli, 'export', dest)


def preserved(before, after, key):
    """Keep multiplicity, site coordinates, provider and every other exported field."""
    old = Counter(json.dumps(item, sort_keys=True) for item in before[key])
    new = Counter(json.dumps(item, sort_keys=True) for item in after[key])
    if old-new:
        raise ValueError('lost '+key+' '+next(iter(old-new)))
    return sum(old.values())


def summary(graph):
    """Return comparable graph sizes and provider error totals."""
    meta = graph['metadata']
    return dict(nodes=meta['nodes'], edges=meta['edges'], unresolved=meta['unresolved'],
                errors=sum(p['errors'] for p in meta['providers'].values()))


def replay(cli, directory, destination, before):
    """Check PEG headers against a separate pattern and retain every baseline native fact."""
    plugins = cli.parent/'plugins'
    peg = ('--plugin', plugins/'peg.so')
    both = (*peg, '--plugin', plugins/'go_rules.so')
    with tempfile.TemporaryDirectory() as work:
        base = build(cli, directory, Path(work)/'base')
        if before and build(before, directory, Path(work)/'previous') != base:
            raise ValueError('default compiler graph changed')
        parsed = build(cli, directory, Path(work)/'peg', peg)
        augmented = build(cli, directory, destination, both)
    # Only the old inferred interpretation of the grammar can be replaced.
    native = [node for node in base['nodes'] if node['file'] != 'python.gram']
    preserved({'nodes':native}, augmented, 'nodes')
    preserved(base, augmented, 'links')
    preserved(parsed, augmented, 'nodes')
    preserved(parsed, augmented, 'links')
    profiles = invoke(cli,'profile',destination)['profiles']
    if any(p['language']=='gram' for p in profiles):
        raise ValueError('grammar leaked into inference')
    lines = (directory/'python.gram').read_text().splitlines()
    expected = set()
    for no, line in enumerate(lines,1):
        match = re.match(r'^([a-z_][a-z_0-9]*)(?:\[[^\]]*\])?(?:\s*\(memo\))?\s*:', line)
        if match:
            expected.add((no,match[1]))
    rules = {(n['line'],n['name']) for n in augmented['nodes']
             if n['provider']=='user-peg' and n['kind']=='rule'}
    if not rules or rules != expected:
        raise ValueError('PEG declaration mismatch')
    peg_sites = [e for e in augmented['links'] if e['evidence']=='user-peg']
    for edge in peg_sites:
        if not lines[edge['line']-1][edge['column']-1:].startswith(edge['name']):
            raise ValueError('misplaced reference '+str(edge))
    hints = [e for e in augmented['links'] if e['relation']=='user-go-rules:parses']
    names = {n['id']:n['name'] for n in augmented['nodes']}
    if not hints or any(names[e['source']]!='parse'+names[e['target']] for e in hints):
        raise ValueError('Go extension mismatch')
    return dict(manifest_sha256=sha256(MANIFEST.read_bytes()).hexdigest(), default=summary(base),
                peg=summary(parsed), extended=summary(augmented), preserved_nodes_outside_peg=len(native),
                preserved_links=len(base['links']), checked_rule_headers=len(rules),
                checked_reference_positions=len(peg_sites), go_name_hints=len(hints))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli', type=Path)
    parser.add_argument('inputs', type=Path)
    parser.add_argument('--before', type=Path)
    parser.add_argument('--snapshot', type=Path)
    parser.add_argument('--fetch', action='store_true')
    args = parser.parse_args()
    inputs(args.inputs,args.fetch)
    target = args.snapshot
    if target is None:
        target = Path(tempfile.mkdtemp(prefix='compilers-', dir=args.cli.parent))/'graph'
    result = replay(args.cli, args.inputs, target, args.before)
    print(json.dumps(result, indent=2))
    print('Snapshot', target, file=sys.stderr)
