"""Native proof-language extraction and reference checks through CTSTREAM1."""
import json
import sys
import unittest

import stream
from cache_check import rows
from stream import invoke


LEAN = """module
@[expose] public section
namespace Logic
def succ (n : Nat) := n + 1
private def secret := 3
@[simp] theorem step (n : Nat) : succ n = n + 1 := by rfl
lemma reuse (n : Nat) : succ n = n + 1 := by
  exact step n
inductive State where
  | start
  | done
structure Box where
  value : State
end Logic
"""
USER = """import Core.Base
open Logic (step)
def inc (n : Nat) := Logic.succ n
theorem byStep (n : Nat) : inc n = n + 1 := by exact step n
def bad := Logic.secret
def hidden := succ 0
"""
AGDA = """module Core.Base where
private
  hidden : Set
  hidden = Set
data State : Set where
  start : State
  done : State
first : State
first = State.start
"""
IDRIS = """module Core.Base
public export
data State : Type where
  Start : State
  Done : State
export
first : State
first = Start
hidden : State
hidden = first
"""
FILES = {"Core/Base.lean": LEAN, "Main.lean": USER,
         "Core/Base.agda": AGDA, "Main.agda": """module Main where
import Core.Base as B
copy : B.State
copy = B.first
bad : Set
bad = B.hidden
""", "Core/Base.idr": IDRIS, "Main.idr": """module Main
import Core.Base
copy : Core.Base.State
copy = Core.Base.first
bad : Core.Base.State
bad = Core.Base.hidden
"""}


class ProofLanguages(unittest.TestCase):
    """Assert isolated module keys and explicit lexical evidence."""
    step = stream.Streaming.step

    def setUp(self):
        """Use fresh reverse-order builds to verify graph and fact bytes for each delta."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def graph(self):
        """Check that the synthetic module is unique and no language resolves another."""
        graph = invoke(stream.BINARY, "export", self.snapshot)
        anchors = [node["name"] for node in graph["nodes"] if node["kind"] == "module"]
        self.assertCountEqual(anchors, self.files)
        nodes = {node["id"]: node for node in graph["nodes"]}
        self.edges = []
        for edge in graph["links"]:
            a, b = nodes[edge["source"]], nodes[edge["target"]]
            self.assertEqual(a["file"].split(".")[-1], b["file"].split(".")[-1])
            self.edges.append((a["file"], a["name"], edge["relation"], b["name"]))
        return graph

    def test_native(self):
        """Basic mode needs neither a compiler nor inference for direct proof relationships."""
        self.flags = []
        self.step(FILES)
        graph = self.graph()
        self.assertEqual(graph["metadata"]["providers"], {
            "native-"+name: {"files": 2, "errors": 0} for name in ("lean", "agda", "idris")})
        kinds = {(node["kind"], node["name"]) for node in graph["nodes"]}
        self.assertTrue({("lean-definition", "succ"), ("lean-theorem", "step"),
                         ("lean-structure", "Box"), ("lean-inductive", "State"),
                         ("agda-data", "State"), ("idris-data", "State")} <= kinds)
        for suffix in ("lean", "agda", "idr"):
            base = "Core/Base."+suffix
            self.assertIn(("Main."+suffix, "Core.Base", "includes", base), self.edges)
            self.assertIn((base, "State", "contains", "Start" if suffix=="idr" else "start"), self.edges)
        for suffix in ("agda", "idr"):
            for target in ("State", "first"):
                self.assertIn(("Main."+suffix, "copy", "uses", target), self.edges)
        self.assertIn(("Core/Base.idr", "first", "uses", "Start"), self.edges)
        for source, target in (("step", "succ"), ("reuse", "step"), ("value", "State")):
            self.assertIn(("Core/Base.lean", source, "uses", target), self.edges)
        self.assertIn(("Main.lean", "inc", "uses", "succ"), self.edges)
        self.assertIn(("Main.lean", "byStep", "uses", "step"), self.edges)
        self.assertFalse(any(a=="bad" and b in ("secret", "hidden") for _, a, _, b in self.edges))
        self.assertNotIn(("Main.lean", "hidden", "uses", "succ"), self.edges)

    def test_delta(self):
        """Adding, renaming and removing an exact module must not use an unrelated suffix."""
        self.flags.append("--infer")
        self.step({"Main.lean": USER, "Other/Core/Base.lean": LEAN})
        for value, found in ((LEAN, True), (LEAN.replace("succ", "next"), False), (None, False)):
            self.step({"Core/Base.lean": value})
            self.graph()
            self.assertEqual(("Main.lean", "inc", "uses", "succ") in self.edges, found)

    def test_binders(self):
        """Parameters, local lets, namespace ends and clause patterns can hide an existing name."""
        self.step({"A.lean": """def yes := 5
