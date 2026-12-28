"""Validate aliased CTARC002 frames and measure repeated no-op packs."""
import argparse
import json
from pathlib import Path
import random
from statistics import median
import struct
import tempfile
import unittest

from stream import frames, invoke


def snapshot(folder, binary):
    """
    Use an unindexed graph so standalone documentation can carry opaque test data.
    """
    base = folder / 'snapshot'
    invoke(binary, 'stream', base,
           data=b''.join(frames({'a.py': 'def run(): return 1'})))
    return base


def checksum(data):
    """Compute CTARC002 FNV-1a checksums for independently modified manifests."""
    h = 14695981039346656037
    for byte in data:
        h = ((h ^ byte) * 1099511628211) & 0xffffffffffffffff
    return h


def aliases(archive, second):
    """Append two references to one raw block and rebuild an inline root."""
    raw = archive.read_bytes()
    magic, generation, offset, size, _, pages, _, _ = struct.unpack_from('<8s7Q', raw)
    if generation != 1 or pages or size > 4040:
        raise ValueError('expected a small generation-one manifest')
    block = b'x' * 4096
    first = (checksum(block), len(block), len(block), 0)
    table = raw[offset:offset + size] + struct.pack('<II', 4, 2)
    for fields in (first, second):
        table += struct.pack('<QQHHI', offset, *fields)
    header = struct.pack('<8s6Q', magic, generation, offset + len(block), len(table),
                         checksum(table), 0, 0)
    return header + struct.pack('<Q', checksum(header)) + raw[64:offset] + block + table


class DuplicateFrames(unittest.TestCase):
    def setUp(self):
        """Use private storage for each independent frame test."""
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.folder = Path(work.name)
        self.base = snapshot(self.folder, CLI)
        self.archive = self.folder / 'data.cta'

    def test_repeats(self):
        """Switch between compressed runs and new raw writes, then repack the result."""
        path = self.base / 'docs.ndjson'
        repeated = b'x' * (32 * 16384)
        path.write_bytes(repeated)
        original = invoke(CLI, 'pack', self.base, self.archive)
        self.assertGreaterEqual(original['reused'], 31)
        random_block = random.Random(42).randbytes(16384)
        path.write_bytes(repeated + random_block + b'y' * 65536 + repeated)
        changed = invoke(CLI, 'pack', self.base, self.archive)
        self.assertGreater(changed['reused'], original['reused'])
        before = self.archive.read_bytes()
        same = invoke(CLI, 'pack', self.base, self.archive)
        self.assertEqual(same['written'], 0)
        self.assertEqual(same['chunks'], same['reused'])
        self.assertEqual(before, self.archive.read_bytes())
        restored = self.folder / 'restored'
        invoke(CLI, 'unpack', self.archive, restored)
        self.assertEqual((restored / path.name).read_bytes(), path.read_bytes())

    def test_conflicting_descriptors(self):
        """A matching offset alone does not prove equality, even for valid prefixes."""
        invoke(CLI, 'pack', self.base, self.archive)
        h = checksum(b'x' * 4096)
        good = self.folder / 'valid.cta'
        good.write_bytes(aliases(self.archive, (h, 4096, 4096, 0)))
        invoke(CLI, 'archive-verify', good)
        invoke(CLI, 'pack', self.base, good)
        for fields in [(h ^ 1, 4096, 4096, 0), (h, 4097, 4096, 0),
                       (h, 4096, 4095, 0), (h, 4096, 4096, 1),
                       (checksum(b'x' * 2048), 2048, 2048, 0)]:
            with self.subTest(fields=fields):
                bad = self.folder / 'damaged.cta'
                before = aliases(self.archive, fields)
                bad.write_bytes(before)
                invoke(CLI, 'pack', self.base, bad, fail=True)
                self.assertEqual(bad.read_bytes(), before)


def benchmark(before, after):
    """Rotate two binaries over the same 32 MiB payload after one warmup pair."""
    from edit_bench import digest, native
    result = {'before': digest(before), 'after': digest(after)}
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        base = snapshot(root, before)
        rng = random.Random(69)
        for mode in ('repeated', 'random', 'unique'):
            archive = root / (mode + '.cta')
            with (base / 'docs.ndjson').open('wb') as file:
                for n in range(2048):
                    if mode == 'repeated':
                        file.write(b'x' * 16384)
                    elif mode == 'random':
                        file.write(rng.randbytes(16384))
                    else:
                        file.write(f'{n:04}'.encode() + b'x' * 16380)
            initial = invoke(before, 'pack', base, archive)
            samples = [[], []]
            for i in range(8):
                for index in (i % 2, 1 - i % 2):
                    sample = native((before, after)[index], ['pack', base, archive], Path('/dev/null'))
                    stats = sample.pop('result')
                    if stats['written'] or stats['reused'] != initial['chunks']:
                        raise ValueError('no-op pack modified the archive')
                    if i:
                        samples[index].append(sample)
            result[mode] = {'initial': initial, 'samples': samples}
            for metric in ('wallNs', 'peakBytes'):
                result[mode][metric] = [median(s[metric] for s in run) for run in samples]
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('--benchmark', type=Path, metavar='BASELINE')
    args = parser.parse_args()
    CLI = args.binary
    if args.benchmark:
        print(json.dumps(benchmark(args.benchmark, CLI), indent=2))
    else:
        unittest.main(argv=['dedup_pages.py'])
