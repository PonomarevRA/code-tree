"""Check equivalent encodings across source providers without invoking a compiler."""
from pathlib import Path
import sys
import tempfile
import unittest

import coverage_i7
import language_samples
import rattle
import proof_languages
from design import Binary
from stream import frames, invoke


def encoded(files, order, bits=16):
    """Preserve the binary Blender control and use a signature on every text file."""
    prefix = b'\xff\xfe' if order == 'le' else b'\xfe\xff'
    if bits == 32:
        prefix = prefix + bytes(2) if order == 'le' else bytes(2) + prefix
    return {path: Binary(prefix + text.encode(f'utf-{bits}-' + order)) if isinstance(text, str) else text
            for path, text in files.items()}


def inputs():
    """Include reader families introduced after the original compiler replay."""
    yield from coverage_i7.groups()
    for name in ('LATEX', 'ANT', 'ANTLR', 'BISON'):
        yield name, getattr(language_samples, name), ['--semantic']
    yield 'contracts', {
        'token.sol': 'contract Token { event Paid(); function pay() public { emit Paid(); } }',
        'token.vy': 'def read() -> uint256:\n    return 1\n@external\ndef run():\n    self.read()\n',
        'token.move': 'module demo::token { fun price(): u64 { 1 } public fun buy() { price(); } }',
    }, ['--semantic']
    yield 'proofs', rattle.SOURCES, ['--semantic']
    yield 'proof-languages', proof_languages.FILES, ['--semantic']
    yield 'documents', {
        'a.typ': '= Topic <topic>\n@topic',
        'a.adoc': '= Title\n\n[[item]]\n== Item\n\n<<item>>',
        'a.rst': 'Title\n=====\n\nSee Title_\n',
        'a.org': '* Topic\n[[*Topic]]',
    }, ['--semantic']
    yield 'queries', {
        'convert.xsl': '<xsl:stylesheet xmlns:xsl="http://www.w3.org/1999/XSL/Transform">'
                       '<xsl:template match="row[@id]"/></xsl:stylesheet>',
        'report.xq': 'declare function local:answer() { 1 }; local:answer()',
        'data.xpath': '/book/chapter[@id]',
        'Host.cs': 'class Host<T> { void Run() { if (active) obj.SelectToken("$.items[0].id"); } }',
    }, ['--semantic', '--structure']
    yield 'grammars', {
        'scan.l': 'DIGIT [0-9]\n%%\n{DIGIT} return INT;\n%%',
        'a.peg': 'Start <- Atom\nAtom <- "x"',
        'a.lark': 'start: atom\natom: "x"',
        'a.ebnf': 'Start = Atom .\nAtom = "x" .',
        'match.regex': r'(?<word>abc)\k<word>',
    }, ['--semantic']


def compare_files(test, cold, edited):
    """Compare every artifact, including optional indexes and documentation."""
    test.assertEqual(sorted(p.name for p in cold.iterdir()), sorted(p.name for p in edited.iterdir()))
    for path in cold.iterdir():
        test.assertTrue(path.read_bytes() == (edited / path.name).read_bytes(), path.name)


class InvalidSource(unittest.TestCase):
    def test_invalid(self):
        """Reject missing pairs, NUL and truncated units without changing the pinned root."""
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / 'test.cta'
            invoke(CLI, 'stream', path, '--archive', '--incremental',
                   data=b''.join(frames({'x.py': 'def f(): pass'})))
            initial = path.read_bytes()
            for bad in (b'\xff\xfeX', b'\xfe\xff\xd8\x00', b'\xff\xfe\x00\xdc',
                        b'\xfe\xff\xd8\x00\x00X', b'\xff\xfe\0\0\0\0\0\0',
                        b'\xff\xfe\0\0\0\xd8\0\0', b'\0\0\xfe\xff\0\x11\0\0',
                        b'\0\0\xfe\xff\0\0X', b'\0a\0b'):
                invoke(CLI, 'archive-update', path, data=b''.join(frames({'x.py': Binary(bad)})), fail=True)
                self.assertEqual(initial, path.read_bytes())


class Encoding(unittest.TestCase):
    def encode(self, files, order):
        """Generate the UTF-16 control for the shared compatibility tests."""
        return encoded(files, order)

    def test_parity(self):
        """Change byte order, then compare a real text edit to a fresh directory import."""
        for name, files, flags in inputs():
            with self.subTest(group=name), tempfile.TemporaryDirectory() as work:
                root = Path(work)
                flags = [*flags, '--incremental', '--segmented', '--docs']
                original = coverage_i7.variants(files, '\r\n')
                base = root / 'utf8'
                graph = coverage_i7.build(CLI, base, original, flags)
                self.assertTrue(graph['links'])
                self.assertFalse(any(v['errors'] for v in graph['metadata']['providers'].values()))
                for order in ('le', 'be'):
                    wide = self.encode(original, order)
                    snap = root / order
                    self.assertEqual(graph, coverage_i7.build(CLI, snap, wide, flags))
                    compare_files(self, base, snap)
                    changed = self.encode(files, order)
                    update, fresh = root / (order + '-edit'), root / (order + '-cold')
                    result = coverage_i7.build(CLI, update, changed, flags, previous=snap)
                    cold = coverage_i7.build(CLI, fresh, files, flags, directory=True)
                    self.assertEqual(result, cold)
                    compare_files(self, fresh, update)

    def test_unicode(self):
        """Supplementary characters occupy two UTF-16 columns under either byte order."""
        files = {'a.cpp': 'void leaf(){}\nvoid run(){/* Привет 中文 😀 */ leaf();}'}
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            graph = coverage_i7.build(CLI, root / 'base', files, [])
            self.assertEqual(len(graph['links']), 1)
            line = files['a.cpp'].splitlines()[1]
            column = len(line[:line.index('leaf')].encode('utf-16-le')) // 2 + 1
            self.assertEqual(graph['links'][0]['column'], column)
            for order in ('be', 'le'):
                wide = self.encode(files, order)
                self.assertEqual(graph, coverage_i7.build(CLI, root / order, wide, [], directory=True))

    def test_discovery(self):
        """Do not infer a binary asset. Wide shell templates still require a shebang."""
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            source = root / 'src'
            source.mkdir()
            files = {'f.xyz': 'fn run(){leaf();}\nfn leaf(){}',
                     'test.in': '#!/bin/sh\nrun(){ leaf; }\nleaf(){ :; }\nrun\n'}
            for key, body in self.encode(files, 'be').items():
                (source / key).write_bytes(body)
            (source / 'bad.zzq').write_bytes(b'\xff\xfe\x00\xdc')
            (source / 'doc.in').write_bytes(b'\xff\xfe' + 'not shell'.encode('utf-16-le'))
            flags = ['--infer', '--index']
            invoke(CLI, 'build', source, root / 'wide', *flags)
            expected = coverage_i7.build(CLI, root / 'utf8', files, ['--infer'])
            self.assertEqual(expected, invoke(CLI, 'export', root / 'wide'))


class UTF32(Encoding):
    def encode(self, files, order):
        """Exercise both signed UTF-32 encodings with the same checks."""
        return encoded(files, order, 32)


if __name__ == '__main__':
    CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
