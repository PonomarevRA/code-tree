"""Cross-check the bounded searches on small graphs where enumeration is cheap."""
from collections import defaultdict
from itertools import permutations, product
import random
import sys
import unittest

import motifs


def shape_key(rows, root, depth):
    """Try every numbering within BFS layers, without using the native refinement."""
    edges = set()
    seen = {root}
    frontier = {root}
    layers = [(root,)]
    for _ in range(depth):
        following = set()
        for source in frontier:
            for target in rows[source]:
                edges.add((source, target))
                following.add(target)
        frontier = following - seen
        if not frontier:
            break
        seen.update(frontier)
        layers.append(tuple(frontier))
    if len(seen) < 3:
        return None
    smallest = None
    for order in product(*(permutations(layer) for layer in layers)):
        ids = [node for layer in order for node in layer]
        index = {node: i for i, node in enumerate(ids)}
        key = tuple(sorted((index[a], index[b]) for a, b in edges))
        if smallest is None or key < smallest:
            smallest = key
    return smallest


def fixture(seed):
    """Make two isomorphic copies and one mutation, with different vertex orders."""
    rng = random.Random(seed)
    count = 10
    # A shared tail, two entry points and optional cycles exercise both path
    # witnesses and multiplicity. Random edges create distinct degree patterns.
    edges = [(i, i + 1) for i in range(1, count - 1)] + [(0, 2), (7, 9)]
    for i in range(count):
        for j in range(count):
            if (seed % 2 or j > i) and rng.random() < 0.11:
                edges.append((i, j))
    copies = []
    for copy in range(3):
        ids = list(range(copy * count, (copy + 1) * count))
        rng.shuffle(ids)
        rows = edges if copy < 2 else edges[1:] + [(1, 3)]
        copies.extend((ids[a], ids[b]) for a, b in rows)
    rng.shuffle(copies)
    return count * 3, copies


class SearchOracle(unittest.TestCase):
    def check_partition(self, case, report):
        """Check every non-singleton class, including its full multiplicity."""
        expected = defaultdict(set)
        for node in case.nodes:
            key = shape_key(case.rows, node, report["depth"])
            if key is not None:
                expected[key].add(node)
        groups = {key: roots for key, roots in expected.items() if len(roots) > 1}
        actual = report["similarSubgraphs"]
        self.assertTrue(actual["complete"])
        self.assertFalse(actual["examplesTruncated"])
        self.assertEqual(actual["groups"], len(groups))
        self.assertEqual(actual["sources"], sum(map(len, groups.values())))
        for group in actual["examples"]:
            left, right = [sample["nodes"][0]["id"] for sample in group["examples"]]
            roots = groups.pop(shape_key(case.rows, left, report["depth"]))
            self.assertIn(right, roots)
            self.assertEqual(group["sourceCount"], len(roots))
        self.assertFalse(groups)

    def test_seeded_graphs(self):
        """Compare exact shapes, simple paths and witnesses for every deep query."""
        for seed in range(12):
            case = motifs.Motifs()
            case.setUp()
            try:
                case.graph_fixture(*fixture(seed))
                for depth in range(3, 9):
                    with self.subTest(seed=seed, depth=depth):
                        report = case.report("--depth", str(depth), "--limit", "10000")
                        case.check_shapes(report)
                        self.check_partition(case, report)
                        case.check_chains(report)
            finally:
                case.doCleanups()


if __name__ == "__main__":
    motifs.CLI = sys.argv.pop(1)
    unittest.main()
