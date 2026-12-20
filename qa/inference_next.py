"""Check scope-aware calibration and repeated syntax discovery through the public CLI."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

import calibration_i7
import unseen
from stream import frames, invoke


def imported(language, modules):
    """Generate sites with a unique, deliberately misleading namesake in another module."""
    target, caller = {
        'Python': ('def lookup():\n    return 1',
                   'from @ import lookup\ndef action$():\n    return lookup()'),
        'Kotlin': ('package common\nfun lookup() = 1',
                   'package client$\nimport @.lookup\nfun task$() = lookup()'),
        'JavaScript': ('export function lookup() {return 1;}',
                       'import { lookup } from "./@";\nexport function task$() { return lookup(); }'),
    }[language]
    files = {'common.masked': target}
    labels = {}
    for index, module in enumerate(modules):
        path = f'app{index}.masked'
        files[path] = caller.replace('@', module).replace('$', str(index))
        labels[path] = int(module == 'common')
    return files, labels


def cross_sites(cli, language, imports, calibration=None):
    """Reject coverage changes rather than dropping difficult sites from scoring."""
    files, labels = imported(language, imports)
    sites, _ = calibration_i7.run(cli, files, calibration)
    result = []
    if sorted(path for path, _, _ in sites) != sorted(labels):
        raise ValueError('incomplete import controls')
    for (path, _, _), (edge,) in sites.items():
        if edge['targetFile'] != 'common.masked' or not edge['crossFile'] or edge['name'] != 'lookup':
            raise ValueError('unexpected candidate')
        result.append((edge['confidence'], labels[path], 'cross'))
    return result


def training(cli):
    """Use locked unfamiliar examples and a separate set of Python module boundaries."""
    files, _, truth = unseen.corpus()
    sites, _ = calibration_i7.run(cli, files)
    rows = []
    for (path, line, column), edges in sites.items():
        positive = False
        for edge in edges:
            if edge['crossFile']:
                raise ValueError('expected only local sites in training corpus')
            source = (path, edge['callerLine'], edge['caller'])
            target = (path, edge['targetLine'], edge['name'])
            positive |= (source, line, column, target) in truth['calls']
        score = min(1, min(edge['confidence'] for edge in edges) * len(edges))
        rows.append((score, int(positive), 'local'))
    rows.extend(cross_sites(cli, 'Python',
                            ['common', 'io', 'project', 'theme', 'common', 'view', 'tools']))
    return rows


def evaluate(before, after, folder):
    """Fit both versions to identical labels and score disjoint examples and controls."""
    folder.mkdir(exist_ok=True)
    rows = training(before)
    report = {'training': {'sites': len(rows), 'positives': sum(row[1] for row in rows)}}
    initial = unseen.FIXTURE, unseen.LOCK
    for version, cli in [(1, before), (2, after)]:
        model = folder / f'scope-v{version}.cal'
        data = [f'CTCAL{version}']
        for score, label, scope in rows:
            suffix = ' ' + scope if version == 2 else ''
            data.append(f'{score:.17g} {label}{suffix}')
        model.write_text('\n'.join(data) + '\n')
        try:
            metrics = calibration_i7.heldout(cli, model)
        finally:
            unseen.FIXTURE, unseen.LOCK = initial
        for language, modules in [('Kotlin', ['common', 'lookupkit', 'data', 'common', 'other']),
                                  ('JavaScript', ['worker', 'api', 'common', 'ui', 'common'])]:
            raw = cross_sites(cli, language, modules)
            fitted = cross_sites(cli, language, modules, model)
            metrics[language] = {
                'emitted_sites': len(raw), 'positives': sum(y for _, y, _ in raw),
                'raw_brier': sum((p-y)**2 for p, y, _ in raw)/len(raw),
                'calibrated_brier': sum((p-y)**2 for p, y, _ in fitted)/len(fitted)}
        sites = sum(x['emitted_sites'] for x in metrics.values())
        total = {'emitted_sites': sites, 'positives': sum(x['positives'] for x in metrics.values())}
        for metric in ('raw_brier', 'calibrated_brier'):
            total[metric] = sum(x[metric]*x['emitted_sites'] for x in metrics.values())/sites
        metrics['overall'] = total
        report[f'CTCAL{version}'] = metrics
    return report


class InferenceNext(unittest.TestCase):
    def setUp(self):
        """Create a fresh namespace for immutable snapshots and calibration files."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def build(self, files, name='base'):
        """Build a segmented profile without passing source file names to the calibrator."""
        path = self.root / name
        invoke(CLI, 'stream', path, '--probabilistic', '--incremental', '--segmented',
               data=b''.join(frames(files)))
        return path

    def test_discovery(self):
        """Repeated syntax is advisory, language-local and retractable across edits."""
        files = {'one.xyzq': 'sig leaf(x) ~> x\n// sig ignored(x) ~> x',
                 'other.zzxz': 'sig spin(x) ~> x',
                 'ghost.xyzq': '"sig dead(x) ~> leaf(x)"'}
        path = self.build(files)
        empty = invoke(CLI, 'profile', path)
        self.assertFalse(any(g['rules'] for g in empty['profiles']))
        changes = {'two.xyzq': 'sig calc(x) ~> leaf(x)'}
        updated = self.root / 'updated'
        invoke(CLI, 'update', path, updated, data=b''.join(frames(changes)))
        cold = self.build(files | changes, 'cold')
        self.assertEqual((updated/'profile.ctp').read_bytes(), (cold/'profile.ctp').read_bytes())
        groups = invoke(CLI, 'profile', updated)['profiles']
        rules = [r for g in groups for r in g['rules']]
        self.assertEqual([(r['kind'], r['pattern'], r['support']) for r in rules],
                         [('candidate', 'sig (...) ~> expression', 2)])
        self.assertFalse(any(g['nodes'] or g['links'] for g in groups))
        self.assertFalse(invoke(CLI, 'export', updated)['links'])
        restored = self.root / 'restored'
        invoke(CLI, 'update', updated, restored, data=b''.join(frames({'two.xyzq': None})))
        self.assertEqual(invoke(CLI, 'profile', restored), empty)

    def test_inline_keyword(self):
        """Normalize keyword separators and keep existing declarations out of candidates."""
        text = ('def leaf(x), do: x\ndef calc(x), do: leaf(x)\n'
                'fn known(x) {return x;}\nfn other(x) {return known(x);}')
        group = invoke(CLI, 'profile', self.build({'a.xyzq': text}))['profiles'][0]
        self.assertEqual([r['pattern'] for r in group['rules'] if r['kind']=='candidate'],
                         ['def (...) , word: expression'])
        self.assertEqual([e['name'] for e in group['links']], ['known'])

    def test_scope(self):
        """Apply independent fits, then exercise sparse fallback and malformed inputs."""
        path = self.build({'a.xyzq': 'fn leaf(x){return x;}\nfn run(x){return leaf(x);}',
                           'b.xyzq': 'fn root(y){return leaf(y);}'})
        model = self.root / 'labels.cal'
        args = ('profile', path, '--calibration', model)
        model.write_text('CTCAL2\n' + '0.6 1 local\n0.6 0 cross\n'*4)
        profile = invoke(CLI, *args)
        self.assertEqual(profile['linkCalibration'], 'scope-bins-v2')
        edges = profile['profiles'][0]['links']
        self.assertEqual({e['crossFile']: e['confidence'] for e in edges}, {False:5/6, True:1/6})
        self.assertEqual(len(invoke(CLI, *args, '--min-confidence', '0.5')['profiles'][0]['links']), 1)
        model.write_text('CTCAL2\n0.5 0 cross\n0.5 1 local')
        for edge in invoke(CLI, *args)['profiles'][0]['links']:
            self.assertEqual(edge['confidence'], 0.5)
        for bad in ['', '0.6 1', '0.6 1 remote', '0.5 2 local', '0.6 1 local ', 'nan 1 cross']:
            model.write_text('CTCAL2\n'+bad)
            invoke(CLI, *args, fail=True)

    def test_holdout(self):
        """Check coverage and Brier score on independently labelled import controls."""
        scores = evaluate(CLI, CLI, self.root)
        pooled = scores['CTCAL1']['overall']
        scoped = scores['CTCAL2']['overall']
        self.assertGreaterEqual(scoped['emitted_sites'], 53)
        self.assertEqual(scoped['emitted_sites'], pooled['emitted_sites'])
        self.assertLess(scoped['calibrated_brier'], pooled['calibrated_brier'])


if __name__ == '__main__':
    if sys.argv[1] == '--report':
        print(json.dumps(evaluate(*map(Path, sys.argv[2:])), indent=2))
    else:
        CLI = sys.argv[1]
        unittest.main(argv=sys.argv[:1])
