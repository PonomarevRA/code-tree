"""Check typed uses matches and Lean proof paths against the public export."""
from collections import defaultdict
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from stream import frames, invoke


PROOFS = """axiom base : True
lemma stepA : True := by exact base
theorem stepB : True := by exact base
theorem rootA : True := by exact stepA
lemma rootB : True := by exact stepB
"""


class Motifs(unittest.TestCase):
    def setUp(self):
        """Use a fresh segmented snapshot for each case."""
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.snapshot = Path(folder.name) / "graph"

    def build(self, source):
        """Build Lean declarations through the CLI, retaining an independent uses index."""
        invoke(CLI, "stream", self.snapshot, "--semantic", "--incremental", "--segmented",
               data=b"".join(frames({"Proof.lean": source})))
        self.read_export()

    def read_export(self):
        """Index the complete resolved uses relation, independent of the command."""
        graph = invoke(CLI, "export", self.snapshot)
        self.nodes = {node["id"]: node for node in graph["nodes"]}
        self.rows = defaultdict(set)
        for link in graph["links"]:
            if link["relation"] == "uses" and link["source"] != link["target"]:
                self.rows[link["source"]].add(link["target"])

    def report(self, *args):
        """Return one parsed JSON response with the requested controls."""
        return invoke(CLI, "motifs", self.snapshot, *args)

    def check_shapes(self, report):
        """
        Reconstruct each reported neighborhood from the public export.

        Expand one frontier per hop, retaining even edges to known vertices.
        """
        self.assertEqual(report["uniqueEdges"], sum(map(len, self.rows.values())))
        for group in report["similarSubgraphs"]["examples"]:
            left, right = group["examples"]
            self.assertEqual(left["edges"], right["edges"])
            self.assertEqual([v["kind"] for v in left["nodes"]],
                             [v["kind"] for v in right["nodes"]])
            self.assertNotEqual(left["nodes"][0]["id"], right["nodes"][0]["id"])
            for sample in (left, right):
                ids = [node["id"] for node in sample["nodes"]]
                for node in sample["nodes"]:
                    for field in ("name", "file", "kind", "line"):
                        self.assertEqual(node[field], self.nodes[node["id"]][field])
                self.assertEqual(len(set(ids)), group["nodeCount"])
                self.assertEqual(len(sample["edges"]), group["edgeCount"])
                actual = {(ids[a], ids[b]) for a, b in sample["edges"]}
                frontier = seen = {ids[0]}
                expected = set()
                radius = 0
                for step in range(1, report["depth"] + 1):
                    edges = {(a, b) for a in frontier for b in self.rows[a]}
                    expected.update(edges)
                    frontier = {b for _, b in edges} - seen
                    if not frontier:
                        break
                    radius = step
                    seen = seen | frontier
                self.assertEqual(set(ids), seen)
                self.assertEqual(actual, expected)
                if report["depth"] > 2:
                    self.assertEqual(group["radius"], radius)

    def graph_fixture(self, count, edges):
        """
        Publish count homonymous theorems linked by explicit zero-based edges.
        """
        fixture = Path(CLI).with_name("motifs-fixture")
        if not fixture.is_file():
            self.skipTest("Build make test-motifs for the native fixture")
        payload = [str(count)] + [f"{a} {b}" for a, b in edges]
        subprocess.run([fixture, self.snapshot], input="\n".join(payload),
                       text=True, check=True, timeout=10)
        self.read_export()

    def check_chains(self, report):
        """
        Enumerate short simple paths forward on small all-theorem fixtures.

        Check every degree vector, witness, group and count against export.
        """
        depth = report["depth"]
        incoming = defaultdict(set)
        for a, row in self.rows.items():
            for b in row:
                incoming[b].add(a)
        paths = [(node,) for node in self.nodes]
        for _ in range(depth):
            paths = [path + (node,) for path in paths
                     for node in self.rows[path[-1]] if node not in path]
        buckets = defaultdict(set)
        for path in paths:
            if len(incoming[path[-1]]) >= 2:
                degrees = tuple(len(self.rows[a]) for a in path[:-1])
                buckets[path[-1], degrees].add(path)
        section = report["proofChains"]
        self.assertTrue(section["complete"])
        self.assertFalse(section["examplesTruncated"])
        self.assertEqual(section["candidatePaths"], sum(map(len, buckets.values())))
        matches = {}
        for key, paths in buckets.items():
            if any(a[0] != b[0] and a[-2] != b[-2] for a in paths for b in paths):
                matches[key] = paths
        self.assertEqual(section["groups"], len(matches))
        self.assertEqual(section["paths"], sum(map(len, matches.values())))
        for group in section["examples"]:
            left, right = [tuple(v["id"] for v in p) for p in group["examples"]]
            paths = matches.pop((left[-1], tuple(group["degrees"])))
            self.assertEqual(group["pathCount"], len(paths))
            self.assertIn(left, paths)
            self.assertIn(right, paths)
            self.assertNotEqual(left[0], right[0])
            self.assertNotEqual(left[-2], right[-2])
        self.assertFalse(matches)

    def test_rename_and_sharing(self):
        """Rename every role and swap siblings, preserving shared vs separate leaves."""
        self.build("""def p := 1
def q := 2
def a := p + q
def b := q
def left (x : Nat) := a + b + x + b
def y := 1
def z := 2
def d := y
def c := z + y
def right (renamed : Nat) := d + c + renamed
def e := p + q
def f := z
def copies := e + f
theorem different : True := by
  have _ := a
  have _ := b
  trivial
""")
        report = self.report()
        self.check_shapes(report)
        self.assertEqual(report["duplicateSites"], 1)
        group = report["similarSubgraphs"]["examples"][0]
        names = [s["nodes"][0]["name"] for s in group["examples"]]
        self.assertCountEqual(names, ["left", "right"])
        self.assertEqual((group["sourceCount"], group["nodeCount"], group["edgeCount"]), (2, 5, 5))
        self.assertEqual(report["proofChains"]["groups"], 0)

    def test_topology(self):
        """Equal sizes, kinds, degrees and leaf counts still differ by who shares a leaf."""
        self.build("""def p := 1
def q := 1
def r := 1
def a := p + q
def b := q + r
def c := p
def root := a + b + c
def x := r
def y := q + r
def z := p + q
def twin := x + y + z
def triple := q
def other := a + b + triple
""")
        report = self.report()
        self.check_shapes(report)
        group = report["similarSubgraphs"]["examples"][0]
        self.assertEqual((group["sourceCount"], group["nodeCount"]), (2, 7))
        self.assertCountEqual([s["nodes"][0]["name"] for s in group["examples"]], ["root", "twin"])

    def test_cycles_and_unresolved(self):
        """Check homonyms and cross edges in the existing source-independent multigraph."""
        fixture = Path(CLI).with_name("redundancy-fixture")
        if not fixture.is_file():
            self.skipTest("Build make test-motifs for the optional native fixture")
        subprocess.run([fixture, self.snapshot], check=True, timeout=10)
        self.read_export()
        report = self.report()
        self.assertEqual((report["selfSites"], report["duplicateSites"], report["unresolvedSites"]),
                         (3, 1, 1))
        shapes = report["similarSubgraphs"]
        self.assertEqual((shapes["groups"], shapes["sources"]), (2, 6))
        self.check_shapes(report)

    def test_common_terminal(self):
        """Check both distinct witnesses and their common terminal, including archive replay."""
        self.build(PROOFS)
        report = self.report()
        self.check_shapes(report)
        chains = report["proofChains"]
        self.assertEqual((chains["groups"], chains["paths"]), (1, 2))
        sample = chains["examples"][0]
        self.assertEqual((sample["sourceDegree"], sample["viaDegree"]), (1, 1))
        left, right = sample["examples"]
        self.assertNotEqual(left[0]["id"], right[0]["id"])
        self.assertNotEqual(left[1]["id"], right[1]["id"])
        self.assertEqual(left[2]["id"], right[2]["id"])
        for root, via, end in (left, right):
            self.assertIn(via["id"], self.rows[root["id"]])
            self.assertIn(end["id"], self.rows[via["id"]])
        packed = self.snapshot.parent / "graph.cta"
        invoke(CLI, "pack", self.snapshot, packed)
        self.assertEqual(invoke(CLI, "motifs", packed), report)

    def test_distinct_pairs(self):
        """The first path can share a root or an intermediate with every other path."""
        self.build("""theorem fixed : True := by trivial
theorem viaA : True := by exact fixed
theorem viaB : True := by exact fixed
theorem filler : True := by trivial
theorem first : True := by
  have _ := viaA
  exact viaB
theorem second : True := by
  have _ := filler
  exact viaA
""")
        group = self.report()["proofChains"]["examples"][0]
        self.assertEqual(group["pathCount"], 3)
        self.assertCountEqual([(row[0]["name"], row[1]["name"]) for row in group["examples"]],
                              [("first", "viaB"), ("second", "viaA")])

    def test_chain_exclusions(self):
        """Reused intermediate, repeated root, different endpoint or degree cannot qualify."""
        self.build("""axiom t : True
axiom u : True
theorem a : True := by exact t
theorem b : True := by exact t
theorem c : True := by exact u
theorem one : True := by exact a
theorem two : True := by exact a
theorem three : True := by exact c
theorem both : True := by
  have _ := a
  exact b
""")
        chains = self.report()["proofChains"]
        self.assertEqual(chains["candidatePaths"], 4)
        self.assertEqual(chains["groups"], 0)

    def test_limits(self):
        """A display cap changes only samples. Exhaustion preserves complete witnesses."""
        self.build(PROOFS + """axiom finalT : True
lemma nextA : True := by exact finalT
theorem nextB : True := by exact finalT
theorem startA : True := by exact nextA
lemma startB : True := by exact nextB
def branch := 1
def leaf := 2
def twin := branch + leaf
def again := branch + leaf
""")
        full = self.report()
        self.assertTrue(full["complete"])
        small = self.report("--limit", "1")
        for section in ("similarSubgraphs", "proofChains"):
            self.assertTrue(small[section]["examplesTruncated"])
            self.assertEqual(small[section]["examples"], full[section]["examples"][:1])
            self.assertEqual(small[section]["groups"], full[section]["groups"])
        tiny = self.report("--budget", "1")
        self.assertFalse(tiny["complete"])
        self.assertFalse(tiny["similarSubgraphs"]["complete"])
        self.assertEqual(tiny["probes"], 1)
        prefix = self.report("--budget", str(full["probes"] - 1))
        self.assertTrue(prefix["similarSubgraphs"]["complete"])
        self.assertFalse(prefix["proofChains"]["complete"])
        self.assertEqual(prefix["proofChains"]["groups"], 1)
        exact = self.report("--budget", str(full["probes"]))
        self.assertTrue(exact["complete"])
        self.assertEqual(exact["proofChains"], full["proofChains"])

    def test_oversized(self):
        """Neither a wide first row nor a large second row may masquerade as a match."""
        leaves = [f"p{i}" for i in range(64)]
        source = [f"def {name} := 1" for name in leaves]
        source += ["def wide := " + " + ".join(leaves), "def outer := wide", "def nextOne := wide"]
        self.build("\n".join(source))
        result = self.report()["similarSubgraphs"]
        self.assertTrue(result["complete"])
        self.assertEqual((result["oversizedRoots"], result["groups"]), (3, 0))

    def test_exact_bounds(self):
        """Six children and 64 total vertices are admissible. One extra vertex is not."""
        leaves = [f"p{i}" for i in range(63)]
        source = [f"def {name} := 1" for name in leaves]
        source += ["def boundary := " + " + ".join(leaves[:-1]), "def first := boundary",
                   "def second := boundary", "def tooBig := " + " + ".join(leaves),
                   "def extra := tooBig", "def direct := " + " + ".join(leaves[:6]),
                   "def another := " + " + ".join(leaves[-6:])]
        self.build("\n".join(source))
        report = self.report()
        self.check_shapes(report)
        result = report["similarSubgraphs"]
        self.assertEqual(result["oversizedRoots"], 3)
        self.assertEqual([group["nodeCount"] for group in result["examples"]], [64, 7])
        partial = self.report("--budget", str(report["probes"] - 1))["similarSubgraphs"]
        self.assertFalse(partial["complete"])
        self.assertEqual(partial["groups"], 1)

    def test_depths_and_archive(self):
        """
        Match renamed Lean chains at every depth and exclude a different terminal.

        A third chain reaches a distinct axiom with the same declaration kind,
        so the rooted shape is shared while the proof match has only two paths.
        """
        source = ["axiom shared : True", "axiom separate : True"]
        for prefix in ("alpha", "beta", "gamma"):
            end = "separate" if prefix == "gamma" else "shared"
            for i in range(1, 9):
                source.append(f"theorem {prefix}{i} : True := by exact {end}")
                end = f"{prefix}{i}"
        self.build("\n".join(source))
        self.assertEqual(self.report(), self.report("--depth", "2"))
        for depth in range(3, 9):
            report = self.report("--depth", str(depth))
            self.assertTrue(report["complete"])
            self.assertEqual(report["depth"], depth)
            self.check_shapes(report)
            section = report["proofChains"]
            self.assertEqual((section["groups"], section["paths"]), (1, 2))
            group = section["examples"][0]
            self.assertEqual(group["degrees"], [1] * depth)
            names = [[v["name"] for v in p] for p in group["examples"]]
            expected = [[f"{prefix}{i}" for i in range(depth, 0, -1)] + ["shared"]
                        for prefix in ("alpha", "beta")]
            self.assertCountEqual(names, expected)
        shape = report["similarSubgraphs"]["examples"][0]
        self.assertEqual((shape["sourceCount"], shape["radius"], shape["nodeCount"]), (3, 8, 9))
        packed = self.snapshot.parent / "deep.cta"
        invoke(CLI, "pack", self.snapshot, packed)
        self.assertEqual(invoke(CLI, "motifs", packed, "--depth", "8"), report)

    def test_deep_topology_and_cycles(self):
        """
        Distinguish branch sharing at hop three despite equal degrees and counts.

        The second copy has a different ID order. All three graphs contain
        self references, duplicate sites and a cycle crossing the fourth hop.
        """
        edges = []
        for start in (0, 9, 18):
            ids = list(range(start, start + 9))
            if start == 9:
                ids = [9, 11, 10, 16, 14, 15, 17, 12, 13]
            pairs = [(0, 1), (0, 2), (1, 3), (1, 4), (2, 5), (2, 6),
                     (3, 7), (6, 8), (6, 8), (7, 0), (8, 0), (1, 1)]
            pairs += [(4, 8), (5, 7)] if start == 18 else [(4, 7), (5, 8)]
            edges.extend((ids[a], ids[b]) for a, b in pairs)
        self.graph_fixture(27, edges)
        shallow = self.report()["similarSubgraphs"]["examples"][0]
        self.assertEqual((shallow["nodeCount"], shallow["sourceCount"]), (7, 3))
        for depth in (3, 4, 8):
            report = self.report("--depth", str(depth), "--limit", "500")
            self.assertEqual((report["selfSites"], report["duplicateSites"]), (3, 3))
            self.check_shapes(report)
            self.check_chains(report)
            roots = [g for g in report["similarSubgraphs"]["examples"]
                     if g["examples"][0]["nodes"][0]["line"] == 1]
            self.assertEqual(len(roots), 1)
            self.assertEqual(roots[0]["sourceCount"], 2)
            self.assertEqual(roots[0]["edgeCount"], 10 if depth == 3 else 12)

    def test_deep_path_witnesses_and_budget(self):
        """
        Require different sources and final intermediates despite repeated roots.

        One extra path differs in an internal degree, another terminal has
        several paths through just one predecessor. Neither qualifies.
        """
        self.graph_fixture(15, [(1, 0), (2, 0), (3, 1), (4, 1), (5, 2), (6, 3), (6, 5),
                                (7, 4), (7, 8), (9, 1), (9, 10), (11, 9), (11, 12),
                                (13, 14), (10, 14), (12, 13), (8, 13)])
        report = self.report("--depth", "3")
        self.check_shapes(report)
        self.check_chains(report)
        first = report["proofChains"]["examples"][0]
        self.assertEqual((first["pathCount"], first["degrees"]), (3, [2, 1, 1]))
        self.assertEqual(self.report("--depth", "3"), report)
        tiny = self.report("--depth", "3", "--budget", "1")
        self.assertFalse(tiny["similarSubgraphs"]["complete"])
        self.assertEqual(tiny["probes"], 1)
        exact = self.report("--depth", "3", "--budget", str(report["probes"]))
        self.assertEqual(exact["proofChains"], report["proofChains"])
        partial = self.report("--depth", "3", "--budget", str(report["probes"] - 1))
        self.assertFalse(partial["complete"])
        self.assertFalse(partial["proofChains"]["complete"])
        self.assertEqual(partial["probes"], report["probes"] - 1)
        self.assertEqual(partial["chainProbes"] + partial["subgraphProbes"], partial["probes"])

    def test_deep_symmetry_and_last_bit(self):
        """
        Exercise sender 63, two seven-cycles and two fully interchangeable blocks.
        """
        edges = []
        for root in (0, 64):
            edges.append((root, root + 1))
            edges.extend((root + 1, root + i) for i in range(2, 64))
            edges.append((root + 63, root))
        for root in (128, 138, 148, 158):
            edges.append((root, root + 1))
            for i in range(2, 9):
                dest = (i - 1) % 7 + 2 if root < 148 else 9
                edges.extend([(root + 1, root + i), (root + i, root + dest)])
        self.graph_fixture(168, edges)
        result = self.report("--depth", "3")
        self.check_shapes(result)
        shapes = result["similarSubgraphs"]
        self.assertTrue(result["complete"])
        self.assertTrue(shapes["complete"])
        self.assertEqual(shapes["orderLimitedRoots"], 0)
        self.assertTrue(any(group["nodeCount"] == 9 for group in shapes["examples"]))
        self.assertEqual(shapes["examples"][0]["nodeCount"], 64)
        self.assertEqual(shapes["examples"][0]["edgeCount"], 64)
        self.assertTrue(any(group["nodeCount"] == 10 for group in shapes["examples"]))

    def test_regular_cycles_and_renaming(self):
        """A directed cycle and two half cycles have equal color counts at every round."""
        edges = []
        for root in (0, 14, 28):
            ring = list(range(root + 2, root + 14))
            if root == 14:
                ring = ring[::2] + ring[1::2]
            edges.append((root, root + 1))
            edges.extend((root + 1, node) for node in ring)
            cycles = [ring[:6], ring[6:]] if root == 28 else [ring]
            for cycle in cycles:
                edges.extend(zip(cycle, cycle[1:] + cycle[:1]))
        self.graph_fixture(42, edges)
        report = self.report("--depth", "3")
        self.check_shapes(report)
        shapes = report["similarSubgraphs"]
        self.assertTrue(shapes["complete"])
        self.assertEqual(shapes["orderLimitedRoots"], 0)
        group = shapes["examples"][0]
        self.assertEqual((group["nodeCount"], group["sourceCount"]), (14, 2))
        lines = [example["nodes"][0]["line"] for example in group["examples"]]
        self.assertEqual(lines, [1, 15])

    def test_symmetric_pairs_with_shared_hub(self):
        """Exchange entire two-vertex branches, including the last BFS slot."""
        edges = [(0, 1)]
        for i in range(31):
            edges.extend([(1, i + 2), (i + 2, i + 33), (i + 33, 1)])
        self.graph_fixture(64, edges)
        report = self.report("--depth", "4")
        self.check_shapes(report)
        shapes = report["similarSubgraphs"]
        self.assertTrue(shapes["complete"])
        self.assertEqual((shapes["orderLimitedRoots"], shapes["eligibleRoots"]), (0, 63))
        self.assertEqual([group["sourceCount"] for group in shapes["examples"]], [31, 31])

    def test_search_limit_after_refinement(self):
        """Drop a hard root at the local limit and retain later complete groups."""
        # Five copies of a regular digraph keep the first partition tied.
        # Each has six inequivalent choices of the first individualized node.
        edges = [(0, 1)]
        for start in range(2, 32, 6):
            for i, extra in enumerate([5, 3, 0, 1, 2, 4]):
                node = start + i
                edges.extend([(1, node), (node, start + (i + 1) % 6), (node, start + extra)])
        self.graph_fixture(32, edges)
        report = self.report("--depth", "3")
        self.check_shapes(report)
        shapes = report["similarSubgraphs"]
        self.assertFalse(report["complete"])
        self.assertFalse(shapes["complete"])
        self.assertEqual((shapes["maxOrders"], shapes["orderLimitedRoots"]), (4096, 1))
        self.assertEqual((shapes["scannedRoots"], shapes["eligibleRoots"]), (32, 30))
        self.assertEqual((shapes["groups"], shapes["sources"]), (6, 30))

    def test_partial_order_is_never_indexed(self):
        """Exhaust the budget after the second root has a provisional minimum."""
        edges = [(0, 2), (1, 2)]
        for i in range(12):
            edges.extend([(2, i + 3), (i + 3, (i + 1) % 12 + 3)])
        self.graph_fixture(15, edges)
        # Per root, 24 edges plus two orders prove that all rotations agree.
        partial = self.report("--depth", "3", "--budget", "51")["similarSubgraphs"]
        self.assertFalse(partial["complete"])
        self.assertEqual((partial["scannedRoots"], partial["groups"]), (1, 0))
        pair = self.report("--depth", "3", "--budget", "52")["similarSubgraphs"]
        self.assertEqual((pair["eligibleRoots"], pair["groups"]), (2, 1))

    def test_two_hop_symmetric_budget(self):
        """Preserve the legacy charge of 6! for each block of six identical children."""
        self.graph_fixture(8, [(root, leaf) for root in (0, 1) for leaf in range(2, 8)])
        report = self.report("--budget", "1440")
        self.check_shapes(report)
        self.assertTrue(report["complete"])
        self.assertEqual(report["subgraphProbes"], 1440)
        self.assertEqual(report["similarSubgraphs"]["groups"], 1)
        partial = self.report("--budget", "1439")
        self.assertFalse(partial["complete"])
        self.assertEqual(partial["similarSubgraphs"]["groups"], 0)

    def test_wide_key(self):
        """
        Retain all bits when over 32 senders need distinct adjacency masks.
        """
        edges = []
        for root in (0, 38):
            edges.append((root, root + 1))
            edges.extend((root + 1, root + i) for i in range(2, 36))
            edges.extend((root + i, root + j) for i in range(2, 36)
                         for j in range(i + 1, 38))
        self.graph_fixture(76, edges)
        report = self.report("--depth", "3")
        self.assertTrue(report["complete"])
        self.check_shapes(report)
        group = report["similarSubgraphs"]["examples"][0]
        self.assertEqual((group["nodeCount"], group["edgeCount"]), (38, len(edges) // 2))

    def test_distinct_degrees_with_one_via(self):
        """
        Count all paths through one viable intermediate without materializing the degree product.

        Each of four layers has 12 choices of degree. Edges to terminal
        padding nodes change the degree without adding five-hop paths.
        """
        edges = [(1, 0), (2, 0)]
        previous = [1]
        for layer in range(4):
            current = range(3 + layer * 12, 15 + layer * 12)
            for extra, source in enumerate(current):
                edges.extend((source, target) for target in previous)
                edges.extend((source, 51 + i) for i in range(extra))
            previous = current
        self.graph_fixture(62, edges)
        report = self.report("--depth", "5")
        chains = report["proofChains"]
        self.assertTrue(chains["complete"])
        self.assertEqual(chains["limitedTargets"], 0)
        self.assertEqual((chains["candidatePaths"], chains["groups"]), (12**4, 0))
        self.assertLess(report["chainProbes"], 12**3)

    def test_dense_reverse_tree(self):
        """
        Collapse a million equal-degree paths, then process a later sparse target.
        """
        edges = []
        previous = [0]
        for layer in range(4):
            current = range(1 + layer * 32, 33 + layer * 32)
            edges.extend((a, b) for a in current for b in previous)
            previous = current
        edges.extend([(130, 129), (131, 130), (132, 131), (133, 132),
                      (134, 129), (135, 134), (136, 135), (137, 136)])
        self.graph_fixture(138, edges)
        report = self.report("--depth", "4")
        chains = report["proofChains"]
        self.assertTrue(report["complete"])
        self.assertTrue(chains["complete"])
        self.assertEqual(chains["limitedTargets"], 0)
        self.assertEqual(chains["candidateTargets"], chains["scannedTargets"])
        self.assertEqual(chains["candidatePaths"], 32**4 + 2)
        self.assertEqual(chains["paths"], chains["candidatePaths"])
        self.assertEqual(report["chainProbes"], 3 * 32**2 + 6)
        self.assertEqual(chains["groups"], 2)
        self.assertEqual(chains["examples"][0]["pathCount"], 32**4)
        self.assertEqual(chains["examples"][1]["pathCount"], 2)
        limited = self.report("--depth", "4", "--limit", "1")
        self.assertEqual(limited["probes"], report["probes"])
        self.assertEqual(limited["proofChains"]["examples"], chains["examples"][:1])
        self.assertTrue(limited["proofChains"]["examplesTruncated"])

    def test_merged_witness_order(self):
        """Retain the earliest second via when a later state offers both witnesses."""
        # Source 7 reaches via 3 through node 4 before the merge with node 6.
        # Node 6 already carries paths through both 1 and 2. Source 8 supplies
        # the alternative through 1 needed when source 7 occurs again via 2.
        self.graph_fixture(9, [(1, 0), (2, 0), (3, 0), (4, 3), (4, 5), (6, 1),
                               (6, 2), (7, 4), (7, 6), (8, 5), (8, 6)])
        report = self.report("--depth", "3")
        self.check_chains(report)
        group = report["proofChains"]["examples"][0]
        paths = [[node["line"] - 1 for node in path] for path in group["examples"]]
        self.assertEqual(paths, [[8, 6, 1, 0], [7, 6, 2, 0]])

    def test_cyclic_frontier_limit(self):
        """Skip oversized cyclic frontiers, then finish the sparse target."""
        edges = [(a, b) for a in range(12) for b in range(12) if a != b]
        for start in (13, 21):
            edges.append((start, 12))
            edges.extend((i + 1, i) for i in range(start, start + 7))
        self.graph_fixture(29, edges)
        chains = self.report("--depth", "8")["proofChains"]
        self.assertFalse(chains["complete"])
        self.assertFalse(chains["countOverflow"])
        self.assertEqual(chains["maxFrontierStates"], 131072)
        self.assertEqual((chains["limitedTargets"], chains["scannedTargets"]), (12, 1))
        self.assertEqual((chains["groups"], chains["paths"]), (1, 2))

    def test_chain_count_overflow(self):
        """Report a limit when one degree class has exactly 2**64 paths."""
        fixture = Path(CLI).with_name("motifs-fixture")
        if not fixture.is_file():
            self.skipTest("Build make test-motifs for the native fixture")
        # Stream the large input without materializing a JSON export.
        with tempfile.TemporaryFile(mode="w+") as data:
            print(1 + 8 * 256, file=data)
            previous = [0]
            for start in range(1, 1 + 8 * 256, 256):
                layer = range(start, start + 256)
                for source in layer:
                    for target in previous:
                        print(source, target, file=data)
                previous = layer
            data.seek(0)
            subprocess.run([fixture, self.snapshot], stdin=data, check=True, timeout=30)
        chains = self.report("--depth", "8")["proofChains"]
        self.assertFalse(chains["complete"])
        self.assertTrue(chains["countOverflow"])
        self.assertEqual(chains["limitedTargets"], 1)
        self.assertEqual((chains["groups"], chains["candidatePaths"]), (0, 0))

    def test_empty_and_errors(self):
        """Empty rows are valid. Reject duplicate, missing, zero and out-of-range options."""
        self.build("")
        report = self.report()
        self.assertEqual((report["probes"], report["uniqueEdges"]), (0, 0))
        self.assertTrue(report["complete"])
        for args in (["--depth"], ["--depth", "1"], ["--depth", "9"], ["--depth", "3x"],
                     ["--depth", "3", "--depth", "4"], ["--depth", "-2"], ["--budget"], ["--limit", "10001"], ["--budget", "4294967296"],
                     ["--limit", "0"], ["--budget", "0"], ["--budget", "-1"],
                     ["--limit", "1", "--limit", "2"], ["--budget", "3", "--budget", "3"]):
            with self.subTest(args=args):
                invoke(CLI, "motifs", self.snapshot, *args, fail=True)


if __name__ == "__main__":
    CLI = sys.argv.pop(1)
    unittest.main()
