"""Lean dot notation on typed locals and explicit filter witnesses."""
import sys
import unittest

import stream


class LocalReceivers(unittest.TestCase):
    """Compare segmented updates byte-for-byte with a reversed fresh build."""
    step = stream.Streaming.step

    def setUp(self):
        """Use the native semantic provider with the standard incremental flags."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def check(self, changes, expected):
        """Verify each use at a dotted token, including target file and exact prefix."""
        self.step(changes)
        graph = stream.invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-lean"]["errors"], 0)
        nodes = {node["id"]: node for node in graph["nodes"]}
        found = []
        lines = self.files["Use.lean"].splitlines()
        for edge in graph["links"]:
            owner, target = nodes[edge["source"]], nodes[edge["target"]]
            if edge["relation"] != "uses" or owner["file"] != "Use.lean":
                continue
            line = lines[edge["line"] - 1]
            # The native graph records one-based UTF-16 columns.
            text = line.encode("utf-16-le")[2 * (edge["column"] - 1):].decode("utf-16-le")
            if not text.startswith(("D.", "x.", "y.")):
                continue
            self.assertTrue(text.startswith(edge["name"]))
            found.append((owner["name"], edge["name"], target["file"], target["name"]))
        self.assertCountEqual(found, expected)
        return graph

    def test_first_member(self):
        """Stop after the first known dot of a local receiving a proof method."""
        defs = """structure Data (P : Type)
theorem Data.family {P} (D : Data P) : ∃ n : Nat, n = n := sorry
def Data.fake (D : Nat) := D
def Data.implicitOnly {P} {D : Data P} := 1
def Data.arrow {P} (D : Data P → Nat) := D
def Data.shadow {Data : Type} (D : Data) := D
def Data.elim (D : Data P) := 0"""
        use = """import Lib
import More
theorem step {P} {D : Data P} : True :=
  D.family.elim fun n _ => trivial
def bad (D : Data P) := D.fake D.implicitOnly D.arrow D.shadow D.typo
def other (D : Wrong) := D.family
def function (D : Data P → Nat) := D.family
def hidden (Data : Type) (D : Data) := D.family
def inferred {Data} (D : Data) := D.family
def shadow (D : Data P) := let D := 1; D.family
def lambda (D : Data P) := (fun D => D.family)"""
        family = [("step", "D.family", "Lib.lean", "Data.family")]
        self.check({"Use.lean": use, "Lib.lean": defs}, family)
        self.check({"More.lean": "structure Data (P : Type)"}, [])
        self.check({"More.lean": "theorem Data.family {P} (D : Data P) := sorry"}, [])
        self.check({"More.lean": None, "Lib.lean": defs.replace("theorem", "private theorem")}, [])
        self.check({"Lib.lean": defs}, family)
        self.check({"Lib.lean": None, "Unrelated.lean": defs}, [])

    def test_namespace(self):
        """Use the defining scope for a section variable and respect closer binders."""
        first = """namespace A
structure Box where
  left : Nat
def Box.get (D : Box) := D.left
def Box.wrong (D : B.Box) := 1
end A"""
        second = """namespace B
structure Box
def Box.get (D : Box) := 2
end B"""
        use = """import A
import B
namespace A
section
variable {D : Box}
def outer := D.get
namespace Inner
structure Box
def Box.get (D : Box) := 0
def inner := D.left + D.get
def choose (D : B.Box) := D.get
def unknown (D : α) := D.get
end Inner
end
def expired := D.get
def pair (x y : Box) := x.get + y.get
def wrong (D : Box) := D.wrong
end A
open A B
def ambiguous (D : Box) := D.get
def qualified (D : _root_.B.Box) := D.get"""
        targets = [("outer", "D.get", "A.lean", "Box.get"),
                   ("inner", "D.left", "A.lean", "left"),
                   ("inner", "D.get", "A.lean", "Box.get"),
                   ("choose", "D.get", "B.lean", "Box.get"),
                   ("pair", "x.get", "A.lean", "Box.get"),
                   ("pair", "y.get", "A.lean", "Box.get"),
                   ("qualified", "D.get", "B.lean", "Box.get")]
        self.check({"Use.lean": use, "A.lean": first, "B.lean": second}, targets)
        self.check({"B.lean": None}, [item for item in targets if item[2] == "A.lean"] +
                   [("ambiguous", "D.get", "A.lean", "Box.get")])

    def test_implicit_header(self):
        """Separate implicit arguments, binder style changes and singleton sets."""
        use = """structure T where
  val : Nat
