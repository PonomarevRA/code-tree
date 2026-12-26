"""Check typed Lean dot notation and conservative fallbacks on segmented updates."""
import sys
import unittest

import stream


class Receivers(unittest.TestCase):
    """A fresh build with reversed files must agree with every update."""
    step = stream.Streaming.step

    def setUp(self):
        """Use the same source-free segmented index as the other Lean suites."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def check(self, changes, expected):
        """Check all uses originating in the consumer, including multiplicity."""
        self.step(changes)
        graph = stream.invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-lean"]["errors"], 0)
        nodes = {n["id"]: n for n in graph["nodes"]}
        uses = []
        for edge in graph["links"]:
            source, target = nodes[edge["source"]], nodes[edge["target"]]
            if edge["relation"] == "uses" and source["file"] == "Use.lean":
                uses.append((source["name"], target["name"]))
        self.assertCountEqual(uses, expected)

    def test_finset(self):
        """Require both signatures and resolve unqualified values via open."""
        defs = """structure Finset (α : Type) where
  size : Nat
namespace Finset
def univ [Fintype α] : Finset α := sorry
def image (f : α → β) (s : Finset α) : Finset β := sorry
def filter (s : Finset α) : Finset α := sorry
end Finset"""
        use = """import Lib
open Finset
def a := Finset.univ.filter
def b := univ.image
def c := Finset.univ.typo
def d (univ : Nat) := univ.image"""
        a = [("a", "univ"), ("a", "filter")]
        b = [("b", "univ"), ("b", "image")]
        self.check({"Lib.lean": defs, "Use.lean": use}, a + b)
        self.check({"Lib.lean": defs.replace("filter (s : Finset α)", "filter (s : Nat)")}, b)
        self.check({"Lib.lean": defs.replace("univ [", "univ (n : Nat) [")}, [])
        self.check({"Lib.lean": defs.replace(": Finset α := sorry", ": Finset α → Nat := sorry")}, [])
        self.check({"Lib.lean": defs}, a + b)
        self.check({"Lib.lean": None}, [])

    def test_exact(self):
        """An existing complete path wins, and ambiguity never selects a method."""
        defs = """structure Box
def one : Box := sorry
def Box.put (x : Box) := x"""
        use = "import Lib\nimport Other\nimport More\ndef use := one.put"
        both = [("use", "one"), ("use", "Box.put")]
        self.check({"Lib.lean": defs, "Use.lean": use, "Hidden.lean": "def one := 1"}, both)
        self.check({"Other.lean": "def one : Box := sorry"}, [])
        self.check({"Other.lean": "def Box.put (x : Box) := x"}, [])
        self.check({"Other.lean": "def one.put := 1"}, [("use", "one.put")])
        self.check({"More.lean": "def one.put := 2"}, [])
        self.check({"Other.lean": None, "More.lean": None}, both)
        self.check({"Lib.lean": defs.replace("def Box.put", "private def Box.put")}, [])

    def test_shadow(self):
        """Abstain on lexical type variables, hidden modules and competing types."""
        defs = "structure Box\ndef Box.put (x : Box) := x\n"
        use = "import Lib\ndef run := single.put"
        self.check({"Lib.lean": defs + "def single {Box : Type} : Box := sorry", "Use.lean": use}, [])
        self.check({"Lib.lean": defs + "variable {Box : Type}\ndef single : Box := sorry"}, [])
        self.check({"Lib.lean": defs + "namespace N\nstructure Box\nend N\ndef single : Box := sorry"}, [])
        self.check({"Lib.lean": defs.replace("structure Box", "") + "def single : Box := sorry",
                    "Hidden.lean": "structure Box"}, [])

    def test_equivalence(self):
        """Only an outer iff with real projections supplies mp and mpr targets."""
        core = """structure Iff (a b : Prop) : Prop where
  intro ::
  mp : a → b
  mpr : b → a"""
        defs = """import Core
theorem same {a b : Nat} : (a = b) ↔ b = a := sorry
theorem nested : True → True ↔ True := sorry
theorem dependent : ∀ p : Prop, p ↔ p := sorry
theorem arg (p : Prop) : p ↔ p := sorry
theorem inner : (True ↔ True) ∧ True := sorry"""
        use = """import Lib
def forward := same.mp
def back := same.mpr
def reject := nested.mp dependent.mp arg.mp inner.mp same.noSuch"""
        both = [("forward", "same"), ("forward", "mp"), ("back", "same"), ("back", "mpr")]
        self.check({"Lib.lean": defs, "Core.lean": core, "Use.lean": use}, both)
        self.check({"Core.lean": core.replace("mpr :", "omitted :")}, both[:2])
        self.check({"Core.lean": None}, [])
        self.check({"Core.lean": core}, both)

    def test_no_import(self):
        """Standalone files use only earlier local declarations, even on replay."""
        use = """structure Box where
  val : Nat
def box : Box := sorry
def first := box.showValue
def Box.showValue (x : Box) := x.val
def second := box.showValue
def absent := box.noSuch"""
        self.check({"Use.lean": use}, [("box", "Box"), ("Box.showValue", "Box"),
                                       ("second", "box"), ("second", "Box.showValue")])

    def test_lambda(self):
        """A function-valued argument does not change a written proposition head."""
        defs = """structure Continuous (f : X → Y) : Prop where
  ok : True
theorem constant : Continuous fun _ : X => y := sorry
theorem Continuous.comp {g : Y → Z} (hg : Continuous g) (hf : Continuous f) :
    Continuous (g ∘ f) := sorry"""
        self.check({"Lib.lean": defs, "Use.lean": "import Lib\ndef run := constant.comp"},
                   [("run", "constant"), ("run", "Continuous.comp")])
        self.check({"Lib.lean": defs.replace("Continuous fun _ : X => y", "Continuous f ∧ True")}, [])


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
