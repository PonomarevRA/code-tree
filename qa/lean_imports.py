"""Exercise visibility on wide and deep Lean import graphs, including deltas."""
import sys
import unittest

import stream


class Imports(unittest.TestCase):
    """Each step verifies graph and index bytes against a reversed fresh stream."""
    step = stream.Streaming.step

    def setUp(self):
        """Use the segmented update path to exercise candidate selection."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def uses(self):
        """Retain destination files to distinguish equal short names."""
        graph = stream.invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-lean"]["errors"], 0)
        nodes = {n["id"]: n for n in graph["nodes"]}
        return {(nodes[e["source"]]["name"], nodes[e["target"]]["file"], nodes[e["target"]]["name"])
                for e in graph["links"] if e["relation"] == "uses"}

    def test_wide(self):
        """The last import supplies an unambiguous name, a disconnected module cannot."""
        files = {f"src/Base/M{i}.lean": f"namespace N\ndef foo{i} := 5" for i in range(96)}
        imports = "".join(f"import Base.M{i}\n" for i in range(96))
        files["src/User.lean"] = imports + "open P N\ndef last := foo95\ndef root := _root_.N.foo0"
        files["src/Hidden.lean"] = files["src/Base/M95.lean"]
        self.step(files)
        self.assertEqual(self.uses(), {("last", "src/Base/M95.lean", "foo95"),
                                       ("root", "src/Base/M0.lean", "foo0")})
        self.step({"src/User.lean": imports + "open N\ndef last := foo94\ndef root := _root_.N.foo1"})
        self.assertIn(("last", "src/Base/M94.lean", "foo94"), self.uses())

    def test_visibility(self):
        """Only the first hop may use imports private to a module."""
        library = "namespace N\ndef result := 1"
        private = "module\nimport A\npublic def direct := N.result"
        self.step({"A.lean": library, "B.lean": private,
                   "C.lean": "import B\ndef indirect := N.result"})
        self.assertEqual(self.uses(), {("direct", "A.lean", "result")})
        self.step({"B.lean": private.replace("import", "public import")})
        self.assertIn(("indirect", "A.lean", "result"), self.uses())
        self.step({"A.lean": library.replace("result", "other")})
        self.assertFalse(self.uses())
        self.step({"A.lean": library})
        self.assertIn(("indirect", "A.lean", "result"), self.uses())
        self.step({"B.lean": private})
        self.assertEqual(self.uses(), {("direct", "A.lean", "result")})

    def test_duplicate_source_root(self):
        """Distinct consumers keep their imports, third parties cannot choose a provider."""
        duplicate = "import W\ndef b := N.one"
        self.step({"A.lean": "import Z\ndef a := N.one", "src/A.lean": duplicate,
                   "Z.lean": "namespace N\ndef one := 1\ndef two := 2",
                   "W.lean": "namespace N\ndef one := 3",
                   "Third.lean": "import A\ndef indirect := a"})
        self.assertEqual(self.uses(), {("a", "Z.lean", "one"), ("b", "W.lean", "one")})
        self.step({"A.lean": "import Z\ndef a := N.two"})
        separate = {("a", "Z.lean", "two"), ("b", "W.lean", "one")}
        self.assertEqual(self.uses(), separate)
        self.step({"src/A.lean": None})
        self.assertEqual(self.uses(), {("a", "Z.lean", "two"), ("indirect", "A.lean", "a")})
        self.step({"src/A.lean": duplicate})
        self.assertEqual(self.uses(), separate)
        self.step({"src/A.lean": "import W\ndef b := N.two"})
        self.assertEqual(self.uses(), {("a", "Z.lean", "two")})

    def test_plain_duplicate_source(self):
        """Adding another root must not change the first consumer, even in a plain index."""
        self.flags = []
        self.step({"A.lean": "import Z\ndef a := N.one", "Z.lean": "namespace N\ndef one := 1"})
        self.step({"src/A.lean": "def b := 1"})
        self.assertEqual(self.uses(), {("a", "Z.lean", "one")})

    def test_diamond(self):
        """Visit a cyclic diamond once and rebind a consumer-only edit."""
        self.step({"A.lean": "import C\nnamespace N\ndef leaf := 1\ndef next := 2",
                   "B.lean": "import A", "C.lean": "import A",
                   "Root.lean": "import B\nimport C\nopen N\ndef test := leaf"})
        self.assertEqual(self.uses(), {("test", "A.lean", "leaf")})
        self.step({"Root.lean": "import B\nimport C\nopen N\ndef test := next"})
        self.assertEqual(self.uses(), {("test", "A.lean", "next")})
        self.step({"A.lean": None})
        self.assertFalse(self.uses())

    def test_local_and_imported(self):
        """A local open can conflict with a remote one and a nearer import outranks a root."""
        self.step({"A.lean": "namespace R\ndef shared := 1\nend R",
                   "B.lean": "import A\nnamespace L\ndef shared := 2\nend L\nopen L R\ndef bad := shared"})
        self.assertFalse(self.uses())
        self.step({"A.lean": "namespace R\ndef other := 1\nend R"})
        self.assertEqual(self.uses(), {("bad", "B.lean", "shared")})
        self.step({"A.lean": "namespace A\ndef shared := 1\nend A",
                   "B.lean": "import A\nprivate def shared := 2\nnamespace A\ndef foo := shared\nend A\n"
                             "def pub := shared\ndef before := later\ndef later := 3"})
        self.assertEqual(self.uses(), {("foo", "A.lean", "shared"), ("pub", "B.lean", "shared")})

    def test_cached_library(self):
        """A shared library with many re-exports does not leak its private imports."""
        files = {f"M{i}.lean": f"def item{i} := 0" for i in range(260)}
        imports = "".join(f"public import M{i}\n" for i in range(259))
        files["Lib.lean"] = "module\n" + imports + "import M259\npublic def localUse := item259"
        for i in range(10):
            files[f"File{i}.lean"] = f"import Lib\ndef use{i} := item258\ndef leak{i} := item259"
        self.step(files)
        self.assertEqual(len(self.uses()), 11)
        self.assertIn(("localUse", "M259.lean", "item259"), self.uses())
        self.assertIn(("use5", "M258.lean", "item258"), self.uses())
        self.step({"M258.lean": "def somethingElse := 0"})
        self.assertEqual(self.uses(), {("localUse", "M259.lean", "item259")})

    def test_quotation(self):
        """Commands in quoted syntax never publish definitions or escape their scope."""
        real = "theorem le_rfl : True := by trivial"
        quoted = """macro "make_lemmas" n:ident : command => do
  let cmds ← `(
  namespace $n
  protected theorem le_rfl : True := by trivial
  def hidden := (1 + (2)) -- )
  def other := ")"
  /- ) -/
  end $n)
  pure cmds
def after := 1
"""
        consumer = "import Lib\nimport Real\ndef good := le_rfl\ndef checkAfter := after\ndef no := hidden"
        self.step({"Real.lean": real, "Lib.lean": quoted, "User.lean": consumer})
        self.assertEqual(self.uses(), {("good", "Real.lean", "le_rfl"), ("checkAfter", "Lib.lean", "after")})
        self.step({"Lib.lean": quoted + real})
        self.assertEqual(self.uses(), {("checkAfter", "Lib.lean", "after")})

    def test_relative_opens(self):
        """Resolve namespaces in order, stopping on collisions and invisible imports."""
        lib = "namespace Cat.Limits\ndef pullback.fst := 1\nend Cat.Limits\n"
        client = "open Cat Limits\ndef here := pullback.fst\n"
        self.step({"Lib.lean": lib + client})
        self.assertEqual(self.uses(), {("here", "Lib.lean", "pullback.fst")})
        self.step({"Lib.lean": lib, "Use.lean": "import Lib\n" + client,
                   "Hidden.lean": "namespace Limits\ndef pullback.fst := 2"})
        self.assertEqual(self.uses(), {("here", "Lib.lean", "pullback.fst")})
        self.step({"Use.lean": "import Lib\nimport Hidden\n" + client})
        self.assertFalse(self.uses())
        self.step({"Use.lean": "import Lib\nopen Limits Cat\ndef here := pullback.fst"})
        self.assertFalse(self.uses())
        self.step({"Use.lean": "import Lib\nopen Cat\nopen _root_.Limits\ndef here := pullback.fst"})
        self.assertFalse(self.uses())

    def test_namespace_at_open(self):
        """A later definition in Outer.N cannot change a previous open N."""
        source = "namespace N\ndef x := 1\nend N\n"
        before = "namespace Outer\nopen N\ndef N.another := x\ndef after := x"
        after = "namespace Outer\ndef N.another := 1\nopen N\ndef after := x"
        self.step({"Lib.lean": source + before})
        self.assertEqual(self.uses(), {("N.another", "Lib.lean", "x"), ("after", "Lib.lean", "x")})
        self.step({"Lib.lean": source, "User.lean": "import Lib\n" + before})
        self.assertEqual(self.uses(), {("N.another", "Lib.lean", "x"), ("after", "Lib.lean", "x")})
        self.step({"User.lean": "import Lib\n" + after})
        self.assertFalse(self.uses())

    def test_single_command_open(self):
        """A command-local open survives attributes but must expire after the body."""
        lib = "namespace Number.Units\ndef rank := 3\nend Number.Units\n"
        use = """open Number.Units in
@[inline]
def one :=
  rank
def leak := rank
open Number in
open Units in
def two := rank
def alsoBad := rank
"""
        expected = {("one", "Lib.lean", "rank"), ("two", "Lib.lean", "rank")}
        self.step({"Lib.lean": lib + use})
        self.assertEqual(self.uses(), expected)
        self.step({"Lib.lean": lib, "User.lean": "import Lib\n" + use})
        self.assertEqual(self.uses(), expected)
        self.step({"Lib.lean": lib.replace("rank", "other")})
        self.assertFalse(self.uses())

    def test_tactic_namespace(self):
        """Proof commands and term references with the same name resolve independently."""
        syntax = """module
public section
syntax (name := ext) "ext" : attr
syntax (name := ext) "ext" (ppSpace ident)* : tactic
syntax (name := dsimp) "dsimp" (ppSpace ident)?
  (location)? : tactic
syntax (name := fake) "different" : tactic
private syntax (name := secret) "secret" : tactic
"""
        terms = "def ext := 1\ndef dsimp := 2\n"
        client = """import Commands
import Terms
def example1 := by ext
def example2 := by
  dsimp only
  exact ext
def example3 := dsimp
def example4 := by fake
def example5 := by secret
def example6 := by
  · ext i
"""
        self.step({"Commands.lean": syntax, "Terms.lean": terms, "Use.lean": client})
        term_links = {("example2", "Terms.lean", "ext"), ("example3", "Terms.lean", "dsimp")}
        tactic_links = {("example1", "Commands.lean", "ext"), ("example2", "Commands.lean", "dsimp"),
                        ("example6", "Commands.lean", "ext")}
        self.assertEqual(self.uses(), term_links | tactic_links)
        self.step({"Duplicate.lean": syntax, "Use.lean": "import Duplicate\n" + client})
        self.assertEqual(self.uses(), term_links)
        self.step({"Duplicate.lean": None})
        self.assertEqual(self.uses(), term_links | tactic_links)

    def test_local_syntax(self):
        """Keep operands of local syntax on their own nodes, without publishing globals."""
        body = """def before := 0
local macro "solve_it" x:ident : tactic =>
  `(tactic| first
    | exact answer
    | apply lemma_name
    | exact $x)