def G := Nat
def w := 1
def hidden {G} [Group G] (f : G → Nat) := f
def singleton (S : Set Nat) (h : S = {w}) := {w}
section
variable (D : T)
variable {D} in
def once := D.val
def again := D.val
def unknown {D} := D.val
end
namespace A
structure Item where
  retained : Nat
end A
namespace B
structure Item where
  other : Nat
end B
namespace Scope
open A
variable (D : Item)
open B
def later := D.retained
end Scope
structure Check (D : T) where
  value : Nat
  typed : D.val = value
  guard : ∀ n : Nat,
    Some.function (n) =
       Set.singleton {value} ∧
    n = value"""
        graph = self.check({"Use.lean": use}, [("once", "D.val", "Use.lean", "val"),
                                                ("again", "D.val", "Use.lean", "val"),
                                                ("later", "D.retained", "Use.lean", "retained"),
                                                ("typed", "D.val", "Use.lean", "val")])
        names = {n["id"]: n["name"] for n in graph["nodes"]}
        hits = [names[e["target"]] for e in graph["links"] if e["relation"] == "uses"]
        self.assertEqual(hits.count("w"), 2)
        self.assertEqual(hits.count("value"), 3)
        self.assertNotIn("G", hits)

    def test_local_annotation(self):
        """Keep local annotations, rejecting shadowed, nested and changed scopes."""
        use = """structure T where
  val : Nat
def localLet := let D : T := sorry; D.val
theorem localHave : True := by
  have D : T := sorry
  have n := D.val
  trivial
def shadow (D : Nat) := let D : T := sorry; D.val
def wrong := let D : T → T := sorry; D.val
namespace Inner
variable (D : T)
structure T where
  val : Nat
def after := D.val
end Inner"""
        self.check({"Use.lean": use}, [("localLet", "D.val", "Use.lean", "val"),
                                        ("localHave", "D.val", "Use.lean", "val"),
                                        ("shadow", "D.val", "Use.lean", "val")])

    def test_initializer_scope(self):
        """The initializer uses the old D, including across rows and nested semicolons."""
        use = """structure A where
  val : Nat
structure B where
  val : Nat
def A.get (a : A) := a.val
def B.get (b : B) := b.val + 5
def D : B := ⟨3⟩
def globalInit := let D : A := ⟨D.get⟩; D.get
def localInit (D : B) := let D : A := ⟨D.get⟩; D.get
def lines :=
  let D : A :=
    ⟨D.get⟩
  D.get
def tactic : Nat := by
  have D : A := ⟨D.get⟩
  exact D.get
def nested :=
  let D : A := ⟨(let n := 2; D.get + n)⟩
  D.get
def shadow := let D : A := ⟨D.get⟩
              D.get
def shorter := let D : A := ⟨D.get⟩
  D.get
def shortVal := let D : A :=
  ⟨D.get⟩
  D.get
def indented :=
  let D : A :=
  ⟨D.get⟩
  D.get
def continued := let D : A :=
  A.mk <|
  D.get
  D.get
def conditional := let D : A := if True then
  ⟨D.get⟩
  else ⟨0⟩
  D.get"""
        expected = []
        owners = ("globalInit", "localInit", "lines", "tactic", "nested", "shadow",
                  "shorter", "shortVal", "indented", "continued", "conditional")
        for owner in owners:
            if owner != "localInit":
                expected.append((owner, "D", "Use.lean", "D"))
            expected.append((owner, "D.get", "Use.lean", "B.get"))
            expected.append((owner, "D.get", "Use.lean", "A.get"))
        graph = self.check({"Use.lean": use}, expected)
        names = {n["id"]: n["name"] for n in graph["nodes"]}
        # A multiset alone would also accept two methods in reverse order.
        calls = [(e["line"], e["column"], names[e["target"]]) for e in graph["links"]
                 if e["relation"] == "uses" and e["name"] == "D.get"]
        self.assertEqual([target for _, _, target in sorted(calls)], ["B.get", "A.get"] * len(owners))

    def test_initializer_atoms(self):
        """A constructor, projection, placeholder or lattice constant can end a value."""
        use = """inductive Tag where
  | one
  | cut
