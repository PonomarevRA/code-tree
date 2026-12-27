"""Check structural candidates against the exported graph and explicit Lean cases."""
from collections import defaultdict
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from stream import frames, invoke


class Redundancy(unittest.TestCase):
    def setUp(self):
        """Keep each immutable test snapshot in its own temporary directory."""
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.snapshot = self.root / "graph"

    def report(self, *options):
        """Read the sample and counts together for the current graph."""
        return invoke(CLI, "redundancy", self.snapshot, *options)

    def build(self, text):
        """Build a segmented Lean graph so non-uses relations are also present."""
        invoke(CLI, "stream", self.snapshot, "--semantic", "--incremental", "--segmented",
               data=b"".join(frames({"Sample.lean": text})))

    def test_lean(self):
        """Two intermediates and a duplicate use still witness only one edge per source."""
        self.build("""def target := 1
def via := target
def other := target
def start := via + target + other + target
def twin := other + via + target
def distinct := start + target""")
        full = self.report()
        self.assertEqual(full["uniqueEdges"], 10)
        self.assertEqual(full["duplicateSites"], 1)
        self.assertEqual(full["twoHop"]["edges"], 3)
        self.assertEqual(full["repeatedSets"]["groups"], 1)
        sample = full["repeatedSets"]["examples"][0]
        self.assertCountEqual([s["name"] for s in sample["sources"]], ["start", "twin"])
        self.assertCountEqual([t["name"] for t in sample["targets"]], ["via", "target", "other"])
        self.assertFalse(sample["targetsTruncated"])
        archive = self.root / "graph.cta"
        invoke(CLI, "pack", self.snapshot, archive)
        self.assertEqual(invoke(CLI, "redundancy", archive), full)

    def test_depth(self):
        """Three hops and two equal singleton rows fall outside both categories."""
        self.build("""def dest := 1
def near := dest
def far := near
def root := far + dest
def another := dest""")
        report = self.report()
        self.assertEqual(report["uniqueEdges"], 5)
        self.assertTrue(report["twoHop"]["complete"])
        self.assertEqual(report["twoHop"]["edges"], 0)
        self.assertEqual(report["repeatedSets"]["groups"], 0)

    def test_cycles(self):
        """Compare every witness to an independent set intersection on exported IDs."""
        subprocess.run([FIXTURE, self.snapshot], check=True, timeout=10)
        report = self.report()
        self.assertEqual(report["usesSites"], 18)
        self.assertEqual(report["selfSites"], 3)
        self.assertEqual(report["duplicateSites"], 1)
        self.assertEqual(report["unresolvedSites"], 1)
        graph = invoke(CLI, "export", self.snapshot)
        rows = {node["id"]: set() for node in graph["nodes"]}
        for link in graph["links"]:
            if link["relation"] == "uses" and link["source"] != link["target"]:
                rows[link["source"]].add(link["target"])
        self.assertEqual(report["uniqueEdges"], sum(map(len, rows.values())))
        paths = {}
        groups = defaultdict(set)
        for source, targets in rows.items():
            for target in targets:
                via = {b for b in targets if target in rows[b]}
                if via:
                    paths[source, target] = via
            if len(targets) >= 2:
                groups[frozenset(targets)].add(source)
        hits = report["twoHop"]
        self.assertTrue(hits["complete"])
        self.assertEqual(hits["edges"], len(paths))
        for hit in hits["examples"]:
            key = hit["source"]["id"], hit["target"]["id"]
            self.assertIn(hit["via"]["id"], paths.pop(key))
        self.assertFalse(paths)
        repeated = report["repeatedSets"]
        self.assertEqual((repeated["groups"], repeated["sources"]), (2, 5))
        for group in repeated["examples"]:
            targets = frozenset(t["id"] for t in group["targets"])
            sources = {s["id"] for s in group["sources"]}
            self.assertEqual(len(sources), 2)
            self.assertLessEqual(sources, groups[targets])
            self.assertEqual(group["sourceCount"], len(groups.pop(targets)))
        self.assertTrue(all(len(sources) == 1 for sources in groups.values()))

    def test_limits(self):
        """Budget exhaustion preserves proven cases and cannot truncate exact groups."""
        subprocess.run([FIXTURE, self.snapshot], check=True, timeout=10)
        full = self.report()
        limited = self.report("--limit", "1")
        for section in ("twoHop", "repeatedSets"):
            self.assertTrue(limited[section]["examplesTruncated"])
            self.assertEqual(limited[section]["examples"], full[section]["examples"][:1])
            for key, count in full[section].items():
                if key not in ("examples", "examplesTruncated"):
                    self.assertEqual(limited[section][key], count)
        partial = self.report("--budget", "1", "--limit", "1")
        self.assertFalse(partial["twoHop"]["complete"])
        self.assertEqual(partial["twoHop"]["probes"], 1)
        self.assertEqual(partial["twoHop"]["examples"], limited["twoHop"]["examples"])
        self.assertEqual(partial["repeatedSets"], limited["repeatedSets"])
        exact = self.report("--budget", str(full["twoHop"]["probes"]))
        self.assertTrue(exact["twoHop"]["complete"])
        self.assertEqual(exact["twoHop"]["edges"], full["twoHop"]["edges"])

    def test_long_sets(self):
        """A mismatch after the preview boundary still distinguishes two exact sets."""
        terms = [f"t{i}" for i in range(19)]
        definitions = [f"def {name} := 1" for name in terms]
        definitions.append("def left := " + " + ".join(terms[:-1]))
        definitions.append("def right := " + " + ".join(reversed(terms[:-1])))
        definitions.append("def differs := " + " + ".join(terms[:17] + terms[-1:]))
        self.build("\n".join(definitions))
        sets = self.report()["repeatedSets"]
        self.assertEqual((sets["groups"], sets["sources"]), (1, 2))
        group = sets["examples"][0]
        self.assertTrue(group["targetsTruncated"])
        self.assertEqual((len(group["targets"]), group["targetCount"]), (16, 18))

    def test_empty_and_errors(self):
        """An empty graph succeeds. Malformed controls and repeated flags fail."""
        invoke(CLI, "stream", self.snapshot, data=b"".join(frames({"empty.py": ""})))
        report = self.report()
        self.assertEqual(report["nodes"], 0)
        self.assertTrue(report["twoHop"]["complete"])
        self.assertEqual(report["twoHop"]["edges"], 0)
        self.assertEqual(report["repeatedSets"]["groups"], 0)
        for args in (["--limit"], ["--limit", "0"], ["--limit", "10001"], ["--other", "1"],
                     ["--budget", "-1"], ["--budget", "0"], ["--budget", "4294967296"],
                     ["--limit", "1", "--limit", "2"], ["--budget", "1", "--budget", "2"]):
            with self.subTest(args=args):
                invoke(CLI, "redundancy", self.snapshot, *args, fail=True)


if __name__ == "__main__":
    CLI, FIXTURE = sys.argv[1:3]
    del sys.argv[1:3]
    unittest.main()
