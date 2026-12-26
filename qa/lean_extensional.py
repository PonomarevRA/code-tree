"""Check Lean ext declarations, attribute sites, scope and update invalidation."""
import sys
import unittest

import stream


class Extensional(unittest.TestCase):
    """Compare each incremental graph and index with a reversed-order fresh build."""
    step = stream.Streaming.step

    def setUp(self):
        """Start a segmented semantic index with no pre-existing imports."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def check(self, changes, generated, uses):
        """Match names, source anchors, provenance and all uses, including duplicates."""
        self.step(changes)
        graph = stream.invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-lean"]["errors"], 0)
        nodes = {n["id"]: n for n in graph["nodes"]}
        sites, actual = [], []
        for edge in graph["links"]:
            source, target = nodes[edge["source"]], nodes[edge["target"]]
            if edge["relation"] == "uses":
                actual.append((source["name"], target["name"]))
            if edge["relation"] != "generated_from":
                continue
            self.assertEqual(source["kind"], "lean-generated")
            self.assertEqual(source["file"], target["file"])
            self.assertNotEqual(source["id"], target["id"])
            sites.append((source["name"], target["name"], source["line"], source["column"]))
        self.assertCountEqual(sites, generated)
        self.assertCountEqual((n["name"] for n in nodes.values() if n["kind"] == "lean-generated"),
                              (entry[0] for entry in generated))
        self.assertCountEqual(actual, uses)

    def test_declarations(self):
        """Reproduce the structure and theorem forms in Mathlib and Init.Data.Fin."""
        library = """module
@[expose] public section
namespace IsDedekindDomain
@[ext, nolint unusedArguments]
structure HeightOneSpectrum where
  field : Nat
end IsDedekindDomain
namespace Fin
@[ext, grind ext]
protected theorem ext {a b : Nat} (h : a = b) : a = b := h
end Fin
"""
        consumer = """import Lib
open IsDedekindDomain
def one := HeightOneSpectrum.ext
def two := HeightOneSpectrum.ext_iff
def three := Fin.ext_iff
def original := Fin.ext
open IsDedekindDomain.HeightOneSpectrum
def unavailable := ext_iff
"""
        generated = [("HeightOneSpectrum.ext", "HeightOneSpectrum", 4, 3),
                     ("HeightOneSpectrum.ext_iff", "HeightOneSpectrum", 4, 1),
                     ("ext_iff", "ext", 9, 3)]
        uses = [("one", "HeightOneSpectrum.ext"), ("two", "HeightOneSpectrum.ext_iff"),
                ("three", "ext_iff"), ("original", "ext")]
        self.check({"Lib.lean": library, "Use.lean": consumer}, generated, uses)

    def test_options(self):
        """Skip nested attributes, honor flags and retain source sites across line breaks."""
        library = """namespace A
@[other (attr := ext, extra),
  ext (iff := false) (flat := false) 1100]
public structure
  Plain where
  x : Nat
@[simp] @[ext high] class Pair where
  x : Nat
@[ext (iff := false)] theorem keep {a b : Nat} (h : a = b) : a = b := h
@[ext]
lemma
  _root_.B.same {a b : Nat} (h : a = b) : a = b := h
open Pair
def bare := ext_iff
def localUse := Plain.ext Plain.ext_iff Pair.ext_iff keep_iff B.same_iff
end A
"""
        generated = [("Plain.ext", "Plain", 3, 3), ("Pair.ext", "Pair", 7, 11),
                     ("Pair.ext_iff", "Pair", 7, 9), ("_root_.B.same_iff", "_root_.B.same", 10, 3)]
        uses = [("localUse", n) for n in ("Plain.ext", "Pair.ext_iff", "_root_.B.same_iff")]
        self.check({"Lib.lean": library}, generated, uses)

    def test_core(self):
        """Only the exact prelude structure registration supplies new ext theorems."""
        registration = "attribute [ext] Prod PProd Sigma PSigma"
        library = """module
prelude
public section
""" + registration + """
attribute [ext] funext propext Subtype.ext Array.ext Char.ext
attribute [grind ext] Prod Subtype Sigma PSigma
attribute [ext] Arbitrary
"""
        consumer = """import Init.Ext
