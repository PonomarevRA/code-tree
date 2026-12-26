"""Check reviewed Rattle and AnTT dependencies against a small pinned compiler sample."""
import argparse
from collections import defaultdict
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import tempfile

from query_literals import column
from rattle_compiler import REVISION
from stream import frames, invoke

DIGEST = 'b6686235eb6b8c202c0aaccf0e1fc08891046a5afc48ac85cc667a827cb62f10'
PROJECT = 'antt/src/project.rt'
LIB = 'antt/src/lib.rt'
OPERAND = 'mir/src/rvalue.rt'
LAYOUT = 'backend/abi/layout/'
USABLE = LAYOUT + 'usable/src/'
ARRANGE = LAYOUT + 'proofs/Answers/Arrange.antt'
INVARIANTS = 'base/walk/proofs/Invariants.antt'
MEMBERS = 'base/walk/proofs/Invariants/Members.antt'
CAPTURES = 'elaborate/proofs/Answers/Closures/Captures.antt'
EXPRESSIONS = 'syntax/proofs/Answers/View/Expressions.antt'
TREE = 'syntax/specs/Internal/Tree.antt'
VIEWS = 'syntax/lemmas/Views.antt'


def compiler_sites():
    """Keep both hops of re-exports and distinguish constructors from same-named siblings."""
    # Zero is the synthetic module anchor. Other destinations use one-based source lines.
    sites = []
    for name, line, module, declaration in (
        ('Definition', 44, 'module', 35), ('Module', 44, 'module', 23),
        ('Error', 39, 'error', 10), ('Location', 42, 'location', 10), ('Mentions', 43, 'mentions', 19)
    ):
        sites.append((PROJECT, 18, name, LIB, line))
        sites.append((LIB, line, name, f'antt/src/{module}.rt', declaration))
    sites.extend([
        (OPERAND, 34, 'Constant', OPERAND, 19),
        (OPERAND, 36, 'WideConstant', OPERAND, 21),
        (PROJECT, 381, 'Module', PROJECT, 190),
        (PROJECT, 525, 'Module', PROJECT, 190),
        (USABLE + 'Lib.antt', 9, 'Conditions', USABLE + 'Conditions.antt', 0),
        (USABLE + 'Lib.antt', 10, 'Proofs', USABLE + 'Proofs.antt', 0),
        (USABLE + 'Proofs.antt', 7, 'Theorems', USABLE + 'Proofs/Theorems.antt', 0),
        # bazel/proofs.bzl maps lemmas/ into specs.Lemmas.
        ('syntax/specs/Lemmas.antt', 29, 'Views', VIEWS, 0),
        (EXPRESSIONS, 12, 'opened', VIEWS, 273),
        (EXPRESSIONS, 19, 'opened', VIEWS, 273),
        (EXPRESSIONS, 30, 'sealed', VIEWS, 279),
        (EXPRESSIONS, 35, 'its_part', VIEWS, 258),
        (ARRANGE, 17, 'tags_are_small', LAYOUT + 'lemmas/Bounds.antt', 195),
        (ARRANGE, 19, 'item_is', LAYOUT + 'lemmas/Loops.antt', 74),
        (ARRANGE, 59, 'item_is', LAYOUT + 'lemmas/Loops.antt', 74),
        (CAPTURES, 32, 'bounds', 'elaborate/lemmas/Bounds.antt', 69),
        (CAPTURES, 56, 'bounds', 'elaborate/lemmas/Bounds.antt', 69),
        (EXPRESSIONS, 19, 'Role.list', TREE, 32),
        (EXPRESSIONS, 19, 'Role.of', TREE, 30),
        (EXPRESSIONS, 19, 'Sort.statement', 'syntax/specs/Ast.antt', 17),
        (EXPRESSIONS, 30, 'Sort.expr', 'syntax/specs/Ast.antt', 16),
        # theorem/authored.rt mounts Invariants.antt separately from ordinary proofs.
        (INVARIANTS, 7, 'Members', MEMBERS, 0),
        (INVARIANTS, 8, 'members-impl-Members-T-hash_all', MEMBERS, 12),
        # Generated goals stay on the import, excluded vendor links get no invented target.
        (EXPRESSIONS, 17, 'goal.view-expressions-impl-Block-a-node-returns-goal', EXPRESSIONS, 7,
         'Rattle.syntax.crate.needs'),
        (ARRANGE, 13, 'AreArranged', None, None),
    ])
    return sites


