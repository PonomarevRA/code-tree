"""Fit site probabilities on existing fixtures, then check separate compiler inputs."""
from collections import defaultdict
from hashlib import sha256
from pathlib import Path
from tempfile import TemporaryDirectory
import json
import sys

from stream import frames, invoke
import unseen

# These calls are a purposive sample, not a label for every candidate.
# Each item specifies (call line, caller, callee, declaration line).
SITES = {
    'Parse.zig': [(1509,'parseSingleAssignExpr','assignOpNode',1534),
                  (1523,'finishAssignExpr','assignOpNode',1534)],
    'ast.py': [(78,'_convert_num','_raise_malformed_node',71),
               (82,'_convert_signed_num','_convert_num',76)],
    'fn.v': [(54,'call_expr','call_args',117),(302,'fn_decl','fn_receiver',699)],
    'lparser.c': [(88,'checklimit','errorlimit',74),(109,'check','error_expected',68)],
    'parser.cr': [(357,'parse_op_assign_no_control','parse_op_assign',360),
                  (379,'parse_op_assign','can_be_assigned?',6184)],
    'parser.go': [(77,'init','next',219),(140,'next0','printTrace',83)],
    'parser.nim': [(157,'openParser','getTok',133),(164,'openParser','openParser',149)],
}

SOURCES = {
    'Parse.zig': ('ziglang/zig/0.13.0/lib/std/zig/Parse.zig',
        '92f566440763f1d156bdc8257e4c04c2c36c0d47e69eb8f28c196ba1e2a79c1e'),
    'parser.go': ('golang/go/go1.23.0/src/go/parser/parser.go',
        '169e88c00f8171bc1973f37ad66fa3f689bd2e5825e981614a618c89154e6802'),
    'parser.nim': ('nim-lang/Nim/v2.2.0/compiler/parser.nim',
        '15b47751da0791bc233071041c2a611ccfee7b4add9cad5f12f4cbe59f4aa870'),
    'ast.py': ('python/cpython/v3.13.2/Lib/ast.py',
        '287a92c9f6d2658b71e93c4cc3881cb14f2181e56b4b16a6046fbdcf80495ab9'),
    'fn.v': ('vlang/v/0.4.8/vlib/v/parser/fn.v',
        '75f8b0c1900b24ae66113f6d243eab525b989d8967a1b4cb526aac36132be8c2'),
    'parser.cr': ('crystal-lang/crystal/1.14.0/src/compiler/crystal/syntax/parser.cr',
        '67f4e3e2fa959d13948bb2391a18ac9cda593a2635dc871cd631b7e4b8c3e2f5'),
    'lparser.c': ('lua/lua/v5.4.7/lparser.c',
        'bc3f7f5dbffd7f67228a455e8b280b2cfc36c6e604081687dc9ff923fcf1599e'),
}


def run(cli, files, calibration=None):
    """Collect site groups and the two graph sizes without persisting sources."""
    with TemporaryDirectory() as tmp:
        dest = Path(tmp)/'snapshot'
        stats = invoke(cli, 'stream', dest, '--probabilistic', data=b''.join(frames(files)))
        if not invoke(cli, 'verify', dest)['verified']:
            raise ValueError('snapshot did not verify')
        flags = ['--calibration', calibration] if calibration else []
        result = invoke(cli, 'profile', dest, *flags)
        sites = defaultdict(list)
        for group in result['profiles']:
            for edge in group['links']:
                sites[edge['file'], edge['line'], edge['column']].append(edge)
        metrics = dict(nodes=stats['nodes'], edges=stats['edges'], rejected=stats['inference']['rejected'],
                       profile_links=sum(map(len, sites.values())), graph_bytes=(dest/'graph.ctg').stat().st_size)
    return sites, metrics


def controls(cli, training, calibration=None):
    """Cross-file controls use explicit package boundaries or genuine Go package peers."""
    cases = [('external', 'one', 'two'), ('outside', 'east', 'west'), ('another', 'red', 'blue'),
             ('shared', 'demo', 'demo')] if training else [
                 ('render', 'left', 'right'), ('format', 'alpha', 'beta'), ('notify', 'app', 'app')]
    rows = []
    for name, a, b in cases:
        files = {a+'/target.opaque': f'package {a}\nfunc {name}() {{}}',
                 b+'/caller.opaque': f'package {b}\nfunc run() {{ {name}() }}'}
        sites, _ = run(cli, files, calibration)
        if len(sites)!=1:
            raise ValueError('expected one cross-file control')
        edge = next(iter(sites.values()))[0]
        rows.append([edge.get('structuralConfidence', edge['confidence']), int(a==b), edge['confidence']])
    return rows


