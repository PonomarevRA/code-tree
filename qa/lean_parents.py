"""Direct Lean parent projections, member boundaries and import invalidation."""
import sys
import unittest

import stream


class Parents(unittest.TestCase):
    """Check each segmented update against fresh graph and index bytes."""
    step = stream.Streaming.step

    def setUp(self):
        """Use the same source-free incremental mode as the other Lean tests."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def check(self, changes, generated, uses):
        """Check exact projections and source owners, including every use and field."""
        self.step(changes)
        graph = stream.invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-lean"]["errors"], 0)
        nodes = {n["id"]: n for n in graph["nodes"]}
        actual, origins, contains = [], [], []
        for edge in graph["links"]:
            source, target = nodes[edge["source"]], nodes[edge["target"]]
            if edge["relation"] == "uses":
                actual.append((source["name"], target["name"]))
            if edge["relation"] == "generated_from":
                self.assertEqual(source["kind"], "lean-generated")
                self.assertEqual(source["file"], target["file"])
                origins.append((source["name"], target["name"]))
            if edge["relation"] == "contains" and target["kind"] == "lean-generated":
                contains.append((target["name"], source["name"]))
        self.assertCountEqual(origins, generated)
        self.assertCountEqual(contains, generated)
        self.assertCountEqual(actual, uses)
        self.assertCountEqual((n["name"] for n in nodes.values() if n["kind"] == "lean-generated"),
                              (name for name, owner in generated))
        return list(nodes.values())

    def test_direct(self):
        """Bind Mathlib-shaped declarations only through their direct parents."""
        library = """module
public section
class Semiring (R : Type u)
class Ring (R : Type u) extends Semiring R
class DivisionRing (K : Type*)
  extends Ring K where
  inv : K → K
class CommSemiring (R : Type u) extends Semiring R, CommMonoid R
class Field (K : Type u) extends CommRing K, DivisionRing K"""
        consumer = """import Lib
def a := Ring.toSemiring
def b := DivisionRing.toRing
def c := CommSemiring.toSemiring
def d := Field.toDivisionRing
def e := Field.toSemiring
def f := DivisionRing.inv
def g (Field : Nat) := Field.toDivisionRing
"""
        generated = [("Ring.toSemiring", "Ring"), ("DivisionRing.toRing", "DivisionRing"),
                     ("CommSemiring.toSemiring", "CommSemiring"), ("CommSemiring.toCommMonoid", "CommSemiring"),
                     ("Field.toCommRing", "Field"), ("Field.toDivisionRing", "Field")]
        uses = [("Ring", "Semiring"), ("DivisionRing", "Ring"), ("CommSemiring", "Semiring"),
                ("Field", "DivisionRing"), ("a", "Ring.toSemiring"), ("b", "DivisionRing.toRing"),
                ("c", "CommSemiring.toSemiring"), ("f", "inv")]
        self.check({"Lib.lean": library, "User.lean": consumer}, generated, uses + [("d", "Field.toDivisionRing")])
        self.check({"Lib.lean": library.replace("class Field", "private class Field")}, generated, uses)
        self.check({"Lib.lean": library.replace(", DivisionRing K", "")}, generated[:-1],
                   [pair for pair in uses if pair[0] != "Field"])
        self.check({"Lib.lean": None}, [], [])

    def test_named(self):
        """Preserve nested argument uses and explicit projection names after a line break."""
        library = """namespace N
structure Base (α : Type)
structure Other (α : Type)
def item := Nat
structure Child
    (α : Type) extends
    custom : N.Base (Prod α item),
    Other.{u,v} (Prod α
      item) where field : item
def here := Child.custom
end N"""
        consumer = """import Lib
def good := N.Child.toOther
def old := N.Child.custom
def noDefault := N.Child.toBase
def wrong := Child.custom
def yes := N.Child.field"""
        generated = [("N.Child.custom", "Child"), ("N.Child.toOther", "Child")]
        uses = [("Child", "Base"), ("Child", "item"), ("Child", "Other"), ("Child", "item"),
                ("field", "item"), ("yes", "field"), ("good", "N.Child.toOther")]
        nodes = self.check({"Lib.lean": library, "User.lean": consumer}, generated,
                           uses + [("here", "N.Child.custom"), ("old", "N.Child.custom")])
        self.assertEqual([n["name"] for n in nodes if n["kind"] == "lean-field"], ["field"])
        for node in nodes:
            if node["kind"] == "lean-generated":
                start = library.splitlines()[node["line"] - 1][node["column"] - 1:]
                self.assertTrue(start.startswith("custom" if node["name"] == "N.Child.custom" else "Other"))
        self.check({"Lib.lean": library.replace("custom : ", "")},
                   [("N.Child.toBase", "Child"), generated[1]], uses + [("noDefault", "N.Child.toBase")])

    def test_split_alias(self):
        """A split abbreviation stays opaque. A projection label is a declaration."""
        library = """structure P
abbrev
  Alias := P
structure A extends Alias
def bad := A.toAlias
def custom := 1
structure B extends custom : P where
  value : Nat
def good := B.custom"""
        for gap in (" ", "\n  ", " /- label -/\n  "):
            self.check({"Lib.lean": library.replace("custom : P", "custom" + gap + ": P")},
                       [("B.custom", "B")],
                       [("Alias", "P"), ("A", "Alias"), ("B", "P"), ("good", "B.custom")])

    def test_body(self):
        """A continued property uses an inherited field without redeclaring it."""
        library = """structure OuterMeasure
structure Measure extends OuterMeasure where
  m_iUnion ⦃f : Nat⦄ : True →
    toOuterMeasure (f + 1) = f
  trim : toOuterMeasure = toOuterMeasure
def m : Measure := sorry"""
        consumer = "import Lib\ndef a := Measure.toOuterMeasure\ndef b := m.toOuterMeasure"
        for parent in ("OuterMeasure", "\n    custom : OuterMeasure"):
            label = "custom" if ":" in parent else "toOuterMeasure"
            name = "Measure." + label
            defs = library.replace("extends OuterMeasure", "extends " + parent)
            nodes = self.check({"Lib.lean": defs.replace("toOuterMeasure", label),
                                "Use.lean": consumer.replace("toOuterMeasure", label)},
                               [(name, "Measure")],
                               [("Measure", "OuterMeasure"), ("m_iUnion", name), ("trim", name),
                                ("trim", name), ("m", "Measure"), ("a", name), ("b", "m"), ("b", name)])
            self.assertCountEqual([n["name"] for n in nodes if n["kind"] == "lean-field"],
                                  ["m_iUnion", "trim"])

    def test_rejections(self):
        """Do not fabricate names from indirect, duplicated or unsupported heads."""
        library = """structure P
abbrev Alias := P
structure A extends Alias
structure B extends P, duplicate : P
structure C extends C
structure D extends (P × P)
structure E extends P × P
structure F extends Bad.path : P
structure G extends /- named : P -/ explicit
  : P
def sample := B.toP G.explicit G.toP B.duplicate
def text := "structure H extends P"
"""
        generated = [("B.toP", "B"), ("G.explicit", "G")]
        uses = [("Alias", "P"), ("A", "Alias"), ("B", "P"), ("B", "P"), ("D", "P"), ("D", "P"),
                ("E", "P"), ("E", "P"), ("F", "P"), ("G", "P"), ("sample", "B.toP"),
                ("sample", "G.explicit")]
        self.check({"Local.lean": library}, generated, uses)


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