local notation "K" => answer
def noLeak := solve_it K
"""
        providers = "def answer := 1\ndef lemma_name := 2\ndef x := 3\n"
        self.step({"Lib.lean": providers, "Use.lean": "import Lib\n" + body})
        self.assertEqual(self.uses(), {("solve_it", "Lib.lean", "answer"),
                                       ("solve_it", "Lib.lean", "lemma_name"),
                                       ("K", "Lib.lean", "answer")})
        self.step({"Lib.lean": "def x := 1"})
        self.assertFalse(self.uses())

    def test_pending_at_open(self):
        """An open immediately following nonrec sees the completed declaration."""
        body = "nonrec def N.item := 1\nopen N\ndef here := item"
        self.step({"Lib.lean": body})
        self.assertEqual(self.uses(), {("here", "Lib.lean", "N.item")})
        self.step({"Lib.lean": "import Other\n" + body, "Other.lean": "def spare := 0"})
        self.assertEqual(self.uses(), {("here", "Lib.lean", "N.item")})

    def test_reopened_namespace(self):
        """A repeated name acquires new parents after an intervening open."""
        both = "namespace Limits\ndef item := 1\nend Limits\nnamespace Cat.Limits\ndef item := 2\nend Cat.Limits\n"
        one = both.replace("def item := 1", "def other := 1")
        body = "open Limits\nopen Cat Limits\ndef found := item"
        self.step({"Lib.lean": both, "User.lean": "import Lib\n" + body})
        self.assertFalse(self.uses())
        self.step({"Lib.lean": one})
        self.assertEqual(self.uses(), {("found", "Lib.lean", "item")})
        self.step({"Lib.lean": both + body, "User.lean": None})
        self.assertFalse(self.uses())
        self.step({"Lib.lean": one + body})
        self.assertEqual(self.uses(), {("found", "Lib.lean", "item")})

    def test_reserved_tactic(self):
        """Only a positive syntax declaration may resolve a reserved tactic keyword."""
        rule = 'syntax (name := simp) "simp" : tactic\n'
        user = "theorem ok : True := by simp"
        self.step({"Lib.lean": rule + user})
        self.assertEqual(self.uses(), {("ok", "Lib.lean", "simp")})
        self.step({"Lib.lean": rule, "Use.lean": "import Lib\n" + user})
        self.assertEqual(self.uses(), {("ok", "Lib.lean", "simp")})
        self.step({"Lib.lean": "def simp := 1"})
        self.assertFalse(self.uses())

    def test_shadow(self):
        """Nearest namespace takes precedence, opened conflicts stay unresolved."""
        self.step({"One.lean": "namespace A\ndef item := 1",
                   "Two.lean": "namespace B\ndef item := 2",
                   "Use.lean": "import One\nimport Two\nopen A B\ndef conflict := item\n"
                               "namespace A.Inner\ndef found := item\ndef rooted := _root_.B.item"})
        self.assertEqual(self.uses(), {("found", "One.lean", "item"), ("rooted", "Two.lean", "item")})


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
