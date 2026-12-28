"""Exercise the opt-in TypeScript experiment against independent cold snapshots."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from stream import frames, invoke


FLAG = 'CT_EXPERIMENTAL_TS_REBIND'
FLAGS = ('--semantic', '--incremental', '--segmented')


def independent():
    """
    Cross a directory page boundary using distinct TS modules and public names.
    """
    return {f'f{i}.ts': f'export function value{i}(): number {{ return {i}; }}' for i in range(100)}


def run(binary, *args, files=None, mode=None):
    """
    Control the switch per process and retain raw output, including diagnostics.
    """
    env = os.environ.copy()
    env.pop(FLAG, None)
    if mode is not None:
        env[FLAG] = mode
    data = b''.join(frames(files)) if files is not None else b''
    child = subprocess.run([binary, *args], input=data, capture_output=True, timeout=30,
                           env=env, check=True)
    return child.stdout, child.stderr


class TypeScriptRebinding(unittest.TestCase):
    def start(self, files, flags=FLAGS):
        """
        Construct the original snapshot without activating the experiment.
        """
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.current = self.root / 'base'
        self.files = files.copy()
        self.flags = flags
        self.serial = 0
        run(CLI, 'stream', self.current, *flags, files=files)

    def step(self, changes, rebound, mode='1', route=None):
        """
        Check every byte and diagnostic after each edit, reversing cold input order.
        Compare the CLI path witness as well as the entire ordered multigraph.
        """
        self.serial += 1
        result = self.root / f'update{self.serial}'
        cold = self.root / f'cold{self.serial}'
        out, err = run(CLI, 'update', self.current, result, files=changes, mode=mode)
        update = json.loads(out)
        for path, text in changes.items():
            if text is None:
                del self.files[path]
            else:
                self.files[path] = text
        fresh = dict(reversed(list(self.files.items())))
        reference, diagnostics = run(CLI, 'stream', cold, *self.flags, files=fresh)
        self.assertEqual((update['snapshot'], err), (json.loads(reference), diagnostics))
        self.assertTrue(invoke(CLI, 'verify', result)['verified'])
        self.assertEqual(sorted(p.name for p in cold.iterdir()), sorted(p.name for p in result.iterdir()))
        for item in cold.iterdir():
            self.assertTrue(item.read_bytes() == (result / item.name).read_bytes(), item.name)
        actual = run(CLI, 'export', result)
        self.assertEqual(actual, run(CLI, 'export', cold))
        self.assertEqual(update['rebound'], rebound)
        self.current = result
        if route:
            witness = run(CLI, 'path', result, *route)
            self.assertEqual(witness, run(CLI, 'path', cold, *route))
            return json.loads(witness[0])
        return json.loads(actual[0])

    def test_independent(self):
        """
        Keep the current default, narrow single renames on both pages, then
        reject duplicate names, a multi-edit, removal and a new module.
        """
        files = independent()
        self.start(files)
        self.step({'f0.ts': 'export function renamed() {}'}, 100, mode=None)
        self.step({'f0.ts': files['f0.ts']}, 100, mode='true')
        self.step({'f0.ts': 'export function renamed() {}'}, 1)
        self.step({'f99.ts': 'export function latest() {}'}, 1)
        self.step({'f0.ts': 'function renamed() {}'}, 1)
        self.step({'f0.ts': 'export function latest() {}'}, 100)
        self.step({'f0.ts': 'export function next() {}'}, 100)
        self.step({'f99.ts': files['f99.ts'], 'f0.ts': files['f0.ts']}, 100)
        self.step({'f0.ts': None}, 99)
        self.step({'f0.ts': files['f0.ts']}, 100)

    def test_replay(self):
        """
        Repeat and undo a rename while two clients read the original snapshot.
        An interrupted input stream must leave the base intact and unpublished.
        """
        files = independent()
        self.start(files)
        base = self.current
        before = run(CLI, 'export', base)
        change = {'f0.ts': 'export function renamed() {}'}
        partial = self.root / 'cancelled'
        data = b''.join(frames(change))
        env = {**os.environ, FLAG: '1'}
        broken = subprocess.run([CLI, 'update', base, partial], input=data[:-4], env=env,
                                capture_output=True, timeout=30)
        self.assertEqual(broken.returncode, 1)
        self.assertFalse(partial.exists())
        with ThreadPoolExecutor(max_workers=2) as pool:
            readers = [pool.submit(run, CLI, 'export', base) for _ in range(2)]
            self.step(change, 1)
            for reader in readers:
                self.assertEqual(reader.result(), before)
        self.step(change, 0)
        self.step({'f0.ts': files['f0.ts']}, 1)
        self.assertEqual(run(CLI, 'export', self.current), before)
        self.assertEqual(run(CLI, 'export', base), before)

    def test_other_languages(self):
        """
        Retain all-family invalidation for Java and C++ declaration changes.
        """
        for suffix, template in [('java', 'class V%s { int use() { return 0; } }'),
                                 ('cpp', 'int value%s() { return 0; }')]:
            with self.subTest(language=suffix):
                self.start({f'f{i}.{suffix}': template % i for i in range(8)})
                self.step({f'f0.{suffix}': template % 10}, 8)

    def test_consumers(self):
        """
        Exercise non-empty duplicate witnesses, unresolved imports, a forwarding
        cycle, a conflicting declaration and removal with a surviving consumer.
        """
        api = 'export function target() { return 1; }'
        app = "import {target} from './api'; export function user(){target(); target(); missing();}"
        self.start({'api.ts': api, 'app.ts': app, 'idle.ts': 'export function idle() {}'})
        gone = self.step({'api.ts': 'function hidden() {}'}, 3)
        self.assertGreaterEqual(gone['metadata']['unresolved'], 3)
        route = ('app.ts:1:47', 'api.ts:1:17')
        found = self.step({'api.ts': api}, 3, route=route)
        self.assertEqual(found['path'][0]['column'], 54)
        self.step({'api.ts': api + api}, 3)
        self.step({'api.ts': "export {target} from './idle';"}, 3)
        self.step({'idle.ts': "export {target} from './api';"}, 3)
        self.step({'idle.ts': api}, 3)
        self.step({'idle.ts': None}, 2)

    def test_incomplete_proof(self):
        """
        Include a previously silent object access and an old unresolved name.
        A JavaScript sibling or a non-segmented cache also requires full replay.
        """
        for path, contents, flags in [
            ('b.ts', 'export function read(x: T) { return x.hidden; }', FLAGS),
            ('b.ts', 'export function read() { missing(); }', FLAGS),
            ('b.ts', 'export function broken() {', FLAGS),
            ('b.ts', 'export class T { read() {} }', FLAGS),
            ('b.ts', "export {external} from './missing';", FLAGS),
            ('b.js', 'export function plain() {}', FLAGS),
            ('b.ts', 'export function plain() {}', FLAGS[:-1]),
        ]:
            with self.subTest(path=path, source=contents, flags=flags):
                self.start({'a.ts': 'export function old() {}', path: contents}, flags)
                self.step({'a.ts': 'export function next() {}'}, 2)


if __name__ == '__main__':
    CLI = Path(sys.argv.pop(1))
    unittest.main()
