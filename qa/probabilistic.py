"""Contracts for optional structural profiles and their graph of uncertain calls."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

from stream import frames, invoke


class Profiles(unittest.TestCase):
    def setUp(self):
        """Reserve independent immutable snapshots for the CLI invocations."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def build(self, name, files, *flags):
        """Create a profile without separately requesting inference or indexing."""
        folder = self.root / name
        invoke(CLI, 'stream', folder, '--probabilistic', *flags, data=b''.join(frames(files)))
        self.assertTrue((folder / 'profile.ctp').is_file())
        self.assertTrue((folder / 'facts.cti').is_file())
        return folder

    def profiles(self, folder, *filters):
        """Validate confidence ranges, rule evidence and every emitted target coordinate."""
        result = invoke(CLI, 'profile', folder, *filters)
        self.assertEqual(result['version'], 1)
        groups = {}
        for profile in result['profiles']:
            language = profile['language']
            self.assertNotIn(language, groups)
            groups[language] = profile
            for kind in ('rules', 'nodes', 'links'):
                for row in profile[kind]:
                    self.assertLessEqual(0, row['confidence'])
                    self.assertLessEqual(row['confidence'], 1)
            for rule in profile['rules']:
                self.assertGreaterEqual(rule['support'], 0)
                self.assertGreaterEqual(rule['conflicts'], 0)
                self.assertTrue(rule['pattern'])
            nodes = {(n['file'], n['line'], n['column']): n for n in profile['nodes']}
            self.assertEqual(len(nodes), len(profile['nodes']))
            for edge in profile['links']:
                target = nodes[edge['targetFile'], edge['targetLine'], edge['targetColumn']]
                caller = nodes[edge['file'], edge['callerLine'], edge['callerColumn']]
                self.assertEqual(caller['name'], edge['caller'])
                self.assertEqual(target['name'], edge['name'])
                self.assertEqual(target['owner'], edge['owner'])
                self.assertEqual(target['arity'], edge['arity'])
        return groups

    def test_incremental_learning(self):
        """Adding and removing a peer must change recognition in an untouched file."""
        lone = {'a.ZzQ': 'spark twice(x)\n    return x + x\n'}
        peer = {'b.zzq': 'spark run(x)\n    return twice(x)\n'}
        flags = ('--semantic', '--incremental', '--segmented')
        first = self.build('one', lone, *flags)
        self.assertFalse(self.profiles(first)['zzq']['nodes'])
        second = self.root / 'two'
        stats = invoke(CLI, 'update', first, second, data=b''.join(frames(peer)))
        self.assertEqual(stats['parsed'], 1)
        cold = self.build('cold', peer | lone, *flags, '--jobs', '2')
        self.assertEqual((cold / 'profile.ctp').read_bytes(), (second / 'profile.ctp').read_bytes())
        self.assertEqual(self.profiles(cold), self.profiles(second))
        learned = self.profiles(second)['zzq']
        self.assertEqual(learned['files'], 2)
        self.assertEqual(sorted(n['name'] for n in learned['nodes']), ['run', 'twice'])
        self.assertTrue(any(r['kind'] == 'declaration' and r['support'] >= 2 for r in learned['rules']))
        self.assertEqual([(e['file'], e['name'], e['targetFile']) for e in learned['links']],
                         [('b.zzq', 'twice', 'a.ZzQ')])
        third = self.root / 'three'
        invoke(CLI, 'update', second, third, data=b''.join(frames({'b.zzq': None})))
        self.assertEqual(self.profiles(third), self.profiles(first))
        self.assertEqual((third / 'profile.ctp').read_bytes(), (first / 'profile.ctp').read_bytes())

    def test_counterevidence(self):
        """A prototype weakens a learned introducer and a tie withdraws weak declarations."""
        files = {'a.zzq': 'spark twice(x)\n    return x + x',
                 'b.zzq': 'spark run(x)\n    return twice(x)'}
        folder = self.build('shapes', files)
        base = self.profiles(folder)['zzq']
        previous = next(r for r in base['rules'] if r['kind'] == 'declaration')
        for number, name in enumerate(('short', 'long'), 1):
            dest = self.root / name
            change = {name + '.zzq': f'spark {name}(x);'}
            invoke(CLI, 'update', folder, dest, data=b''.join(frames(change)))
            profile = self.profiles(dest)['zzq']
            shape = next(r for r in profile['rules'] if r['kind'] == 'declaration')
            self.assertEqual(shape['conflicts'], number)
            self.assertLess(shape['confidence'], previous['confidence'])
            previous = shape
            folder = dest
        self.assertFalse(profile['nodes'])
        self.assertFalse(profile['links'])

    def test_scope_and_boundaries(self):
        """An inner begin/end must not close its caller and a nested helper stays private."""
        files = {'blocks.zzq': 'spark twice(x) begin\n  return x + x\nend\n'
                               'spark run(x) begin\n  if x begin\n    twice(x)\n  end\n'
                               '  return twice(x)\nend\n',
                 'inner.zzq': 'fn parent(x) { fn helper(a) {return a;} return helper(x); }\n'
                              'fn peer(y) { return helper(y); }\n'}
        group = self.profiles(self.build('scopes', files))['zzq']
        edges = sorted((e['caller'], e['line'], e['name']) for e in group['links'])
        self.assertEqual(edges, [('parent', 1, 'helper'), ('run', 6, 'twice'), ('run', 8, 'twice')])
        self.assertTrue({'block', 'nesting'}.issubset({r['kind'] for r in group['rules']}))

    def test_arity_shadow(self):
        """A local spelling shadows the outer candidate even for incompatible arity."""
        files = {'scope.zzq': 'fn pick(a,b){return a;}\n'
                              'fn run(){ fn pick(x){return x;} return pick(1,2); }\n'
                              'fn peer(){ return pick(1,2); }'}
        group = self.profiles(self.build('shadow', files))['zzq']
        self.assertEqual([e['caller'] for e in group['links']], ['peer'])

    def test_bare_convention(self):
        """A value, a compound expression and a shadowed parameter are not bare calls."""
        files = {'bare.zzq': 'fn twice(x) {return x + x;}\n'
                             'fn sum(x, y) {return x + y;}\n'
                             'fn run(x) {return twice x;}\n'
                             'fn combine(x, y) {return sum x, y;}\n'
                             'fn value() {return twice;}\n'
                             'fn ambiguous(x, y) {return twice x + y;}\n'
                             'fn shadow(twice, x) {return twice x;}'}
        group = self.profiles(self.build('bare', files))['zzq']
        calls = sorted((e['caller'], e['name']) for e in group['links'])
        self.assertEqual(calls, [('combine', 'sum'), ('run', 'twice')])
        self.assertTrue(all(e['style'] == 'name args' for e in group['links']))

    def test_receivers(self):
        """Only the correct method owner can match a known receiver type and arity."""
        files = {'method.zzq': 'class Scale {\n  static up(x) { return x; }\n'
                               '  static run(n) { return Scale.up(n); }\n}\n'
                               'class Other { static up(x) { return x; } }\n'
                               'fn use(obj: Scale){\n'
                               '  if (ok) { let obj = other; obj.up(0); }\n'
                               '  obj.up(1); holder.obj.up(1); obj.up(1,2);\n'
                               '}\n'
                               'fn make(){ let x = new Scale(); x.up(2); }\n'
                               'fn unknown(x){ x.up(3); }\n'}
        group = self.profiles(self.build('typed', files))['zzq']
        calls = sorted((e['line'], e['receiver'], e['type'], e['owner']) for e in group['links'])
        self.assertEqual(calls, [(3, 'Scale', 'Scale', 'Scale'), (8, 'obj', 'Scale', 'Scale'),
                                 (10, 'x', 'Scale', 'Scale')])
        self.assertTrue({'type', 'call'}.issubset({r['kind'] for r in group['rules']}))
        self.assertTrue(any(r['kind'] == 'type' and r['conflicts'] > 0 for r in group['rules']))

    def test_threshold_roundtrip(self):
        """An inclusive threshold must retain a call at its displayed confidence."""
        files = {'local.zzq': 'fn pick(x){return x;} fn run(){return pick(1);}'}
        folder = self.build('threshold', files)
        links = self.profiles(folder)['zzq']['links']
        self.assertEqual(len(links), 1)
        threshold = str(links[0]['confidence'])
        filtered = self.profiles(folder, '--min-confidence', threshold)
        self.assertEqual(filtered['zzq']['links'], links)

    def test_probability_format(self):
        """Apply one strict, locale-independent decimal grammar to both entry points."""
        folder = self.build('decimals', {'f.zzq': 'fn pick(x){return x;} fn go(){return pick(1);}'})
        model = folder.parent / 'probability.cal'
        for value in ('0', '-0', '.25', '1.', '0.99', '5e-1', '1E+0', '5e-324'):
            with self.subTest(value=value):
                model.write_text(f'CTCAL1\n{value} 1\n')
                invoke(CLI, 'profile', folder, '--calibration', model, '--min-confidence', value)
        for value in ('+0.4', ' 0.5', '0.5 ', '0,5', '0x1p-1', '1e', '1e-9999',
                      '2e+8', '-0.1', '1.01', '.', 'nan', 'inf', '0.5xyz'):
            with self.subTest(value=value):
                invoke(CLI, 'profile', folder, '--min-confidence', value, fail=True)
                model.write_text(f'CTCAL1\n{value} 0\n')
                invoke(CLI, 'profile', folder, '--calibration', model, fail=True)

    def test_uncertainty(self):
        """Equally supported peers split confidence and can be filtered out at query time."""
        files = {'x.zzq': 'fn pick(a) {return a;}',
                 'y.zzq': 'fn pick(b) {return b;}',
                 'z.zzq': 'fn run() {return pick(2);}'}
        folder = self.build('choices', files)
        links = self.profiles(folder)['zzq']['links']
        self.assertEqual(sorted(e['targetFile'] for e in links), ['x.zzq', 'y.zzq'])
        self.assertGreater(links[0]['confidence'], 0)
        self.assertAlmostEqual(links[0]['confidence'], links[1]['confidence'])
        self.assertLessEqual(sum(e['confidence'] for e in links), 1.000001)
        filtered = self.profiles(folder, '--min-confidence', '0.75')
        self.assertFalse(filtered['zzq']['links'])
        for threshold in ('-1', '1.1', 'nan', '0.25garbage'):
            invoke(CLI, 'profile', folder, '--min-confidence', threshold, fail=True)
        # Neither the regular graph nor the stored profile is rewritten by a threshold query.
        self.assertEqual(self.profiles(folder)['zzq']['links'], links)
        self.assertFalse(invoke(CLI, 'export', folder)['links'])

    def test_opt_in_and_isolation(self):
        """Known providers, different suffixes, strings and comments cannot supply a target."""
        files = {'typed.py': 'def pick(x): return x',
                 'source.zzq': 'fn pick(x){return x;}',
                 'caller.qzx': 'fn run(){ pick(3); /* PRIVATE_COMMENT */ "PRIVATE_LITERAL"; }'}
        ordinary = self.root / 'ordinary'
        invoke(CLI, 'stream', ordinary, '--infer', '--index', data=b''.join(frames(files)))
        self.assertFalse((ordinary / 'profile.ctp').exists())
        root = self.root / 'src'
        root.mkdir()
        for path, content in files.items():
            (root / path).write_text(content)
        folder = self.root / 'directory'
        invoke(CLI, 'build', root, folder, '--probabilistic')
        groups = self.profiles(folder)
        self.assertEqual(set(groups), {'zzq', 'qzx'})
        self.assertFalse(groups['qzx']['links'])
        self.assertEqual(invoke(CLI, 'export', folder)['nodes'], invoke(CLI, 'export', ordinary)['nodes'])
        for marker in ('PRIVATE_LITERAL', 'PRIVATE_COMMENT'):
            self.assertNotIn(marker, json.dumps(groups))
            self.assertNotIn(marker.encode(), (folder / 'profile.ctp').read_bytes())

    def test_foreign_profile(self):
        """The sidecar belongs to one snapshot even when filenames are unchanged."""
        files = {'lib.zzq': 'fn helper(x) {return x;}'}
        source = self.build('source', files)
        other = self.build('other', {'lib.zzq': 'fn renamed(x) {return x;}'})
        path = source / 'profile.ctp'
        path.write_bytes((other / 'profile.ctp').read_bytes())
        invoke(CLI, 'profile', source, fail=True)
        invoke(CLI, 'verify', source, fail=True)
        path.unlink()
        invoke(CLI, 'verify', source, fail=True)
        invoke(CLI, 'update', source, self.root / 'missing', data=b''.join(frames({})), fail=True)

    def test_nested_examples_do_not_teach_rules(self):
        """A matching markup wrapper cannot promote a weak declaration in a peer file."""
        folder = self.build('example', {
            'sample.zzq': '<sample>\n  spark render(x)\n    return draw(x)\n</sample>',
            'impl.zzq': 'spark live(x)\n  return render(x)\n'})
        group = self.profiles(folder)['zzq']
        self.assertEqual(group['nodes'], [])
        self.assertEqual(group['links'], [])
        self.assertEqual([r['support'] for r in group['rules'] if r['kind']=='declaration'], [1])

    def test_corrupt_profile(self):
        """A damaged sidecar cannot silently lose evidence on the next incremental update."""
        folder = self.build('broken', {'a.zzq': 'fn run(x){ return x; }'})
        path = folder / 'profile.ctp'
        data = bytearray(path.read_bytes())
        data[len(data) // 2] ^= 0x20
        path.write_bytes(data)
        invoke(CLI, 'profile', folder, fail=True)
        dest = self.root / 'bad'
        invoke(CLI, 'update', folder, dest, data=b''.join(frames({})), fail=True)
        self.assertFalse(dest.exists())


if __name__ == '__main__':
    CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