structure Frame (n : Nat) where
  val : Nat
def Frame.get {n} (x : Frame n) := x.val
def decode (n : Nat) (_tag : Tag) : Frame n := ⟨n⟩
def inferFrame (n : Nat) : Frame n := ⟨n⟩
def letOne (n : Nat) :=
  let D : Frame n := decode n .one
  D.val
def haveCut (n : Nat) : Nat := by
  have D : Frame n := decode n .cut
  exact D.get
def haveHole (n : Nat) : Nat := by
  have D : Frame n := inferFrame _
  exact D.val
def letHole (n : Nat) :=
  let D : Frame n := inferFrame _
  D.get
structure Box (n : Nat) where
  field : Frame n
def afterField (n : Nat) (b : Box n) :=
  let D : Frame n := (b).field
  D.val
local notation "⊤" => Tag.one
local notation "⊥" => Tag.cut
def afterTop (n : Nat) :=
  let D : Frame n := decode n ⊤
  D.get
def afterBot (n : Nat) :=
  let D : Frame n := decode n ⊥
  D.val"""
        expected = [("Frame.get", "x.val", "Use.lean", "val"),
                    ("letOne", "D.val", "Use.lean", "val"),
                    ("haveCut", "D.get", "Use.lean", "Frame.get"),
                    ("haveHole", "D.val", "Use.lean", "val"),
                    ("letHole", "D.get", "Use.lean", "Frame.get"),
                    ("afterField", "D.val", "Use.lean", "val"),
                    ("afterTop", "D.get", "Use.lean", "Frame.get"),
                    ("afterBot", "D.val", "Use.lean", "val")]
        self.check({"Use.lean": use}, expected)

    def test_filter_witness(self):
        """A local ∀ᶠ … ∃ signature types the first tuple in a multiline tactic."""
        defs = "structure A.Data (P : Type) where\n  field : Nat"
        use = """import Lib
namespace A
theorem Data.bound {P} (D : Data P) : True := trivial
theorem scales (P : Type) :
    ∀ᶠ x : Nat in atTop, ∃ D : Data P, True := sorry
theorem yes (P : Type) : True := by
  filter_upwards [scales P,
    another] with x ⟨D, hx⟩ hy
  have val := D.field
  exact D.bound
theorem second (P : Type) : True := by
  filter_upwards [another, scales P] with x ⟨D, hx⟩ hy
  exact D.bound
theorem nested (P : Type) : True := by
  have a : True := by
    filter_upwards [scales P] with x ⟨D, hx⟩
    trivial
  exact D.bound
theorem shadow (P : Type) (scales : Nat) : True := by
  filter_upwards [scales P] with x ⟨D, hx⟩
  exact D.bound
theorem hidden (P : Type) : True := by
  filter_upwards [scales P] with x ⟨D, hx⟩
  let D := 42
  exact D.bound
end A"""
        expected = [("yes", "D.field", "Lib.lean", "field"),
                    ("yes", "D.bound", "Use.lean", "Data.bound")]
        self.check({"Use.lean": use, "Lib.lean": defs}, expected)
        self.check({"Use.lean": use.replace("∀ᶠ", "True → ∀ᶠ")}, [])
        self.check({"Use.lean": use.replace("∃ D : Data P", "∃ D : Data P → Nat")}, [])
        self.check({"Use.lean": use.replace("∃ D : Data P", "∃ D : Other")}, [])
        self.check({"Use.lean": use.replace("with x ⟨D, hx⟩ hy", "with x ⟨hx, D⟩ hy")}, [])
        self.check({"Use.lean": use}, expected)
        self.check({"Lib.lean": None}, [])


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