def compiler_files(root, sites):
    """Read just the reviewed regular sources and pin the bytes before using coordinates."""
    base = root.resolve() / 'rattle/compiler'
    paths = {source for source, *_ in sites}
    paths.update(site[3] for site in sites if site[3])
    files = {}
    digest = sha256()
    for name in sorted(paths):
        path = base / name
        if path.resolve() != path or not path.is_file():
            raise ValueError(f'expected an ordinary compiler source at {path}')
        data = path.read_bytes()
        digest.update(name.encode() + b'\0' + data + b'\0')
        files[name] = data.decode()
    if digest.hexdigest() != DIGEST:
        raise ValueError(f'expected Rattle {REVISION} with LF endings')
    return files


# A minimal independent library for the AnTT executable. No Rattle plug-ins are required.
ROOT = 'sample/src/Lib.antt'
TYPES = 'sample/src/Types.antt'
API = 'sample/src/API.antt'
USER = 'sample/src/Consumer.antt'
SAMPLE = {
    ROOT: 'pub mod Types\npub mod API\npub mod Consumer\n',
    # A second off is legal. Mode.off must select Flag.off.
    TYPES: ('pub data Flag : Type 0 where\n  on : Flag\n  off : Flag\n\nhidden : Flag\nhidden = on\n'
            '\npub data Other : Type 0 where\n  off : Other\n'),
    API: 'pub from sample.Types use Flag as Status\npub from sample.Types use Flag.on as yes\n',
    USER: ('use sample.API as A\nfrom package.sample.Types use Flag as Mode\n\n'
           'pub state : A.Status\nstate = A.yes\n\npub flip : Mode\nflip = Mode.off\n'),
}
PRIVATE = {**SAMPLE, USER: 'from sample.Types use hidden\n' + SAMPLE[USER]}
NESTED = {
    ROOT: 'pub mod API\npub mod Consumer\n',
    API: 'pub mod Types\n',
    'sample/src/API/Types.antt': SAMPLE[TYPES],
    USER: 'from sample.API.Types use Flag\n\npub state : Flag\nstate = Flag.on\n',
}
HIDDEN = {**NESTED, API: 'mod Types\n'}
NESTED_SITES = [
    (USER, 1, 'sample.API.Types', 'sample/src/API/Types.antt', 0),
    (USER, 1, 'Flag', 'sample/src/API/Types.antt', 1),
    (USER, 3, 'Flag', 'sample/src/API/Types.antt', 1),
    (USER, 4, 'Flag.on', 'sample/src/API/Types.antt', 2),
]
SAMPLE_SITES = [
    (ROOT, 1, 'Types', TYPES, 0), (ROOT, 2, 'API', API, 0), (ROOT, 3, 'Consumer', USER, 0),
    (USER, 4, 'A.Status', API, 1), (USER, 5, 'A.yes', API, 2),
    (USER, 8, 'Mode.off', TYPES, 3),
    (API, 1, 'Status', TYPES, 1, 'Flag'), (API, 2, 'yes', TYPES, 2, 'on'),
]


def check_antt(binary):
    """Require admission of the four modules and a scope refusal for private access."""
    for files, code, message in ((SAMPLE, 0, '5 declaration(s) admitted, 0 not'),
                                 (PRIVATE, 1, 'private to'),
                                 (NESTED, 0, '4 declaration(s) admitted, 0 not'),
                                 (HIDDEN, 1, 'private to')):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'sample/src').mkdir(parents=True)
            (root / 'sample/antt-project.json').write_text('{"name":"sample"}', encoding='utf8')
            for name, source in files.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(source, encoding='utf8')
            result = subprocess.run([binary, 'check', '--no-cache', 'src'], cwd=root / 'sample',
                                    capture_output=True, text=True, timeout=40)
            report = result.stdout + result.stderr
            if result.returncode != code or message not in report:
                raise ValueError(f'AnTT oracle mismatch: {report[:1000]}')


