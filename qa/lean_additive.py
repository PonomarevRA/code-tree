"""Check lexical Mathlib translations, provenance and Lean import invalidation."""
import sys
import unittest

import stream


class Additive(unittest.TestCase):
    """Compare every graph and index with an independent reversed-order build."""
    step = stream.Streaming.step

    def setUp(self):
        """Exercise the incremental, segmented path by default."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def check(self, changes, generated, uses):
        """Require each generated node to identify its source by an attribute site."""
        self.step(changes)
        graph = stream.invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-lean"]["errors"], 0)
        nodes = {n["id"]: n for n in graph["nodes"]}
        actual, origins = [], []
        sites = {}
        for edge in graph["links"]:
            source = nodes[edge["source"]]
            target = nodes[edge["target"]]
            pair = source["name"], target["name"]
            if edge["relation"] == "uses":
                actual.append(pair)
            elif edge["relation"] == "generated_from":
                origins.append(pair)
                self.assertEqual(source["kind"], "lean-generated")
                self.assertEqual(source["file"], target["file"])
                self.assertNotEqual(source["id"], target["id"])
                line = self.files[source["file"]].splitlines()[source["line"] - 1]
                self.assertTrue(line[source["column"] - 1:].startswith("to_additive"))
                sites[source["id"]] = source["name"]
        self.assertEqual(sites, {i: n["name"] for i, n in nodes.items() if n["kind"] == "lean-generated"})
        self.assertCountEqual(origins, generated)
        self.assertCountEqual(actual, uses)

    def test_declarations(self):
        """Translate case units, abbreviations, primes and nested options in two namespaces."""
        library = """module
@[expose] public section
namespace Finset
def helper := 1
@[to_additive (attr := congr)]
theorem prod_congr := helper
@[to_additive]
lemma prod_mul_distrib' := helper
@[to_additive] theorem prod_one_le := helper
end Finset
namespace Pi
@[to_additive /-- This doc comment also contains [brackets]. -/]
def mulSingle := 1
@[to_additive (attr := simp,
  to_additive nested, grind [cases])
  (reorder := 5 6) smul_apply]
lemma pow_apply := 1
@[simp, to_additive (rename := x → y, y ↔ z)]
lemma
  mulSingle_eq_one := 1
end Pi
"""
        consumer = """import Lib
def checkFin := Finset.sum_congr Finset.sum_add_distrib' Finset.sum_nonneg
def checkPi := Pi.single Pi.smul_apply Pi.single_eq_zero
def bad := Pi.nested Pi.nsmul_apply Pi.addSingle
"""
        generated = [("sum_congr", "prod_congr"), ("sum_add_distrib'", "prod_mul_distrib'"),
                     ("sum_nonneg", "prod_one_le"), ("single", "mulSingle"),
                     ("smul_apply", "pow_apply"), ("single_eq_zero", "mulSingle_eq_one")]
        uses = [("prod_congr", "helper"), ("prod_mul_distrib'", "helper"),
                ("prod_one_le", "helper"), ("checkFin", "sum_congr"),
                ("checkFin", "sum_add_distrib'"), ("checkFin", "sum_nonneg"),
                ("checkPi", "single"), ("checkPi", "smul_apply"), ("checkPi", "single_eq_zero")]
        self.check({"Lib.lean": library, "User.lean": consumer}, generated, uses)

    def test_explicit(self):
        """Match Translate.targetName depth, absolute roots and qualified declarations."""
        library = """namespace Outer.Inner
@[to_additive chosen] def Branch.mul_name := 1
@[to_additive Peer.custom] lemma mul_name := 1
@[to_additive _root_.Top.special] theorem inv_key := 1
@[to_additive] private noncomputable def _root_.Top.mul_x := 1
@[to_additive]
nonrec def mul_local := 1
def useLocal := Top.add_x add_local
end Outer.Inner
"""
        consumer = """import Lib
def good := Outer.Inner.Branch.chosen Outer.Peer.custom Top.special
def bad := Outer.Inner.Branch.add_name Peer.custom Top.add_x
"""
        generated = [("Branch.chosen", "Branch.mul_name"), ("_root_.Outer.Peer.custom", "mul_name"),
                     ("_root_.Top.special", "inv_key"), ("_root_.Top.add_x", "_root_.Top.mul_x"),
                     ("add_local", "mul_local")]
        uses = [("good", "Branch.chosen"), ("good", "_root_.Outer.Peer.custom"),
                ("good", "_root_.Top.special"), ("useLocal", "_root_.Top.add_x"),
                ("useLocal", "add_local")]
        self.check({"Lib.lean": library, "User.lean": consumer}, generated, uses)

    def test_rejections(self):
        """Unsupported attributes must not create targets or leak into later declarations."""
        self.flags = []
        self.check({"A.lean": """def mul_plain := 1