def use := Prod.ext PProd.ext Sigma.ext PSigma.ext
def omitUnknown := Prod.ext_iff funext.ext Subtype.ext.ext Arbitrary.ext
open Prod
def invisible := ext
"""
        generated = [(n + ".ext", "attribute", 4, col)
                     for n, col in [("Prod", 17), ("PProd", 22), ("Sigma", 28), ("PSigma", 34)]]
        uses = [("use", entry[0]) for entry in generated]
        self.check({"Init/Ext.lean": library, "Use.lean": consumer}, generated, uses)
        self.check({"Init/Ext.lean": library.replace(registration, "attribute [ext] Prod")},
                   generated[:1], uses[:1])
        self.check({"Init/Ext.lean": library.replace(registration, "attribute [ext] Prod Prod")}, [], [])
        self.check({"Init/Ext.lean": library.replace("Prod PProd", "Other PProd"),
                    "Other.lean": library}, [], [])
        self.check({"Init/Ext.lean": "namespace Other\n" + library}, [], [])
        self.check({"Init/Ext.lean": library}, generated, uses)

    def test_rejections(self):
        """Unsupported forms cannot create names or contaminate a later declaration."""
        self.flags = []
        self.check({"Lib.lean": """def help := "@[ext]"
/- @[ext] -/
structure Plain
@[grind ext] structure Grind
@[other (attr := ext)] structure Nested
@[ext (iff := true)] structure Unknown
@[ext (flat := false)] lemma bad := 1
@[ext (iff := false)] theorem noIff := 1
@[ext] @[ext] structure Twice
@[ext] def unsupported := 1
@[ext] class inductive Wrong
@[ext] inductive Other
@[ext] example := 1
structure NoLeak
attribute [ext] NoLeak
@[ext nonsense] structure Invalid
def badUse := NoLeak.ext Twice.ext bad_iff Plain.ext Grind.ext Nested.ext
"""}, [], [])

    def test_existing(self):
        """An explicit earlier theorem takes priority over the generated name."""
        explicit = "theorem same_iff {a b : Nat} : a = b ↔ a = b := by rfl\n"
        later = "@[ext] theorem same {a b : Nat} (h : a = b) : a = b := h\ndef use := same_iff"
        uses = [("use", "same_iff"), ("other", "same_iff")]
        self.check({"Lib.lean": explicit + later, "Use.lean": "import Lib\ndef other := same_iff"},
                   [], uses)
        self.check({"Lib.lean": later}, [("same_iff", "same", 1, 3)], uses)

    def test_bare_tactic(self):
        """Don't let a generated projection capture a bare proof tactic."""
        lib = "namespace A\ntheorem ext : True := by trivial\nend A"
        user = """import Lib
open A
@[ext] structure B where
  n : Nat
namespace B
theorem check : True := by
  ext i j
  exact (by
    ext i j)
def direct := B.ext
end B"""
        self.check({"Lib.lean": lib, "Use.lean": user},
                   [("B.ext", "B", 3, 3), ("B.ext_iff", "B", 3, 1)],
                   [("check", "ext"), ("check", "ext"), ("direct", "B.ext")])

    def test_updates(self):
        """Add and remove a competing definition, then change visibility and generation."""
        library = "namespace N\n@[ext] structure S where\n  n : Nat\ndef here := S.ext\nend N"
        consumer = "import Lib\nimport Other\ndef user := N.S.ext N.S.ext_iff"
        generated = [("S.ext", "S", 2, 3), ("S.ext_iff", "S", 2, 1)]
        uses = [("here", "S.ext"), ("user", "S.ext"), ("user", "S.ext_iff")]
        self.check({"Lib.lean": library, "Use.lean": consumer}, generated, uses)
        self.check({"Other.lean": "def N.S.ext := 1"}, generated, [uses[0], uses[2]])
        self.check({"Other.lean": None}, generated, uses)
        self.check({"Lib.lean": library.replace("structure", "private structure")}, generated, uses[:1])
        self.check({"Lib.lean": library.replace("[ext]", "[ext (iff := false)]")}, generated[:1], uses[:2])
        self.check({"Lib.lean": library.replace("@[ext] ", "")}, [], [])
        self.check({"Lib.lean": library}, generated, uses)


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
