"""Compare mapped reverse dependencies with independent builds and old readers."""
import sys
import unittest

import kernel
from stream import frames, invoke
from typed_rebinding import FLAGS
from ts_rebinding_bench import check_oracles


def fingerprint(data, seed):
    """Reproduce storage::hash for a legacy provider-only directory fixture."""
    prime = 1099511628211
    mask = (1 << 64) - 1
    for value in data:
        seed = (seed ^ value) * prime & mask
    return (seed ^ len(data)) * prime & mask


def sections(data):
    """Split the two length-checked posting streams without using the SDK reader."""
    if data[8:16] != b'\0\0\0\0USE2':
        raise AssertionError('missing reverse index')
    end = 24 + int.from_bytes(data[16:24], 'little')
    return data[24:end], data[end:-16]


def legacy(data):
    """Drop the reverse section and pin the old provider table to the same facts."""
    providers, _ = sections(data)
    if int.from_bytes(providers[:4], 'little') >= 8192:
        raise ValueError('use a legacy binary for paged provider tables')
    facts = data[-16:-8]
    seed = int.from_bytes(facts, 'little')
    if data[:8] == b'CTBIND03':
        seed = fingerprint(data[:8], seed)
    check = fingerprint(providers, seed)
    return data[:8] + providers + facts + check.to_bytes(8, 'little')


