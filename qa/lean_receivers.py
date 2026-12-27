"""Check typed Lean dot notation and conservative fallbacks on segmented updates."""
import sys
import unittest

import stream


CORE = """structure Iff (a b : Prop) : Prop where
  intro ::
  mp : a → b
  mpr : b → a
theorem Iff.symm (h : a ↔ b) : b ↔ a := sorry
structure And (a b : Prop) : Prop where
  left : a
  right : b"""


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
        return graph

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
        core = CORE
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

    def test_logical_projections(self):
        """Keep outer connectives distinct from binders, subexpressions and arrows."""
        defs = """import Core
theorem Complex.Gammaℝ_eq_zero_iff {s : ℂ} : f s = 0 ↔ ∃ n : ℕ, s = -(2 * n) := sorry
theorem Finset.prod_eq_zero_iff : ∏ x ∈ s, f x = 0 ↔ ∃ a ∈ s, f a = 0 := sorry
theorem mem_cons : a ∈ b :: l ↔ a = b ∨ a ∈ l := sorry
theorem abs_pos : 1 < |a| ↔ a ≠ 1 := sorry
theorem ascii : (P <-> Q) := sorry
theorem both : ((P ∧ Q)) := sorry
theorem pair : (P ↔ Q) ∧ R := sorry
theorem disjunction : P ∧ Q ∨ R := sorry
theorem nested : ∃ n, F n ↔ R := sorry
theorem underArrow : (P ↔ Q) → R := sorry
theorem rhs : P ↔ Q → R := sorry
theorem optional (x : Nat := 1) : P ↔ Q := sorry"""
        use = """import Lib
def gamma := Complex.Gammaℝ_eq_zero_iff.mp
def product := Finset.prod_eq_zero_iff.mp
def retained := mem_cons.mp abs_pos.mpr
def reverse := ascii.mpr
def flip := ascii.symm
def project := both.left
def second := pair.right
def reject := pair.mp disjunction.left nested.mpr underArrow.mp rhs.mp optional.mp"""
        expected = [("gamma", "Complex.Gammaℝ_eq_zero_iff"), ("gamma", "mp"),
                    ("product", "Finset.prod_eq_zero_iff"), ("product", "mp"),
                    ("retained", "mem_cons"), ("retained", "mp"),
                    ("retained", "abs_pos"), ("retained", "mpr"),
                    ("reverse", "ascii"), ("reverse", "mpr"), ("flip", "ascii"), ("flip", "Iff.symm"),
                    ("project", "both"), ("project", "left"), ("second", "pair"), ("second", "right")]
        self.check({"Lib.lean": defs, "Core.lean": CORE, "Use.lean": use}, expected)
        self.check({"Core.lean": CORE.replace("h : a ↔ b", "h : Other")}, [p for p in expected if p[0] != "flip"])

    def test_additive_provenance(self):
        """Resolve the actual generated value and field without inventing a translated type."""
        defs = """import Core
@[to_additive]
theorem div_ne_one : a / b ≠ 1 ↔ a ≠ b := sorry
@[to_additive (attr := simp)]
theorem div_eq_self : a / b = a ↔ b = 1 := sorry
@[to_additive chosen]
theorem div_special : P ↔ Q := sorry
@[to_additive] theorem div_arrow : P → Q ↔ R := sorry
@[to_additive] theorem div_takes (x : Nat) : P ↔ Q := sorry"""
        use = """import Lib
import Other
def factor := sub_ne_zero.mpr
def mirror := sub_eq_self.mp
def renamed := chosen.mp
def reject := sub_special.mp sub_arrow.mp sub_takes.mpr
def hidden (sub_eq_self : Nat) := sub_eq_self.mp"""
        matches = [("factor", "sub_ne_zero"), ("factor", "mpr"),
                   ("mirror", "sub_eq_self"), ("mirror", "mp"), ("renamed", "chosen"), ("renamed", "mp")]
        graph = self.check({"Lib.lean": defs, "Use.lean": use, "Core.lean": CORE}, matches)
        names = {node["id"]: node["name"] for node in graph["nodes"]}
        origins = [(names[e["source"]], names[e["target"]]) for e in graph["links"]
                   if e["relation"] == "generated_from"]
        self.assertIn(("sub_ne_zero", "div_ne_one"), origins)
        self.assertIn(("sub_eq_self", "div_eq_self"), origins)
        self.check({"Other.lean": "def sub_eq_self := 0"}, matches[:2] + matches[4:])
        self.check({"Other.lean": "def sub_eq_self.mp := 0"}, matches[:2] + [("mirror", "sub_eq_self.mp")] + matches[4:])
        self.check({"Other.lean": None, "Core.lean": None}, [])
        self.check({"Core.lean": CORE, "Lib.lean": defs.replace("div_ne_one :", "div_ne_one (x : Nat) :")}, matches[2:])
        self.check({"Lib.lean": defs}, matches)

    def test_parenthesized_receiver(self):
        """Keep the head site once and resolve only fully applied, visible receivers."""
        defs = """import Core
theorem plain : P ↔ Q := sorry
theorem atPoint {x : Nat} (p q : Prop) : p ↔ q := sorry"""
        use = """import Lib
import Other
def wrapped := (plain).mpr
def exactArgs := (atPoint True (A ∨ B)).mp
def tooFew := (atPoint True).mp
def tooMany := (atPoint True True True).mp
def named := (atPoint (p := True) (q := False)).mp
def op := (atPoint True ∨ B).mp
def localHead (atPoint : Nat) := (atPoint True True).mp
def notAProjection := plain .mp"""
        plain = [("wrapped", "plain"), ("wrapped", "mpr"), ("notAProjection", "plain")]
        calls = [(owner, "atPoint") for owner in ("exactArgs", "tooFew", "tooMany", "named", "op")]
        graph = self.check({"Lib.lean": defs, "Core.lean": CORE, "Use.lean": use}, plain + calls + [("exactArgs", "mp")])
        sites = [(e["line"], e["column"], e["name"]) for e in graph["links"]
                 if e["relation"] == "uses" and e["name"].startswith(".")]
        self.assertCountEqual(sites, [(3, 23, ".mpr"), (4, 40, ".mp")])
        self.check({"Other.lean": "theorem atPoint (a b : Prop) : a ↔ b := sorry"}, plain)
        self.check({"Other.lean": None, "Lib.lean": defs.replace("(p q :", "(p :")}, plain + calls + [("tooFew", "mp")])

    def test_locally_typed_proofs(self):
        """Bind explicit propositions in parameters, block locals and section variables."""
        use = """import Core
import Other
variable (h : P ↔ Q)
def fromSection := h.mp
def forward (x : P ↔ Q) := x.mp
def reverse (x : (P ↔ Q)) := (x).mpr
def ascription (x : α) := (x : P ↔ Q).mp
def ascribedOther (x : P ↔ Q) := (x : Box).mp
def pair (x : P ∧ Q) := x.left
def existsPair (x : P ∧ ∃ n : Nat, n = n) := x.left
def universalPair (x : P ∧ ∀ n : Nat, n = n) := x.right
def nestedOr (x : P ∨ Q ∧ ∃ n : Nat, n = n) := x.left
def rightIff (x : P ↔ Q ∧ ∃ n : Nat, n = n) := x.mp
def fromLet := let x : P ↔ Q := sorry; x.symm
theorem fromHave : Q := by
  have x : P ↔ Q := sorry
  exact x.mp sorry
def shadow (h : Nat) := h.mp
def shadowUnknown := let h := sorry; (h).mp
def unknown := (fun h => h.mpr)
def underBinder (h : ∀ p, p ↔ p) := h.mp
def nested (h : (P ↔ Q) ∧ R) := h.mp
def fn (h : P → Q ↔ R) := h.mp
def other (h : Box) := h.mp"""
        expected = [("fromSection", "mp"), ("forward", "mp"), ("reverse", "mpr"),
                    ("ascription", "mp"),
                    ("pair", "left"), ("existsPair", "left"), ("universalPair", "right"),
                    ("rightIff", "mp"), ("fromLet", "Iff.symm"), ("fromHave", "mp")]
        self.check({"Core.lean": CORE, "Use.lean": use}, expected)
        self.check({"Other.lean": "def Iff.mp (h : Nat) := h"}, [p for p in expected if p[1] != "mp"])
        self.check({"Other.lean": None, "Core.lean": None}, [])

    def test_no_import(self):
        """Standalone files use only earlier local declarations, even on replay."""
        use = """structure Box where
  val : Nat
def box : Box := sorry
def first := box.showValue
def Box.showValue (x : Box) := x.val
def second := box.showValue
def absent := box.noSuch"""
        # The explicit local x : Box also resolves the field access x.val.
        self.check({"Use.lean": use}, [("box", "Box"), ("Box.showValue", "Box"),
                                       ("Box.showValue", "val"),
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
