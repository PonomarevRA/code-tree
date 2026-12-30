"""Perl lexical boundaries in a native, source-free snapshot."""
from pathlib import Path
import sys
import tempfile
import unittest

import scripts


class PerlLiterals(unittest.TestCase):
    """Check real declarations, call coordinates and atomic lexical failures."""

    def scan(self, source):
        """Stream one file without executing Perl or resolving any interpolation."""
        with tempfile.TemporaryDirectory() as folder:
            return scripts.scan(Path(folder)/'index', {'t.pl': source})

    def test_matches(self):
        """Escapes, nested delimiters and modifiers must not expose false calls."""
        source = r'''sub leaf { 1 }
sub run {
    my $r = qr/leaf() \/ [)] # BODY_MARKER/s;
    $x =~ /leaf\(\) [}]/ && m{['"] leaf()}m;
    $x !~ /leaf()/;
    $x =~ s{leaf()}{leaf() [}g;
    s/leaf\(\)/leaf() ]/g;
    my @a = (q{leaf() {nested} ]}, qq|leaf() [|, qw!leaf() [!);
    my $u = q(😀); leaf();
}
'''
        graph, meta = self.scan(source.replace('\n', '\r\n'))
        self.assertEqual(meta['providers']['native-perl']['errors'], 0)
        self.assertEqual([n['name'] for n in graph['nodes']], ['leaf', 'run'])
        self.assertEqual([(e['line'], e['column']) for e in graph['links']], [(9, 20)])

    def test_heredocs(self):
        """Multiple bodies begin after the entire expression on the header line."""
        source = '''sub leaf { 1 }
sub run {
  print(<<'ONE', leaf(), <<~"TWO");
leaf() { " BODY_MARKER
ONEX
ONE
  sub fake { leaf() }
  TWO
  leaf();
}
sub after { leaf() }
'''
        graph, _ = self.scan(source.replace('\n', '\r\n'))
        self.assertEqual([n['line'] for n in graph['nodes']], [1, 2, 11])
        self.assertEqual([e['line'] for e in graph['links']], [3, 9, 11])

    def test_values(self):
        """Division, shifts, file tests and punctuation variables leave calls visible."""
        source = '''sub leaf { 1 }
sub run {
  my $q = $x / leaf() / 2;
  my $s = 42 / leaf();
  my $m = $#list / leaf();
  my $v = $] / leaf();
  local $" = leaf(); # " leaf()
  my $n = (1 << 4) / leaf();
  my $f = -s $file || leaf();
  my $d = $x // leaf();
  my $e = $#q / leaf();
  my $f = 1<<BITS; leaf();
  my $g = $n<<leaf();
}
'''
        graph, _ = self.scan(source)
        self.assertEqual([e['line'] for e in graph['links']], list(range(3, 14)))

    def test_scalar_operands(self):
        """Punctuation scalars and closed hash lookups are left operands."""
        for expr in ['$! / leaf()', '$+ / leaf()', '$& / leaf()', '$? / leaf()',
                     '$h{a}<<leaf()', '$h->{a}<<leaf()', '$h->{a}{b}<<leaf()']:
            with self.subTest(expr=expr):
                source = 'sub leaf {1}\nsub run {\n my $x = ' + expr + ';\n leaf();\n}\n'
                graph, meta = self.scan(source)
                self.assertEqual(meta['providers']['native-perl']['errors'], 0)
                self.assertEqual([n['name'] for n in graph['nodes']], ['leaf', 'run'])
                self.assertEqual([e['line'] for e in graph['links']], [3, 4])

    def test_braced_handle(self):
        """An explicit print handle can precede a heredoc."""
        graph, _ = self.scan('sub leaf {1}\nsub run { print {$fh} <<END;\nleaf() [\nEND\nleaf(); }')
        self.assertEqual([e['line'] for e in graph['links']], [5])

    def test_malformed(self):
        """Open literals and real unmatched delimiters still reject the whole file."""
        for tail in ['qr/a', '$x =~ /bad', 'q{a', 's/a/b', '<<END;\nENDING\n', '(1 / 2']:
            with self.subTest(tail=tail):
                graph, meta = self.scan('sub leaf { 1 }\nmy $v = ' + tail)
                self.assertEqual(meta['providers']['native-perl']['errors'], 1)
                self.assertEqual(graph['nodes'], [])


if __name__ == '__main__':
    scripts.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
