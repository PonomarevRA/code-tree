"""Check lexical single-use counts and the exact recorded uses closure."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from stream import frames, invoke


SOURCE = """axiom seed : True
lemma fork : True := seed
theorem repeated : True := seed
lemma just : True := fork
lemma shared : True := fork
def via : True := shared
theorem result : True := by
  have a := repeated
  have b := just
  have c := via
  exact repeated
theorem outside : True := shared
lemma after : True := result
"""


class ProofSlice(unittest.TestCase):
    """Exercise the installed command without a name index or source checkout."""

    def setUp(self):
        """Give each immutable graph an isolated destination."""
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.folder = Path(temporary.name)
        self.snapshot = self.folder / "snapshot"

    def build(self, files):
        """Publish the path-to-source mapping through the segmented stream writer."""
        invoke(CLI, "stream", self.snapshot, "--semantic", "--incremental", "--segmented",
               data=b"".join(frames(files)))

    def report(self, *args):
        """Read one report using the supplied selector and options."""
        return invoke(CLI, "proof-slice", self.snapshot, *args)

    def assert_closure(self, report):
        """Compare a complete report with breadth-first reachability on export."""
        self.assertTrue(report["complete"])
        self.assertFalse(report["detailsTruncated"])
        graph = invoke(CLI, "export", self.snapshot)
        rows = {node["id"]: [] for node in graph["nodes"]}
        for link in graph["links"]:
            if link["relation"] == "uses":
                rows[link["source"]].append(link)

        frontier = [report["target"]["id"]]
        visited = set(frontier)
        links = []
        for source in frontier:
            for edge in rows[source]:
                links.append({field: edge[field] for field in ("source", "target", "line", "column")})
                if edge["target"] not in visited:
                    frontier.append(edge["target"])
                    visited.add(edge["target"])
        self.assertEqual(report["nodeCount"], len(visited))
        self.assertCountEqual([n["id"] for n in report["nodes"]], visited)
        self.assertEqual(report["usesSites"], len(links))
        self.assertCountEqual(report["links"], links)
        unresolved = []
        for node in graph["nodes"]:
            if node["id"] in visited:
                for site in node.get("unresolved", []):
                    unresolved.append(dict(site, source=node["id"]))
        self.assertEqual(report["unresolvedSites"], len(unresolved))
        self.assertCountEqual(report["unresolved"], unresolved)

    def test_sites_and_users(self):
        """Count two references by one declaration and external users separately."""
        self.build({"Test.lean": SOURCE})
        scan = self.report()
        self.assertEqual(scan["scope"], "snapshot")
        self.assertIsNone(scan["target"])
        self.assertIsNone(scan["hasCycle"])
        self.assertEqual(scan["nodes"], [])
        self.assertEqual(scan["links"], [])
        report = self.report("result")
        self.assertEqual(report["scope"], "slice")
        self.assertEqual(report["relation"], "uses")
        self.assertFalse(report["hasCycle"])
        self.assert_closure(report)
        nodes = {n["name"]: n for n in report["nodes"]}
        self.assertEqual(set(nodes), {"seed", "fork", "just", "shared", "via", "result", "repeated"})
        for name, expected in (("fork", (2, 2, 2, 2)), ("repeated", (2, 1, 2, 1)),
                               ("shared", (1, 1, 2, 2)), ("result", (0, 0, 1, 1))):
            node = nodes[name]
            self.assertEqual((node["sites"], node["users"], node["snapshotSites"], node["snapshotUsers"]),
                             expected)
        for data, expected in ((scan, {"just", "result"}), (report, {"just", "shared"})):
            singles = data["singleUse"]
            self.assertEqual((singles["oneSite"], singles["oneUser"], singles["oneUserMultipleSites"]),
                             (2, 3, 1))
            self.assertEqual({e["lemma"]["name"] for e in singles["examples"]}, expected)
        for example in report["singleUse"]["examples"]:
            lemma = example["lemma"]
            self.assertEqual(lemma["id"], f'{lemma["file"]}:{lemma["line"]}:{lemma["column"]}')
            self.assertEqual(example["snapshotSites"], nodes[lemma["name"]]["snapshotSites"])
            self.assertIn(dict(source=example["user"]["id"], target=lemma["id"],
                               line=example["line"], column=example["column"]), report["links"])
        self.assertEqual(report, self.report(report["target"]["id"]))
        archive = self.folder / "snapshot.cta"
        invoke(CLI, "pack", self.snapshot, archive)
        self.assertEqual(report, invoke(CLI, "proof-slice", archive, "result"))
        self.assertEqual(scan, invoke(CLI, "proof-slice", archive))

    def test_unresolved_and_ambiguous(self):
        """A duplicate declaration needs a location. Missing edges remain on their caller."""
        self.build({"A.lean": "theorem same : True := trivial",
                    "B.lean": "theorem same : True := trivial",
                    "X.lean": "import A\nimport B\nlemma amb : True := same\n"
                              "def miss := A.absent\ntheorem result : True := amb"})
        report = self.report("result")
        self.assert_closure(report)
        self.assertEqual((report["nodeCount"], report["unresolvedSites"]), (2, 1))
        self.assertEqual(report["unresolved"][0]["reason"], "ambiguous")
        self.assertEqual(self.report("miss")["unresolved"][0]["name"], "A.absent")
        self.assertEqual(self.report()["unresolvedSites"], 2)
        child = subprocess.run([CLI, "proof-slice", self.snapshot, "same"],
                               capture_output=True, timeout=10)
        self.assertEqual(child.returncode, 1)
        self.assertFalse(child.stdout)
        self.assertIn(b"ambiguous", child.stderr)
        self.assertIn(b"file:line:column", child.stderr)
        isolated = self.report("B.lean:1:9")
        self.assertEqual((isolated["nodeCount"], isolated["usesSites"]), (1, 0))
        self.assert_closure(isolated)

    def test_cycles(self):
        """Preserve self and parallel uses. A contains link cannot add a vertex."""
        subprocess.run([CLI.with_name("redundancy-fixture"), self.snapshot], check=True, timeout=10)
        report = self.report("graph:1:1")
        self.assert_closure(report)
        self.assertTrue(report["hasCycle"])
        self.assertEqual((report["nodeCount"], report["selfSites"], report["usesSites"]), (2, 3, 5))
        self.assertEqual(report["singleUse"]["oneSite"], 0)
        self.assertTrue(self.report("graph:1:1", "--budget", "1")["hasCycle"])
        self.assert_closure(self.report("graph:3:1"))

    def test_limits(self):
        """Truncating examples preserves counts. A partial scan cannot prove uniqueness."""
        self.build({"Test.lean": SOURCE})
        for args in ([], ["result"]):
            full = self.report(*args)
            limited = self.report(*args, "--limit", "1")
            self.assertTrue(limited["singleUse"]["examplesTruncated"])
            self.assertEqual(limited["singleUse"]["oneSite"], full["singleUse"]["oneSite"])
            self.assertEqual(limited["detailsTruncated"], bool(args))
            self.assertEqual(limited["nodes"], full["nodes"][:1])
            self.assertEqual(limited["links"], full["links"][:1])
            partial = self.report(*args, "--budget", str(full["probes"] - 1))
            self.assertFalse(partial["complete"])
            self.assertEqual(partial["probes"], full["probes"] - 1)
            self.assertIsNone(partial["singleUse"])
            self.assertIsNone(partial["hasCycle"])
            for node in partial["nodes"]:
                self.assertIsNone(node["sites"])
                self.assertIsNone(node["users"])
                self.assertIsInstance(node["snapshotSites"], int)
            exact = self.report(*args, "--budget", str(full["probes"]))
            self.assertEqual(exact, dict(full, budget=full["probes"]))

    def test_depth(self):
        """Walk a long chain of definitions without counting them as intermediate lemmas."""
        size = 5000
        definitions = ["def d0 := 0"]
        for i in range(1, size):
            definitions.append(f"def d{i} := d{i - 1}")
        self.build({"Chain.lean": "\n".join(definitions)})
        report = self.report(f"d{size - 1}", "--limit", "1000000")
        self.assertEqual((report["nodeCount"], report["usesSites"]), (size, size - 1))
        self.assertFalse(report["detailsTruncated"])
        self.assertFalse(report["hasCycle"])
        self.assertEqual(report["singleUse"]["oneSite"], 0)

    def test_empty_and_invalid(self):
        """Allow empty scans and reject invalid keys, missing values or repeated flags."""
        invoke(CLI, "stream", self.snapshot, data=b"".join(frames({"empty.py": ""})))
        report = self.report()
        self.assertEqual((report["nodeCount"], report["singleUse"]["oneUser"]), (0, 0))
        for args in (["missing"], [""], ["bad:1"], ["unknown:4:2"], ["a", "b"],
                     ["--limit"], ["--limit", "0"], ["--limit", "1000001"], ["--bad", "1"],
                     ["--budget", "0"], ["--budget", "-1"], ["--budget", "4294967296"],
                     ["--limit", "1", "--limit", "2"], ["--budget", "1", "--budget", "2"]):
            with self.subTest(args=args):
                invoke(CLI, "proof-slice", self.snapshot, *args, fail=True)


if __name__ == "__main__":
    CLI = Path(sys.argv.pop(1)).resolve()
    unittest.main()
