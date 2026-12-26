"""Lean command boundaries, declaration visibility and exact lexical targets."""
import sys
import unittest

import stream


class Commands(unittest.TestCase):
    """Compare graph and index bytes with a reversed fresh build after every edit."""
    step = stream.Streaming.step

    def setUp(self):
        """Exercise the segmented semantic update path."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def uses(self):
        """Distinguish identically named declarations by target file and source line."""
        graph = stream.invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-lean"]["errors"], 0)
        nodes = {n["id"]: n for n in graph["nodes"]}
        edges = []
        for edge in graph["links"]:
            if edge["relation"] == "uses":
                source, target = nodes[edge["source"]], nodes[edge["target"]]
                edges.append((source["name"], target["file"], target["line"], target["name"]))
        return edges

    def test_nonrec(self):
        """The body sees the opened name, later uses see the new declaration."""
        library = """module
@[expose] public section
namespace Complex
irreducible_def exp (x : Nat) := x
scoped notation "cexp" => Complex.exp
end Complex
namespace Real
open Complex
@[inline] nonrec def exp (x : Nat) :=
  exp x
def after := exp 1
end Real
"""
        self.step({"Exp.lean": library, "Use.lean": "import Exp\ndef real := Real.exp 3\n"
                   "def complex := Complex.exp 5\ndef bad := Real.cexp"})
        external = [("real", "Exp.lean", 9, "exp"), ("complex", "Exp.lean", 4, "exp")]
        internal = [("exp", "Exp.lean", 4, "exp"), ("after", "Exp.lean", 9, "exp"),
                    ("cexp", "Exp.lean", 4, "exp")]
        self.assertCountEqual(self.uses(), external + internal)
        self.step({"Exp.lean": library.replace("nonrec def", "private nonrec def")})
        self.assertCountEqual(self.uses(), external[1:] + internal)
        self.step({"Exp.lean": library.replace("nonrec ", "")})
        self.assertCountEqual(self.uses(), external + internal[1:])

    def test_pending(self):
        """A split modifier and an EOF boundary also work when replaying imported facts."""
        base = "namespace Old\ntheorem fact : True := by trivial"
        library = "import Base\nnamespace New\nopen Old\nnonrec\ntheorem fact : True := by\n  exact fact"
        self.step({"Base.lean": base, "Lib.lean": library,
                   "Use.lean": "import Lib\ntheorem after : True := New.fact"})
        self.assertCountEqual(self.uses(), [("fact", "Base.lean", 2, "fact"),
                                            ("after", "Lib.lean", 5, "fact")])
        self.step({"Base.lean": base.replace("fact", "other")})
        self.assertEqual(self.uses(), [("after", "Lib.lean", 5, "fact")])

    def test_sections(self):
        """A compound end can close both a namespace and a named section."""
        library = """module
@[expose] public noncomputable section API
namespace Finset
section Filter
def filter := 0
end Finset.Filter
namespace Finset
private irreducible_def secret := 1
theorem mem_filter : True := by trivial
end API.Finset
def hidden := 0
public noncomputable irreducible_def visible := 0
"""
        self.step({"Lib.lean": library, "Use.lean": """import Lib
def ok := Finset.mem_filter
def badNested := Finset.Finset.mem_filter
def badPrivate := Finset.secret
def badSection := hidden
def good := visible
"""})
        expected = [("ok", "Lib.lean", 9, "mem_filter"), ("good", "Lib.lean", 12, "visible")]
        self.assertCountEqual(self.uses(), expected)
        self.step({"Lib.lean": library.replace("public noncomputable section", "noncomputable section")})
        self.assertEqual(self.uses(), expected[1:])

    def test_partial_end(self):
        """Close dotted components separately and drop opens at the correct level."""
        self.step({"A.lean": """namespace Source
def leaf := 1
end Source
namespace A.B
open Source
def first := leaf
end B
def second := B.first
def leak := leaf
end A
namespace C.«D.E»
def value := 5
end C.«D.E»
def last := A.second
def invalid := A.B.second
""", "User.lean": "import A\ndef go := last"})
        self.assertCountEqual(self.uses(), [("first", "A.lean", 2, "leaf"),
                                            ("second", "A.lean", 6, "first"),
                                            ("last", "A.lean", 8, "second"),
                                            ("go", "A.lean", 14, "last")])

    def test_alias(self):
        """A complete alias owns its RHS. Malformed and private names cannot leak."""
        library = """module
@[expose] public section
namespace Set
nonrec theorem mem_ofPred_eq : True := by trivial
@[deprecated (since := "2026-07-09")] alias mem_setOf_eq := mem_ofPred_eq
theorem pair : True ↔ True := by rfl
alias ⟨_root_.forward, backward⟩ := pair
private alias ⟨hidden, _⟩ := pair
alias malformed := pair junk
alias ⟨unsupported, 3⟩ := pair
end Set
"""
        self.step({"Lib.lean": library, "Use.lean": """import Lib