def description := "@[to_additive]"
/- @[to_additive] -/
def mul_comment := 1
attribute [to_additive hidden] mul_plain
@[to_additive existing elsewhere] def mul_existing := 1
@[to_additive existing] def mul_known := 1
@[to_additive self] def mul_self := 1
@[to_additive none] def mul_none := 1
@[to_additive] def multiplication := 1
@[to_additive] def unchanged := 1
@[to_additive] structure MulType
@[to_additive] def MulNamespace.mul_name := 1
@[other (attr := to_additive)] def mul_other := 1
@[to_additive bad other] def mul_bad := 1
@[to_additive (unknown := foo)] def mul_option := 1
@[to_additive (attr := )] def mul_empty := 1
@[to_additive] @[to_additive] theorem mul_duplicate := 1
@[to_additive] example := 1
def mul_leak := 1
@[to_additive] def mul_valid := 1
def final := add_valid add_plain add_known add_self add_none add_leak
"""}, [("add_valid", "mul_valid")], [("final", "add_valid")])

    def test_translated_namespaces(self):
        """Retaining a locally translated prefix would manufacture a false target."""
        library = """@[to_additive existing Alternate] structure Helper where
namespace Helper
@[to_additive] def mul_x := 1
@[to_additive Alternate.direct] def mul_direct := 1
end Helper
insert_to_additive_translation Before After
namespace Before
@[to_additive] def mul_y := 1
end Before
@[to_additive] def mul_support := 1
to_additive_name_hint Support Custom
@[to_additive] def mulSupport := 1
@[to_additive _root_.certain] def mul_z := 1
"""
        consumer = """import Lib
def test := Helper.add_x Alternate.direct Before.add_y add_support support certain
"""
        generated = [("_root_.Alternate.direct", "mul_direct"), ("add_support", "mul_support"),
                     ("certain", "mul_z")]
        uses = [("test", "_root_.Alternate.direct"), ("test", "add_support"), ("test", "certain")]
        self.check({"Lib.lean": library, "User.lean": consumer}, generated, uses)

    def test_attribute_command(self):
        """Standalone translations invalidate their source prefixes only."""
        library = """def Helper := Nat
def Alternate := Nat
attribute [to_additive existing Alternate] Helper
namespace Helper
@[to_additive] def mul_x := 1
end Helper
def bad := Helper.add_x
def good := Alternate.add_x
attribute [simp,
  to_additive existing (attr := simp)]
  Outer.First Outer.Second
@[to_additive] def Outer.First.mul_a := 1
@[to_additive] def Outer.Second.mul_b := 1
attribute [simp] Other
@[to_additive] def Other.mul_y := 1
def unaffected := Other.add_y
"""
        generated = [("Other.add_y", "Other.mul_y")]
        uses = [("unaffected", "Other.add_y")]
        self.check({"Lib.lean": library}, generated, uses)
        ordinary = library.replace("to_additive existing Alternate", "simp")
        self.check({"Lib.lean": ordinary}, generated + [("add_x", "mul_x")],
                   uses + [("bad", "add_x")])
        self.check({"Lib.lean": library}, generated, uses)

    def test_visibility_and_updates(self):
        """Adding or deleting a competing provider invalidates the consumer's binding."""
        library = "namespace A\n@[to_additive] def mul_x := 1\ndef after := add_x"
        consumer = "import Lib\nimport Other\ndef client := A.add_x"
        generated = [("add_x", "mul_x")]
        local = [("after", "add_x")]
        both = local + [("client", "add_x")]
        self.check({"Lib.lean": library, "User.lean": consumer}, generated, both)
        self.check({"Other.lean": "namespace A\ndef add_x := 1"}, generated, local)
        self.check({"Other.lean": None}, generated, both)
        self.check({"Lib.lean": library.replace("def mul", "private def mul")}, generated, local)
        self.check({"Lib.lean": library.replace("to_additive", "to_additive renamed")},
                   [("renamed", "mul_x")], [])
        self.check({"Lib.lean": library.replace("@[to_additive]", "")}, [], [])
        self.check({"Lib.lean": library}, generated, both)

    def test_after_compilation(self):
        """The source body cannot resolve to its own future additive counterpart."""
        library = """namespace N
@[to_additive]
def mul_local :=
  add_local
def useLocal := add_local
"""
        generated = [("add_local", "mul_local")]
        uses = [("useLocal", "add_local")]
        self.check({"Lib.lean": library}, generated, uses)
        self.check({"Lib.lean": "import Base\n" + library, "Base.lean": "def helper := 1"},
                   generated, uses)


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