def fit(cli, output):
    """Derive binary labels from frozen positional truth, including ambiguous target sets."""
    files, _, truth = unseen.corpus()
    sites, _ = run(cli, files)
    rows = []
    for (path, line, column), edges in sites.items():
        yes = False
        for edge in edges:
            source = (path, edge['callerLine'], edge['caller'])
            target = (edge['targetFile'], edge['targetLine'], edge['name'])
            yes |= (source, line, column, target) in truth['calls']
        rows.append([min(1, min(e['confidence'] for e in edges)*len(edges)), int(yes)])
    rows.extend(row[:2] for row in controls(cli, True))
    output.write_text('CTCAL1\n'+''.join(f'{score:.17g} {label}\n' for score,label in rows))
    return dict(sites=len(rows), positives=sum(row[1] for row in rows), sha256=sha256(output.read_bytes()).hexdigest())


def heldout(cli, calibration):
    """Score all emitted sites in frozen validation and final language families."""
    result = {}
    for split, lock in (
        ('validation', '0164df1ec8616b39db2f4317e165a90ba7493c09b74d81ef1521b18302b9499a'),
        ('final', '1115d582cd6476a5830dc363d02a904d80db9075b3c84c9e9d56f57a9dbc9289'),
    ):
        unseen.FIXTURE = Path(__file__).with_name(split+'_fixtures.json')
        unseen.LOCK = lock
        files, languages, truth = unseen.corpus()
        sites, _ = run(cli, files, calibration)
        raw, adjusted, positive = 0.0, 0.0, 0
        seen = set()
        for (path, line, column), edges in sites.items():
            seen.add(languages[path])
            yes = False
            for edge in edges:
                source = (path, edge['callerLine'], edge['caller'])
                target = (edge['targetFile'], edge['targetLine'], edge['name'])
                yes |= (source, line, column, target) in truth['calls']
            positive += yes
            raw += (min(e['structuralConfidence'] for e in edges)*len(edges)-yes)**2
            adjusted += (sum(e['confidence'] for e in edges)-yes)**2
        result[split] = dict(files=len(files), emitted_languages=sorted(seen), positives=positive,
                             emitted_sites=len(sites), labelled_calls=sum(truth['calls'].values()),
                             raw_brier=raw/len(sites), calibrated_brier=adjusted/len(sites))
    return result


def evaluate(before, after, folder, calibration):
    """Compare all pinned inputs using masked extensions, then score labelled sites only."""
    report = dict(fit=fit(after, calibration), files={})
    scores = []
    for name, (source, digest) in SOURCES.items():
        data = (folder/name).read_bytes()
        if sha256(data).hexdigest()!=digest:
            raise ValueError('invalid source '+name)
        files = {'masked.opaque': data.decode()}
        original, baseline = run(before, files)
        sites, current = run(after, files, calibration)
        labels = SITES[name]
        for records, stats in ((original, baseline), (sites, current)):
            found = {(e['line'],e['caller'],e['name'],e['targetLine']) for group in records.values() for e in group}
            stats['hits'] = len(found.intersection(labels))
        if current['hits']!=len(labels):
            raise ValueError('lost a sampled target in '+name)
        for group in sites.values():
            if any((e['line'],e['caller'],e['name'],e['targetLine']) in labels for e in group):
                scores.append([min(e['structuralConfidence'] for e in group)*len(group),1,
                               sum(e['confidence'] for e in group)])
        report['files'][name] = dict(url='https://raw.githubusercontent.com/'+source, sha256=digest,
                                     sites=labels, before=baseline, after=current)
    cross = controls(after, False, calibration)
    scores.extend(cross)
    report['evaluation'] = dict(sites=len(scores), positives=sum(row[1] for row in scores),
        raw_brier=sum((p-y)**2 for p,y,_ in scores)/len(scores),
        calibrated_brier=sum((p-y)**2 for _,y,p in scores)/len(scores),
        labels='14 selected positive compiler sites, 3 synthetic Go cross-file controls',
        rows_raw_label_calibrated=scores)
    report["heldout"] = heldout(after, calibration)
    return report


if __name__=='__main__':
    print(json.dumps(evaluate(*map(Path,sys.argv[1:])), indent=2))