def old := Set.mem_setOf_eq
def left := forward
def right := Set.backward
def bad := Set.hidden
def invalid := Set.malformed
def badPair := Set.unsupported
"""})
        internal = [("mem_setOf_eq", "Lib.lean", 4, "mem_ofPred_eq"),
                    ("_root_.forward", "Lib.lean", 6, "pair"),
                    ("backward", "Lib.lean", 6, "pair"),
                    ("hidden", "Lib.lean", 6, "pair")]
        external = [("old", "Lib.lean", 5, "mem_setOf_eq"),
                    ("left", "Lib.lean", 7, "_root_.forward"),
                    ("right", "Lib.lean", 7, "backward")]
        self.assertCountEqual(self.uses(), internal + external)
        self.step({"Lib.lean": library.replace("alias mem_setOf_eq", "private alias mem_setOf_eq")})
        self.assertCountEqual(self.uses(), internal + external[1:])

    def test_alias_shadow(self):
        """Both directions resolve the old name before either alias is published."""
        base = "namespace Source\ntheorem name : True ↔ True := by rfl"
        library = """import Base
namespace Target
open Source
alias ⟨name, reverse⟩ := name
def after := name
"""
        self.step({"Base.lean": base, "Lib.lean": library,
                   "Use.lean": "import Lib\ndef fromLib := Target.reverse"})
        visible = [("after", "Lib.lean", 4, "name"), ("fromLib", "Lib.lean", 4, "reverse")]
        self.assertCountEqual(self.uses(), visible + [("name", "Base.lean", 2, "name"),
                                                      ("reverse", "Base.lean", 2, "name")])
        self.step({"Lib.lean": library.replace("⟨name, reverse⟩", "⟨_, reverse⟩")})
        self.assertCountEqual(self.uses(), [("after", "Base.lean", 2, "name"),
                                            ("reverse", "Base.lean", 2, "name"), visible[1]])

    def test_instance_registration(self):
        """The instance attribute changes registration, not declaration visibility."""
        library = """module
@[expose] public section
namespace N
def helper : Inhabited Nat := ⟨0⟩
def before := 1
scoped instance named : Inhabited Nat := by
  exact helper
local instance (priority := 10) here : Inhabited Nat := helper
private scoped instance secret : Inhabited Nat := helper
local instance : Inhabited Nat := helper
scoped notation "myHelper" => helper
end N
"""
        self.step({"Lib.lean": library, "Use.lean": """import Lib
def ok := N.named
def also := N.here
def bad := N.secret
def noNotation := N.myHelper
"""})
        internal = [(n, "Lib.lean", 4, "helper") for n in ("named", "here", "secret", "myHelper")]
        external = [("ok", "Lib.lean", 6, "named"), ("also", "Lib.lean", 8, "here")]
        self.assertCountEqual(self.uses(), internal + external)
        self.step({"Lib.lean": library.replace("local instance (priority", "private local instance (priority")})
        self.assertCountEqual(self.uses(), internal + external[:1])

    def test_split_instance_visibility(self):
        """A split registration prefix keeps the instance private across a line break."""
        library = """module
public section
namespace A
private scoped
instance secret : Inhabited Nat := ⟨0⟩
def after := secret
private local
instance hidden : Inhabited Bool := ⟨true⟩
def next := hidden
end A"""
        self.step({"Lib.lean": library, "Use.lean": """import Lib
def bad := A.secret
def badLocal := A.hidden
def ok := A.after
def okLocal := A.next"""})
        expected = [("after", "Lib.lean", 5, "secret"), ("next", "Lib.lean", 8, "hidden"),
                    ("ok", "Lib.lean", 6, "after"), ("okLocal", "Lib.lean", 9, "next")]
        self.assertCountEqual(self.uses(), expected)
        self.step({"Lib.lean": library.replace("private ", "public ")})
        self.assertCountEqual(self.uses(), expected + [("bad", "Lib.lean", 5, "secret"),
                                                      ("badLocal", "Lib.lean", 8, "hidden")])
        self.step({"Lib.lean": library})
        self.assertCountEqual(self.uses(), expected)

    def test_split_notation(self):
        """A different command after a registration prefix must not inherit its visibility."""
        self.step({"Lib.lean": """module
public scoped
notation "test" => Nat
def hidden := 0
public local
def unrelated := 1
public scoped
instance shown : Inhabited Nat := ⟨0⟩
def after := shown""", "Use.lean": """import Lib
def bad := hidden
def bad2 := unrelated
def ok := shown
def bad3 := after"""})
        self.assertCountEqual(self.uses(), [("ok", "Lib.lean", 8, "shown"),
                                            ("after", "Lib.lean", 8, "shown")])


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