def check_links(cli, files, sites):
    """Match both UTF-16 positions and require a single unresolved site for each negative."""
    with tempfile.TemporaryDirectory() as directory:
        dest = Path(directory) / 'graph'
        stats = invoke(cli, 'stream', dest, '--semantic', data=b''.join(frames(files)))
        for ext, provider in (('.rt', 'native-rattle'), ('.antt', 'native-antt')):
            expected = sum(name.endswith(ext) for name in files)
            if expected and stats['providers'].get(provider) != {'files': expected, 'errors': 0}:
                raise ValueError(f'unexpected {provider} coverage for {expected} inputs')
        if not invoke(cli, 'verify', dest)['verified']:
            raise ValueError('invalid snapshot')
        graph = invoke(cli, 'export', dest)
    nodes = {node['id']: node for node in graph['nodes']}
    edges = defaultdict(list)
    # A missing edge counts as correct only if the unresolved reference is still observable.
    for node in nodes.values():
        for miss in node.get('unresolved', []):
            key = node['file'], miss['line'], miss['column']
            edges[key].append((miss['reason'], None, None, None, miss['name']))
    for edge in graph['links']:
        if edge['relation'] == 'contains':
            continue
        src, dst = nodes[edge['source']], nodes[edge['target']]
        key = src['file'], edge['line'], edge['column']
        edges[key].append((edge['relation'], dst['file'], dst['line'], dst['column'], dst['name']))
    mismatches = []
    for source, line, token, target, declaration, *override in sites:
        pos = column(files[source].splitlines()[line - 1], token)
        if target is None:
            want = [('unresolved', None, None, None, token)]
        elif declaration == 0:
            want = [('includes', target, 1, 1, target)]
        else:
            name = override[0] if override else token.split('.')[-1]
            target_pos = column(files[target].splitlines()[declaration - 1], name)
            want = [('uses', target, declaration, target_pos, name)]
        actual = edges[source, line, pos]
        if actual != want:
            mismatches.append(f'{source}:{line}:{pos} {token} expected {want}, got {actual}')
    return {'checked': len(sites), 'mismatched': mismatches}


def main():
    """Exercise the current CLI with optional before measurement and local AnTT checks."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary')
    parser.add_argument('root', type=Path, help='repository containing rattle/compiler')
    parser.add_argument('--before')
    parser.add_argument('--antt', type=Path, help='trusted AnTT executable for the synthetic library')
    args = parser.parse_args()
    sites = compiler_sites()
    files = compiler_files(args.root, sites)
    report = {'revision': REVISION, 'sha256': DIGEST, 'files': len(files)}
    if args.antt:
        check_antt(args.antt.resolve())
        report['antt'] = {'admitted': [5, 4], 'privateImportRejected': True, 'privateModuleRejected': True}
    if args.before:
        report['before'] = check_links(args.before, files, sites)
    report['compiler'] = check_links(args.binary, files, sites)
    report['aliases'] = check_links(args.binary, SAMPLE, SAMPLE_SITES)
    report['private'] = check_links(args.binary, PRIVATE, [(USER, 1, 'hidden', None, None)])
    report['nested'] = check_links(args.binary, NESTED, NESTED_SITES)
    denied = [(path, line, name, None, None) for path, line, name, *_ in NESTED_SITES]
    report['hidden'] = check_links(args.binary, HIDDEN, denied)
    print(json.dumps(report, indent=2, ensure_ascii=False))
    if any(report[key]['mismatched'] for key in ('compiler', 'aliases', 'private', 'nested', 'hidden')):
        raise SystemExit('Rattle/AnTT reference mismatch')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        raise SystemExit(str(error)) from error
