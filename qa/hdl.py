"""Native HDL hierarchy, named associations and incremental relinking."""
from collections import Counter
import hashlib
from pathlib import Path
import sys
import unittest

import embedded
import kernel


class Hdl(unittest.TestCase):
    """Use the same stream, byte equality and privacy checks as firmware."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit
    graph = embedded.Embedded.graph

    def test_hierarchy(self):
        """Resolve array instances and named ports across Verilog and SystemVerilog."""
        top = '''module top(input logic clk, data, output logic [3:0] q);
  wire [3:0] tmp, spare;
  Dff #(.WIDTH(4)) reg_a (.clk(clk), .D(data), .Q(tmp)),
                    reg_b [1:0] (.clk, .Q(q));
  always_ff @(posedge clk) q <= tmp;
endmodule'''
        cell = '''module Dff #(parameter WIDTH=1) (clk, D, Q);
 input clk;
 input wire [WIDTH-1:0] D;
 output reg [WIDTH-1:0] Q;
 always @(posedge clk) Q <= D;
endmodule'''
        self.start({'top.sv':top, 'design/Dff.v':cell})
        edges = self.graph()
        self.assertEqual(edges.count(('Dff','contains','Q')),1)
        for e in [('top','contains','reg_a'),('top','contains','spare'),
                  ('reg_a','instantiates','Dff'),('reg_b','instantiates','Dff'),
                  ('reg_a','uses','D'),('reg_b','uses','clk')]:
            self.assertIn(e,edges)
        self.assertIn(('top','writes','q'),edges)
        self.assertIn(('top','reads','tmp'),edges)
        self.assertIn(('Dff','reads','D'),edges)
        self.assertFalse(any(e[1]=='calls' for e in edges))
        self.assertEqual({n['provider'] for n in self.nodes.values()},
                         {'native-systemverilog','native-verilog'})
        self.assertEqual(len([n for n in self.nodes.values() if n['kind']=='hdl-port']),6)

    def test_retarget(self):
        """Switch a target and rebind on duplicate, deletion and restoration."""
        top = 'module T; A x(); endmodule'
        self.start({'top.svh':top,'A.vh':'module A;endmodule','B.SV':'module B;endmodule'},
                   '--semantic')
        self.assertIn(('x','instantiates','A'), self.graph())
        res = self.edit({'top.svh':top.replace('A x','B x')})
        self.assertTrue(res['selective'])
        self.assertIn(('x','instantiates','B'),self.graph())
        self.edit({'dup.v':'module B;endmodule'})
        self.assertNotIn(('x','instantiates','B'),self.graph())
        self.edit({'dup.v':None,'B.SV':'module b;endmodule'})
        self.assertNotIn(('x','instantiates','B'),self.graph())
        self.edit({'b.v':'module B;endmodule'})
        self.assertIn(('x','instantiates','B'),self.graph())

    def test_vhdl(self):
        """Match case-insensitively and preserve declared spelling in the output."""
        entity = '''ENTITY Pair IS
 generic (N : positive := 8);
 port (A, B : in std_logic_vector(N-1 downto 0);
       Q : out std_logic);
end ENTITY Pair;'''
        arch = '''architecture rtl of TOP is
  signal s1, s2 : std_logic;
begin
  First : entity work.PAIR(Behav)
    generic map(N=>1)
    port map(a=>s1, b=>s2, q=>open);
  Second : pair port map (A=>s1, B=>s2, Q=>open);
  Foreign : entity other.Pair port map (a => s1);
end rtl;'''
        self.start({'logic.vhd':arch,'cell.VHDL':entity,'top.vhd':'entity Top is end;',
                    'dup.v':'module Pair; endmodule'},'--semantic')
        edges = self.graph()
        self.assertIn(('rtl','implements','Top'),edges)
        self.assertIn(('rtl','contains','s2'),edges)
        self.assertIn(('rtl','contains','Foreign'),edges)
        self.assertNotIn(('Foreign','instantiates','Pair'),edges)
        for label in ('First','Second'):
            self.assertIn(('rtl','contains',label),edges)
            self.assertIn((label,'instantiates','Pair'),edges)
            for signal in ('A','B','Q'):
                self.assertIn((label,'uses',signal),edges)
        self.edit({'cell.VHDL':entity.replace('Q :','Y :')})
        self.assertNotIn(('First','uses','Q'),self.graph())
        self.edit({'cell.VHDL':None})
        self.assertNotIn(('First','instantiates','Pair'),self.graph())

    def test_net_sites(self):
        """Resolve separate entity ports and prefer a local architecture net."""
        self.start({'ports.vhd':'entity Cpu is port(Inp : in bit; Q : out bit); end;',
                    'cpu.vhd':'''architecture fast of CPU is
                      signal wire1 : bit;
                    begin
                      wire1 <= INP;
                      q <= wire1;
                    end;''',
                    'other.v':'module Other(input i,output o); assign o = i; endmodule'})
        edges = self.graph()
        for e in [('fast','writes','wire1'),('fast','reads','Inp'),('fast','writes','Q'),
                  ('fast','reads','wire1'),('Other','writes','o'),('Other','reads','i')]:
            self.assertIn(e,edges)
        self.edit({'ports.vhd':None})
        self.assertNotIn(('fast','reads','Inp'),self.graph())

    def test_imports_and_assertions(self):
        """Do not guess that concurrent assertions are module instantiations."""
        self.start({'top.sv':'''module cpu import arch::*; import instr::*;
           #(parameter N=8) (input logic clk);
          restrict property (clk);
          always @(posedge clk) begin
            if (clk) begin assert(clk); end
          end
          CpuCore #(.N(N)) core(.clk(clk));
        endmodule'''})
        self.assertIn(('cpu','contains','core'),self.graph())
        self.assertEqual([n['name'] for n in self.nodes.values()
                          if n['kind']=='hdl-instance'],['core'])

    def test_privacy_and_coordinates(self):
        """Exclude comments, directives, literals and malformed partial declarations."""
        self.start({'api.SVH':'''\x60define SECRET module PRIVATE_MARKER; endmodule
/*😀*/ interface Bus(input bit clk);
  string tag = "module PRIVATE_MARKER;";
endinterface
module Main;
  Bus bus(.clk(t));
  // PRIVATE_MARKER fake();
endmodule''',
                    'broken.sv':'module PRIVATE_MARKER; /*',
                    'broken.vhd':'entity PRIVATE_MARKER is port(x: in bit);',
                    'other.v':'module PRIVATE_MARKER\nfn main() {}',
                    'core.vhdl':'-- entity PRIVATE_MARKER is end;\nentity U is end U;'})
        self.assertIn(('bus','instantiates','Bus'),self.graph())
        bus = next(n for n in self.nodes.values() if n['name']=='Bus')
        self.assertEqual((bus['line'],bus['column']),(2,18))


# Public example blobs are opt-in and are never executed by the scanner.
EXAMPLES = {
    'picorv32.v':('cc45fa998f1857b06a856ea59b931f6c37e06b34',
                  ('axi_adapter','instantiates','picorv32_axi_adapter')),
    'ibex_top.sv':('de3ec945b275e40f38774fff14e186706489098d',
                   ('ibex_top','contains','u_ibex_core')),
    'neorv32_top.vhd':('4fef6c289129e918b491109c8dee5310fe266588',
                       ('neorv32_top_rtl','contains','core_complex_inst')),
}


def replay(folder):
    """Validate one known hierarchy edge, then compare a shifted snapshot to a cold build."""
    for name,(expected,edge) in EXAMPLES.items():
        raw = (folder/name).read_bytes()
        blob = hashlib.sha1(f'blob {len(raw)}\0'.encode()+raw).hexdigest()
        if blob!=expected:
            raise ValueError((name,blob,expected))
        case = Hdl()
        case.setUp()
        try:
            source = raw.decode()
            case.start({name:source})
            edges = case.graph()
            case.assertIn(edge,edges)
            instances = [n['name'] for n in case.nodes.values() if n['kind']=='hdl-instance']
            case.assertFalse({'assert','property'} & set(instances))
            case.edit({name:'\n'+source})
            print(name,len(instances),dict(Counter(reason for _,reason,_ in edges)))
        finally:
            case.doCleanups()


if __name__=='__main__':
    kernel.CLI = sys.argv[1]
    if len(sys.argv)==3:
        replay(Path(sys.argv[2]))
    unittest.main(argv=sys.argv[:1])