namespace N
def inner (x yes : Nat) := yes
def other := let yes := 2; yes
def lambda := fun yes => yes
def local := yes
end N
def outside := inner 2 3
def qualified := N.inner 2 3
""", "A.agda": """module A where
yes : Set
yes = Set
shadow : Set → Set
shadow yes = yes
""", "A.idr": """module A
yes : Nat
yes = 4
shadow : Nat -> Nat
shadow yes = yes
"""})
        self.graph()
        self.assertCountEqual([(a, b) for _, a, relation, b in self.edges if relation=="uses"],
                              [("qualified", "inner"), ("local", "yes")])

    def test_match_scope(self):
        """A branch variable shadows a global only in that branch, including continuations."""
        self.step({"Main.lean": """def x := 1
def test (v : Option Nat) := match v with
  | some x =>
    x
  | none => x
def equation : Option Nat → Nat
  | some x => x
  | none => 0
def single (v : Option Nat) := match v with | some x => x | none => x
"""})
        graph = self.graph()
        self.assertEqual([edge["line"] for edge in graph["links"] if edge["relation"]=="uses"], [5, 9])

    def test_import_scope(self):
        """An Agda open cannot escape a nested module or ignore a using clause."""
        self.step({"A.agda": "module A where\npostulate\n  help : Set\n  other : Set",
                   "B.agda": """module B where
module Local where
  open import A
  keep : Set
  keep = help
leak : Set
leak = help
open import A public using (other)
outside : Set
outside = help
"""})
        self.graph()
        self.assertEqual([src for _, src, rel, dst in self.edges if rel=="uses" and dst=="help"], ["keep"])

    def test_open_candidates(self):
        """Check parent-relative opens, ambiguous suppliers and edits to a second import."""
        library = "namespace A.Inner\ndef helper := 1\nend A.Inner"
        user = """import A.Base
import A.Other
namespace A.B
open Inner
def test := helper
def qualified := A.Inner.helper
end A.B
"""
        self.step({"A/Base.lean": library, "A/Other.lean": "", "User.lean": user})
        for changed, found in ((None, True), (library, False), (library.replace("helper", "other"), True)):
            if changed is not None:
                result = self.step({"A/Other.lean": changed})
                self.assertLessEqual(result["parsed"], 1)
            self.graph()
            for name in ("test", "qualified"):
                self.assertEqual(("User.lean", name, "uses", "helper") in self.edges, found)

    def test_lean_bounds_and_members(self):
        """A postfix bound proof cannot swallow later declarations as quoted text."""
        self.step({"A.lean": """def first (xs : List Nat) (h : 0 < xs.length) := xs[0]'h
inductive Colour where
| red
| blue
def other := Colour.red
""", "B.idr": """module B
public export
data Toggle = On | Off
enabled : Toggle
enabled = On
"""})
        graph = self.graph()
        self.assertEqual(graph["metadata"]["providers"]["native-lean"]["errors"], 0)
        self.assertIn(("A.lean", "Colour", "contains", "blue"), self.edges)
        self.assertIn(("A.lean", "other", "uses", "red"), self.edges)
        self.assertIn(("B.idr", "Toggle", "contains", "Off"), self.edges)
        self.assertIn(("B.idr", "enabled", "uses", "On"), self.edges)

    def test_invalid_and_repair(self):
        """Reject partial declarations, then recover the same graph as a clean stream."""
        self.step({"A.lean": "def stale := 1\n/- unfinished", "B.agda": "stale : Set\n{-",
                   "C.idr": "stale : String\nstale = \"unfinished"})
        graph = invoke(stream.BINARY, "export", self.snapshot)
        for provider in ("native-lean", "native-agda", "native-idris"):
            self.assertEqual(graph["metadata"]["providers"][provider]["errors"], 1)
        self.assertNotIn("stale", {node["name"] for node in graph["nodes"]})
        self.step({"A.lean": "def α := 1\ndef β := α", "B.agda": "x : Set", "C.idr": "y : Type"})
        self.graph()
        self.assertIn(("A.lean", "β", "uses", "α"), self.edges)

    def test_lean_math(self):
        """Check unspaced notation, scoped quantifiers, tactics and universe arguments."""
        self.step({"A.lean": """def x := 1
