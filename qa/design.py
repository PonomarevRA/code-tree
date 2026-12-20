"""Check local design relationships, malformed inputs and byte-exact updates."""
from struct import pack
import sys
import unittest
import embedded
import kernel


class Binary(bytes):
    """Preserve embedded zeros through the existing UTF-8 test frame writer."""

    def encode(self):
        return self


def blend(modern=True, name=b'Gear', mesh=200):
    """Create a small SDNA layout with intentionally different ID offsets."""
    def block(tag, payload, index=0, old=0):
        """Emit either Blender 5 or the legacy little-endian 64-bit header."""
        if modern:
            header = pack('<4sIQQQ', tag, index, old, len(payload), 1)
        else:
            header = pack('<4sIQII', tag, len(payload), old, index, 1)
        return header + payload

    def table(tag, entries):
        """Pad the null-terminated DNA string table to a four-byte boundary."""
        data = tag + pack('<I', len(entries)) + b''.join(x + b'\0' for x in entries)
        return data + b'\0' * (-len(data) % 4)

    dna = b'SDNA' + table(b'NAME', [b'*next', b'name[24]', b'id', b'*data'])
    dna += table(b'TYPE', [b'char', b'ID', b'Mesh', b'Object'])
    dna += b'TLEN' + pack('<4H', 1, 32, 32, 40)
    dna += b'STRC' + pack('<I', 3)
    dna += pack('<6H', 1, 2, 1, 0, 0, 1)
    dna += pack('<4H', 2, 1, 1, 2)
    dna += pack('<6H', 3, 2, 1, 2, 1, 3)
    data = b'BLENDER17-01v0501' if modern else b'BLENDER-v403'
    data += block(b'OB', pack('<Q24sQ', 0, b'OB' + name, mesh), 2, 100)
    data += block(b'DATA', b'PRIVATE_MARKER\0')
    data += block(b'ME', pack('<Q24s', 0, b'MEWheel'), 1, 200)
    return Binary(data + block(b'DNA1', dna) + block(b'ENDB', b''))


class Design(unittest.TestCase):
    """Run provider tests against public stream, query and verifier interfaces."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    graph = embedded.Embedded.graph

    def test_pcb(self):
        """A pad acquires its component even when properties come after pads."""
        pcb = '''(kicad_pcb
 (net 1 "LED_BUILTIN")
 (footprint "Package:MCU"
   (pad "A1" smd rect (net 1 "LED_BUILTIN"))
   (pad "A2" smd rect (net 0 ""))
   (pad "A3" smd rect (net "12"))
   (property "Value" "PRIVATE_MARKER")
   (property "Reference" "U1"))
 (footprint "Device:R" (fp_text reference "R1") (pad "1" smd rect (net "GND"))))'''
        self.start({'board.kicad_pcb': pcb})
        graph = self.graph()
        self.assertIn(('U1', 'has_pad', 'U1.A1'), graph)
        self.assertIn(('U1.A1', 'connects', 'LED_BUILTIN'), graph)
        self.assertIn(('R1.1', 'connects', 'GND'), graph)
        self.assertIn(('U1.A3', 'connects', '12'), graph)
        self.assertEqual(sum(e[1] == 'connects' for e in graph), 3)
        self.edit({'board.kicad_pcb': pcb.replace('LED_BUILTIN', 'SDA')})
        self.assertIn(('U1.A1', 'connects', 'SDA'), self.graph())

    def test_schematic(self):
        """Reject library templates and user text as evidence for instances."""
        source = '''(kicad_sch
 (lib_symbols (symbol "PRIVATE_MARKER" (property "Reference" "PRIVATE_MARKER")))
 (symbol (lib_id "Device:R") (property "Reference" "R1"))
 (global_label "SDA" (at 40 20 0))
 (label "SDA") (hierarchical_label "SCL"))'''
        self.start({'board.kicad_sch': source}, '--semantic')
        self.assertIn(('R1', 'references', 'Device:R'), self.graph())
        nets = [n['name'] for n in self.nodes.values() if n['kind'] == 'net']
        self.assertCountEqual(nets, ['SCL', 'SDA'])
        self.edit({'board.kicad_sch': source[:-1]})
        self.assertFalse(self.graph())

    def test_step(self):
        """Resolve only DATA references even with comments and doubled quotes."""
        data = """ISO-10303-21;
HEADER; FILE_NAME('PRIVATE_MARKER'); ENDSEC;
DATA;
#1=VERTEX_POINT('it''s #3',#2);
#2=CARTESIAN_POINT('',(1.,2.,3.)); /* #40 = PRIVATE_MARKER(); */
#3=PRODUCT('', '', '', (#99));
ENDSEC;
END-ISO-10303-21;
"""
        self.start({'bracket.STEP': data}, '--semantic')
        self.assertEqual(self.graph(), [('#1 VERTEX_POINT','references','#2 CARTESIAN_POINT')])
        self.edit({'bracket.STEP': data.replace(',#2', ',#3')})
        self.assertEqual(self.graph(), [('#1 VERTEX_POINT','references','#3 PRODUCT')])

    def test_openscad(self):
        """Bind forward references, shape instances and function expressions."""
        source = '''// module PRIVATE_MARKER() {}
mount();
module mount() { bracket(); cube(side()); echo("PRIVATE_MARKER"); }
module bracket() { #sphere(3); }
function side() = 2;'''
        self.start({'holder.scad': source})
        graph = self.graph()
        self.assertIn(('geometry', 'instantiates', 'mount'), graph)
        self.assertIn(('mount', 'instantiates', 'bracket'), graph)
        self.assertIn(('mount', 'uses', 'side'), graph)
        self.assertIn(('bracket', 'instantiates', 'sphere'), graph)
        self.edit({'holder.scad': source + '\nmodule bracket() {}'})
        self.assertNotIn(('mount', 'instantiates', 'bracket'), self.graph())

    def test_blender(self):
        """Infer links from structure offsets and update the saved address only."""
        self.start({'scene.blend': blend()}, '--semantic', '--docs')
        self.assertEqual(self.graph(), [('Gear', 'uses', 'Wheel')])
        self.edit({'scene.blend': blend(mesh=300)})
        self.assertFalse(self.graph())
        self.edit({'scene.blend': blend(modern=False, name='Колесо'.encode())})
        self.assertEqual(self.graph(), [('Колесо', 'uses', 'Wheel')])

    def test_invalid(self):
        """Reject corrupted DNA, huge lengths, invalid names and incomplete text."""
        raw = blend()
        files = {'cut.blend': Binary(raw[:-2]), 'bad.blend': blend(name=b'\xff'),
                 'size.blend': Binary(raw[:33] + bytes([255])*8 + raw[41:]),
                 'compressed.blend': Binary(b'\x28\xb5\x2f\xfd'),
                 'type.blend': Binary(raw.replace(b'TLEN', b'FAIL')),
                 'bad.kicad_sch': '(kicad_sch (label "PRIVATE_MARKER")' + '(a '*300,
                 'bad.scad': 'module PRIVATE_MARKER() {',
                 'bad.stp': 'DATA; #1=PRIVATE_MARKER(); /*'}
        self.start(files)
        self.assertFalse(self.graph())
        self.assertFalse(self.nodes)


if __name__ == '__main__':
    kernel.CLI = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