class ConsumerIndex(unittest.TestCase):
    """Validate both binding directions across page and ordinal boundaries."""

    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start

    def edit(self, changes):
        """Require canonical bytes and equivalent CTSYMB05 lookups after remapping."""
        self.serial += 1
        out = self.root / f'edit{self.serial}'
        cold = self.root / f'cold{self.serial}'
        result = invoke(kernel.CLI, 'update', self.current, out, data=b''.join(frames(changes)))
        for path, value in changes.items():
            if value is None:
                del self.files[path]
            else:
                self.files[path] = value
        invoke(kernel.CLI, 'stream', cold, *self.options, data=b''.join(frames(self.files)))
        check_oracles(kernel.CLI, cold, out, ('keep', 'pending', 'use', 'old', 'newer'))
        self.current = out
        return result

    def bindings(self):
        """Read only the current immutable snapshot's directory."""
        return (self.current / 'bindings.ctb').read_bytes()

    def test_body_only(self):
        """A stable caller can change its unresolved name before the target arrives."""
        api = 'export class Api { static old() {} }'
        caller = "import {Api} from './api'; function use(){ Api.old(); Api.old(); }"
        files = {f'idle/{i:03}.ts': f'export function f{i}() {{}}' for i in range(135)}
        files.update({'api.ts': api, 'z.js': caller})
        self.start(files, *FLAGS)
        initial = self.bindings()
        shifted = caller.replace('old', 'newer')
        result = self.edit({'z.js': shifted})
        self.assertEqual(result['snapshot']['unresolved'], 2)
        providers, consumers = sections(self.bindings())
        old_providers, old_consumers = sections(initial)
        self.assertEqual(providers, old_providers)
        self.assertNotEqual(consumers, old_consumers)
        result = self.edit({'z.js': shifted + ' // trailing comment'})
        self.assertTrue(result['fastUpdate'])
        self.assertEqual(result['consumerLookups'], 0)
        self.assertEqual(sections(self.bindings())[1], consumers)
        result = self.edit({'api.ts': api.replace('old', 'newer')})
        self.assertEqual((result['rebound'], result['snapshot']['unresolved']), (2, 0))
        self.assertEqual((result['consumerLookups'], result['consumerCandidates']), (2, 1))
        self.edit({'api.ts': api})
        self.edit({'z.js': caller})
        self.assertEqual(self.bindings(), initial)

    def test_shifted_ordinals(self):
        """Cross both the one-byte file limit and the prefix directory threshold."""
        api = 'class Api { static void keep() {} }'
        caller = 'class Caller { void use(){ Api.pending(); } }'
        files = {f'idle/F{i:03}.java': f'class F{i} {{}}' for i in range(254)}
        files.update({'Api.java': api, 'z.java': caller})
        self.start(files, *FLAGS)
        initial = self.bindings()
        calls = ''.join(f'unknown.name{i}();' for i in range(1030))
        self.edit({'000.java': 'class First { void body(){' + calls + '} }'})
        count = int.from_bytes(sections(self.bindings())[1][:4], 'little')
        self.assertGreater(count, 1028)
        result = self.edit({'Api.java': api.replace('keep', 'pending')})
        self.assertEqual(result['rebound'], 2)
        self.assertEqual((result['consumerLookups'], result['consumerCandidates']), (2, 1))
        self.edit({'z.java': None, 'a.java': caller})
        result = self.edit({'Api.java': api})
        self.assertEqual(result['rebound'], 2)
        self.edit({'000.java': None, 'a.java': None, 'z.java': caller})
        self.assertEqual(self.bindings(), initial)

    def test_unkeyed_sites(self):
        """A receiver with no lexical lookup key still consumes the member spelling."""
        api = 'class Api { void keep() {} }'
        self.start({
            'Api.java': api,
            'Use.java': 'class Use { void run(){ unknown.receiver().missing(); } }',
            'Other.ts': 'export function run(){ unknown.receiver().missing(); }',
        }, *FLAGS)
        result = self.edit({'Api.java': api.replace('keep', 'missing')})
        self.assertEqual(result['rebound'], 2)
        # The name bucket also finds the ES caller. Only Java is rebound here.
        self.assertEqual((result['consumerLookups'], result['consumerCandidates']), (2, 2))
        self.assertEqual(self.edit({'Api.java': api})['rebound'], 2)

    def test_page_threshold(self):
        """Grow, shrink and restore a table with unresolved calls spanning all file pages."""
        def caller(i, count):
            calls = ''.join(f'Api.m{n}();' for n in range(count))
            return f'class X{i} {{ void run() {{ {calls} }} }}'

        api = 'class Api { static void foo() {} }'
        files = {f'X{i:03}.java': caller(i, 16) for i in range(255)}
        self.start({'Api.java': api, **files}, *FLAGS)
        initial = self.bindings()
        self.edit({'X255.java': caller(255, 15)})
        self.assertEqual(int.from_bytes(sections(self.bindings())[1][:4], 'little'), 8190)
        self.edit({'X255.java': caller(255, 16)})
        self.assertEqual(int.from_bytes(sections(self.bindings())[1][:4], 'little'), 8192)
        result = self.edit({'Api.java': api.replace('foo', 'm15')})
        self.assertEqual(result['consumerCandidates'], 256)
        self.assertEqual(result['rebound'], 257)
        self.edit({'X255.java': None})
        self.edit({'Api.java': api})
        self.assertEqual(self.bindings(), initial)

    def test_field_only(self):
        """An unrelated field may have the same name as the renamed method."""
        api = 'export class Api { static file() {} }'
        self.start({
            'api.ts': api,
            'caller.ts': "import {Api} from './api'; function use(){ Api.file(); }",
            'field.ts': 'class Box { file: number; } function read(b: Box){ b.file = 1; return b.file; }',
        }, *FLAGS)
        graph = invoke(kernel.CLI, 'export', self.current)
        kinds = {e['relation'] for e in graph['links'] if e['name'] == 'file'}
        self.assertTrue({'reads_field', 'writes_field', 'calls'} <= kinds)
        for source in (api.replace('file', 'renamed'), api):
            result = self.edit({'api.ts': source})
            self.assertEqual(result['rebound'], 2)
            self.assertEqual((result['consumerLookups'], result['consumerCandidates']), (2, 1))

    def test_legacy(self):
        """A provider-only snapshot must use the full legacy scan across revisions."""
        api = 'class Api { static void keep() {} }'
        self.start({'Api.java': api,
                    'Use.java': 'class Use { void run(){ Api.pending(); } }'}, *FLAGS)
        path = self.current / 'bindings.ctb'
        path.write_bytes(legacy(path.read_bytes()))
        for i, source in enumerate((api.replace('keep', 'pending'), api)):
            out, cold = self.root / f'old{i}', self.root / f'cold{i}'
            delta = {'Api.java': source}
            result = invoke(kernel.CLI, 'update', self.current, out, data=b''.join(frames(delta)))
            self.assertEqual(result['rebound'], 2)
            self.assertEqual((result['consumerLookups'], result['consumerCandidates']), (0, 0))
            self.files.update(delta)
            invoke(kernel.CLI, 'stream', cold, *self.options, data=b''.join(frames(self.files)))
            for item in cold.iterdir():
                value = item.read_bytes()
                if item.name == 'bindings.ctb':
                    value = legacy(value)
                self.assertEqual((out / item.name).read_bytes(), value, item.name)
            self.current = out

    def test_bad_companion(self):
        """Never publish a delta with a stale, shortened or damaged reverse table."""
        self.start({'a.ts': 'export function a(){ unknown(); }'}, *FLAGS)
        stale = self.bindings()
        self.edit({'a.ts': 'export function a(){ another(); }'})
        good = self.bindings()
        path = self.current / 'bindings.ctb'
        samples = [
            stale, good[:-17] + good[-16:],
            good[:-17] + bytes([good[-17] ^ 1]) + good[-16:],
            good[:16] + bytes([255]) * 8 + good[24:],
            good[:15] + b'1' + good[16:],
        ]
        for i, sample in enumerate(samples):
            with self.subTest(sample=i):
                path.write_bytes(sample)
                out = self.root / f'rejected{i}'
                invoke(kernel.CLI, 'update', self.current, out, data=b''.join(frames({})), fail=True)
                self.assertFalse(out.exists())
        path.write_bytes(good)
        self.edit({})


if __name__ == '__main__':
    kernel.CLI = sys.argv.pop(1)
    unittest.main()