def α₁ := 2
def points := [α₁]
def predicate : Prop := ∀x ∈ points, x≤α₁
def norm := ‖α₁‖
def applied := (fun (x : Nat) => x) (x : Nat)
def quantified : Prop := ∃ x, x = α₁
def selected := by
  obtain ⟨x, hx⟩ := quantified
  exact x
def polymorphic.{u} (a : Type u) := a
def poly := polymorphic.{0} Nat
def primed := Nat ×' Nat
def finalValue := α₁
attribute [local instance] x
"""})
        graph = self.graph()
        uses = [(a, b) for _, a, rel, b in self.edges if rel=="uses"]
        self.assertCountEqual(uses, [("points", "α₁"), ("predicate", "points"),
                                     ("predicate", "α₁"), ("norm", "α₁"), ("applied", "x"),
                                     ("quantified", "α₁"), ("selected", "quantified"),
                                     ("poly", "polymorphic"), ("finalValue", "α₁")])
        sites = [(e["line"], e["column"]) for e in graph["links"] if e["relation"]=="uses"]
        self.assertIn((6, 38), sites)

    def test_quantifier_lifetime(self):
        """Bind a quantified variable inside its proposition, then release it in the proof."""
        source = """def x := 1
def f : Nat := by
  have h : ∃ x, x = 1 := ⟨1, rfl⟩
  exact x
theorem proof : ∀ (x : Nat), x = x := by
  intro n
  exact (fun _ => rfl) x
theorem grouped : ∃ (x : Nat), x = 1 :=
  ⟨x, rfl⟩
def shadow (x : Nat) := by
  have h : ∃ x, x = 1 := ⟨1, rfl⟩
  exact x
def closure := fun (x : Nat) => let n := x; x + n
"""
        self.step({"A.lean": source})
        graph = self.graph()
        sites = [e["line"] for e in graph["links"] if e["relation"]=="uses"]
        self.assertCountEqual(sites, [4, 7, 9])
        self.step({"A.lean": source.replace("intro n", "intro x")})
        graph = self.graph()
        sites = [e["line"] for e in graph["links"] if e["relation"]=="uses"]
        self.assertCountEqual(sites, [4, 9])

    def test_primed_notation(self):
        """Keep first-order equality separate from adjacent Lean character literals."""
        self.step({"A.lean": """def source := 3
def expr := source =' source
def q := 'q'
def compareChars := q='q'
def after := source
"""})
        self.graph()
        self.assertCountEqual([(a, b) for _, a, rel, b in self.edges if rel=="uses"],
                              [("expr", "source"), ("expr", "source"),
                               ("compareChars", "q"), ("after", "source")])

    def test_lean_namespaces(self):
        """Walk parent namespaces, preserve root overrides and reject competing opens."""
        self.step({"A.lean": """namespace A
def base := 1
namespace Left
def shared := 1
def sole := 2
end Left
namespace Right
def shared := 2
end Right
end A
namespace A.B
open Left Right
def _root_.outside := base
def unique := sole
def ambiguous := shared
def rooted := _root_.outside
section
variable {y : Nat}
  {base : Nat}
def shadow := base
end
def after := base
end A.B
def global := outside
"""})
        self.graph()
        self.assertCountEqual([(a, b) for _, a, rel, b in self.edges if rel=="uses"],
                              [("_root_.outside", "base"), ("unique", "sole"),
                               ("rooted", "_root_.outside"), ("after", "base"),
                               ("global", "_root_.outside")])

    def test_lean_headers(self):
        """Keep multiline visibility, named instances, fields and escaped source names."""
        self.step({"A.lean": """module
public
@[simp,
  inline]
def
  «value x» := 1
class Context where
  method (n : Nat) : Nat
instance (priority := low) localContext (a : Nat) : Context where
  method _ := a
instance : Context where
  method _ := «value x»
