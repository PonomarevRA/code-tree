"""Exercise native Rattle and AnTT bindings through the public CLI."""
import json
import sys
import unittest

import rattle_reference_checks as checks
import stream
from cache_check import rows
from query_literals import column
from stream import frames, invoke


SOURCE = """mod worker;
use crate::worker::job as run;
/* 🌏 */ pub fn apply<T>(v: T)
    requires ready { specs.Ready v }
    ensures { specs.Done v }
{ run(); prove! { proofs.demo-goal }; }
struct S;
impl S { fn get(&self) {} fn use_it(&self) { self.get(); } }
"""
SPECS = """mod _ {A : Type 0} where
  abbrev pub Ready : A → Type 0
  Ready x = A
  pub Done : A → Type 0
  Done x = Ready x
"""
PROOFS = """from Rattle.pkg.specs use Ready
mod proofs {𝓁} where
pub demo-goal : Ready
demo-goal = Ready
"""
SOURCES = {"pkg/src/lib.rt": SOURCE, "pkg/src/worker.rt": "pub fn job() {}",
           "pkg/specs/Lib.antt": SPECS, "pkg/proofs/Lib.antt": PROOFS}


class Rattle(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Rebuild in reversed input order and compare graph and index bytes after each edit."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def graph(self):
        """Require a single synthetic module per file in both basic and semantic modes."""
        graph = invoke(stream.BINARY, "export", self.snapshot)
        for provider in graph["metadata"]["providers"].values():
            self.assertEqual(provider["errors"], 0)
        anchors = [n["file"] for n in graph["nodes"] if n["kind"] == "module" and n["name"] == n["file"]]
        self.assertCountEqual(anchors, self.files)
        return graph

    def edges(self):
        """Keep every call site and check isolation of identical names in sibling packages."""
        graph = self.graph()
        nodes = {n["id"]: n for n in graph["nodes"]}
        result = []
        for edge in graph["links"]:
            a, b = nodes[edge["source"]], nodes[edge["target"]]
            self.assertEqual(a["file"].split("/")[0], b["file"].split("/")[0])
            result.append((a["name"], edge["relation"], b["name"]))
        return result

    def test_native(self):
        """Explicit imports, receiver calls and contracts also work without optional modes."""
        self.flags = []
        self.step(SOURCES)
        graph = self.graph()
        self.assertEqual(graph["metadata"]["providers"], {"native-rattle": {"files": 2, "errors": 0},
                                                          "native-antt": {"files": 2, "errors": 0}})
        apply = next(n for n in graph["nodes"] if n["name"] == "apply")
        self.assertEqual((apply["line"], apply["column"]), (3, column(SOURCE.splitlines()[2], "apply")))
        edges = self.edges()
        for edge in [("worker", "includes", "pkg/src/worker.rt"), ("run", "uses", "job"),
                     ("apply", "contains", "requires"), ("apply", "contains", "prove!"),
                     ("requires", "uses", "Ready"), ("ensures", "uses", "Done"),
                     ("Done", "uses", "Ready"), ("prove!", "uses", "demo-goal"),
                     ("demo-goal", "uses", "Ready"), ("Rattle.pkg.specs", "includes", "pkg/specs/Lib.antt")]:
            self.assertIn(edge, edges)
        self.assertCountEqual([e for e in edges if e[1] == "calls"],
                              [("apply", "calls", "job"), ("use_it", "calls", "get")])

    def test_delta(self):
        """A removed or renamed dependency must not rebind to another crate."""
        self.flags += ["--infer"]
        files = dict(SOURCES)
        files.update({path.replace("pkg/", "other/"): text.replace("Rattle.pkg.", "Rattle.other.")
                      for path, text in SOURCES.items()})
        self.step(files)
        archive = self.root / "modules.cta"
        invoke(stream.BINARY, "pack", self.snapshot, archive)
        self.assertEqual(self.edges().count(("requires", "uses", "Ready")), 2)
        for change, ready, calls in [({"pkg/specs/Lib.antt": SPECS.replace("Ready", "Start")}, 1, 2),
                                     ({"pkg/src/worker.rt": None}, 1, 1),
                                     ({"pkg/specs/Lib.antt": SPECS}, 2, 1)]:
            invoke(stream.BINARY, "archive-update", archive, data=b"".join(frames(change)))
            result = self.step(change)
            self.assertLessEqual(result["parsed"], 1)
            self.assertTrue(invoke(stream.BINARY, "verify", archive)["verified"])
            self.assertEqual(self.graph(), invoke(stream.BINARY, "export", archive))
            edges = self.edges()
            self.assertEqual(edges.count(("requires", "uses", "Ready")), ready)
            self.assertEqual(edges.count(("apply", "calls", "job")), calls)

    def test_literals(self):
        """Ignore nested comments and literal bodies in each lexical mode, including embedded AnTT."""
        self.step({"pkg/src/lib.rt": '''/* /* } */ fn Hidden() {} */
fn invoke(/* secret42 */ f: F) requires { {- } secret42 -} specs.Ready -- }
} { let s = r#"fn Hidden() { secret42 }"#; f(); } // Hidden()
fn f() {}''',
                   "pkg/specs/Lib.antt": '''{- {- nested -} pub Hidden : X -}
-- pub Hidden : secret42
pub Ready : Type 0
Ready = "secret42"
'''})
        graph = self.graph()
        for name in ("Hidden", "secret42"):
            self.assertNotIn(name, json.dumps(graph))
            for payload in rows(self.snapshot):
                self.assertNotIn(name.encode(), payload)
        edges = self.edges()
        self.assertIn(("requires", "uses", "Ready"), edges)
        self.assertNotIn(("invoke", "calls", "f"), edges)

    def test_impact(self):
        """Reach the owner through contracts and stop at the crate boundary."""
        self.step({**SOURCES, "other/src/lib.rt": SOURCE, "other/specs/Lib.antt": SPECS})
        report = invoke(stream.BINARY, "impact", self.snapshot, "--node", "pkg/specs/Lib.antt:2:14")
        self.assertEqual(report["status"], "complete")
        self.assertTrue(all(row["file"].startswith("pkg/") for row in report["rows"]))
        depths = {row["name"]: row["depth"] for row in report["rows"]}
        self.assertEqual(depths["requires"], 1)
        self.assertEqual(depths["apply"], 2)
        self.assertEqual(depths["demo-goal"], 1)

    def test_scope(self):
        """A ghost alias and a local variable have different scopes from a runtime function."""
        self.step({"pkg/src/lib.rt": """ghost { from Rattle.pkg.specs use Ready as Valid };
fn check() {}
fn call() requires { Valid }
{
    { let check = check(); check(); }
    check();
}""", "pkg/specs/Lib.antt": SPECS})
        edges = self.edges()
        self.assertIn(("requires", "uses", "Ready"), edges)
        self.assertEqual(edges.count(("call", "calls", "check")), 2)
        sites = [(e["line"], e["column"]) for e in self.graph()["links"] if e["relation"] == "calls"]
        self.assertCountEqual(sites, [(5, 19), (6, 5)])

    def test_antt_exports(self):
        """Follow a re-export, preserve type members and respect private declarations."""
        self.step({"pkg/specs/Types.antt": """pub data State : Type 0 where
  idle : State
pub record Event : Type 0 where
  pub value : State
  hidden : State
""", "pkg/specs/Lib.antt": "pub from Rattle.pkg.specs.Types use State as Status",
                   "pkg/src/lib.rt": """fn f()
    requires { specs.Status }
    ensures { specs.Types.Event.value }
    panics_only_if { specs.Types.Event.hidden }
{}"""})
        kinds = {(n["kind"], n["name"]) for n in self.graph()["nodes"]}
        for item in [("antt-data", "State"), ("antt-constructor", "idle"), ("antt-record", "Event"),
                     ("antt-field", "value"), ("antt-field", "hidden"), ("antt-reexport", "Status")]:
            self.assertIn(item, kinds)
        edges = self.edges()
        self.assertIn(("requires", "uses", "Status"), edges)
        self.assertIn(("Status", "uses", "State"), edges)
        self.assertIn(("ensures", "uses", "value"), edges)
        self.assertNotIn(("panics_only_if", "uses", "hidden"), edges)

    def test_private_modules(self):
        """A visibility-only edit must rebind unchanged users of a private file."""
        self.step(checks.NESTED)
        for files, visible in [(checks.HIDDEN, False), (checks.NESTED, True)]:
            self.step({checks.API: files[checks.API]})
            edges = self.edges()
            self.assertEqual(("state", "uses", "on") in edges, visible)
            self.assertEqual(("state", "uses", "Flag") in edges, visible)
            self.assertEqual(self.graph()["metadata"]["unresolved"], 0 if visible else 4)

    def test_antt_namespaces(self):
        """Use actual lemma and invariant roots, preserving qualified constructors and field names."""
        lemma = "pub data A : Type 0 where\n  yes : A\npub data B : Type 0 where\n  yes : B"
        self.step({"pkg/lemmas/Test.antt": lemma, "other/lemmas/Test.antt": lemma,
                   "pkg/proofs/Invariants.antt": "pub mod Valid",
                   "pkg/proofs/Invariants/Valid.antt": "pub bound : Type 0",
                   "pkg/proofs/Lib.antt": """from Rattle.pkg.specs.Lemmas.Test use B as Status
from Rattle.pkg.crate.invariants.Valid use bound
pub record Link : Type 0 where
  pub from : Status
pub ruleset local = bound
pub chosen : Status
chosen = Status.yes
"""})
        graph = self.graph()
        self.assertEqual(graph["metadata"]["unresolved"], 0)
        self.assertIn(("local", "uses", "bound"), self.edges())
        self.assertIn(("Link", "contains", "from"), self.edges())
        nodes = {node["id"]: node for node in graph["nodes"]}
        target = [nodes[e["target"]]["line"] for e in graph["links"]
                  if nodes[e["source"]]["name"]=="chosen" and nodes[e["target"]]["name"]=="yes"]
        self.assertEqual(target, [4])
        self.step({"pkg/lemmas/Test.antt": lemma.replace("yes : B", "other : B")})
        self.assertNotIn(("chosen", "uses", "yes"), self.edges())

    def test_invalid_and_repair(self):
        """Discard partial facts from malformed inputs, then restore them through update."""
        self.step({"pkg/src/lib.rt": "fn old() {} fn broken() {",
                   "pkg/specs/Lib.antt": "pub Old : Type 0\n{- incomplete",
                   "pkg/src/worker.rt": "fn ok() {}"})
        graph = invoke(stream.BINARY, "export", self.snapshot)
        for provider in ("native-rattle", "native-antt"):
            self.assertEqual(graph["metadata"]["providers"][provider]["errors"], 1)
        self.assertFalse({"old", "Old", "broken"} & {n["name"] for n in graph["nodes"]})
        self.step({"pkg/src/lib.rt": SOURCE, "pkg/specs/Lib.antt": SPECS})
        self.assertIn(("requires", "uses", "Ready"), self.edges())


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