def hidden := 2
""", "B.lean": """import A
def exported := «value x»
def leak := hidden
"""})
        graph = self.graph()
        self.assertEqual([n["name"] for n in graph["nodes"] if n["kind"]=="lean-instance"],
                         ["localContext"])
        self.assertIn(("A.lean", "Context", "contains", "method"), self.edges)
        self.assertIn(("A.lean", "localContext", "uses", "Context"), self.edges)
        self.assertIn(("B.lean", "exported", "uses", "«value x»"), self.edges)
        self.assertNotIn(("B.lean", "leak", "uses", "hidden"), self.edges)

    def test_repeated_open(self):
        """Repeated prologues must count unique namespaces, preserving later declarations."""
        prologue = "open Matrix MeasureTheory Filter Topology\n"
        source = "namespace Matrix\ndef dim := 2\nend Matrix\n" + 20 * prologue
        self.step({"A.lean": source + "def size := dim\n"})
        self.graph()
        self.assertIn(("A.lean", "size", "uses", "dim"), self.edges)

    def test_type_parameters(self):
        """Keep type parameters in scope for each field and field argument."""
        self.step({"T.lean": """def α := Nat
def x := 0
structure Family (α : Type) where
  value : α
  call (x : α) : α
def outside := α
"""})
        self.graph()
        self.assertEqual([(a, b) for _, a, rel, b in self.edges if rel=="uses"], [("outside", "α")])

    def test_multi_open_imports(self):
        """Multiple opens can contribute unique names but cannot pick among equal candidates."""
        left = "namespace A.Left\ndef shared := 1\ndef leftOnly := 1\nend A.Left"
        right = "namespace A.Right\ndef shared := 2\ndef rightOnly := 2\nend A.Right"
        caller = """import L
import R
namespace A.B
open Left Right
open scoped NNReal
def check := leftOnly + rightOnly
def ambiguous := shared
end A.B
def leak := leftOnly
"""
        self.step({"L.lean": left, "R.lean": right, "Caller.lean": caller})
        self.graph()
        self.assertCountEqual([(a, b) for _, a, rel, b in self.edges if rel=="uses"],
                              [("check", "leftOnly"), ("check", "rightOnly")])
        self.step({"R.lean": right.replace("shared", "other")})
        self.graph()
        self.assertIn(("Caller.lean", "ambiguous", "uses", "shared"), self.edges)

    def test_layout_declarations(self):
        """Handle Agda operators and shared annotations, Idris constraints and split data."""
        self.step({"A.agda": """module A where
postulate T : Set
postulate
  _<_ : T → T → Set
  +-assoc : T
  left right : T
pair : T
pair = +-assoc
""", "B.idr": """module B
public export
data Option a =
    None
  | Some a
interface Eq a => Comparable a where
  compare : a -> a -> Bool
one, two : Option Nat
one = None
two = Some 2
"""})
        graph = self.graph()
        kinds = {(n["kind"], n["name"]) for n in graph["nodes"]}
        self.assertTrue({("agda-axiom", "_<_"), ("agda-axiom", "+-assoc"),
                         ("idris-interface", "Comparable")} <= kinds)
        for name in ("left", "right"):
            self.assertIn(("A.agda", name, "uses", "T"), self.edges)
        self.assertIn(("A.agda", "pair", "uses", "+-assoc"), self.edges)
        self.assertIn(("B.idr", "Comparable", "contains", "compare"), self.edges)
        for src, dst in (("one", "None"), ("two", "Some")):
            self.assertIn(("B.idr", "Option", "contains", dst), self.edges)
            self.assertIn(("B.idr", src, "uses", dst), self.edges)

    def test_literals(self):
        """Discard multiline strings, nested comments, escaped text and documentation."""
        self.step({"A.lean": '''/- /- def LEAK := 1 -/ def LEAK := 2 -/
def value := r#"text "
def LEAK := 4
"#
-- def LEAK := 1
''', "A.agda": '''{- {- LEAK : Set -} LEAK -}
x : Set
x = "LEAK"
''', "A.idr": '''||| LEAK : Set
{- {- LEAK -} LEAK -}
value : String
value = """
LEAK : String
"""
'''})
        graph = self.graph()
        self.assertNotIn("LEAK", json.dumps(graph))
        for encoded in rows(self.snapshot):
            self.assertNotIn(b"LEAK", encoded)


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
