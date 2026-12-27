"""Check the command boundary shared by the three graph reports."""
import sys
from pathlib import Path
import tempfile
import unittest

from stream import frames, invoke


class ReportCLI(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.graph = Path(directory.name) / "snapshot"
        code = "theorem same : True := trivial"
        data = b"".join(frames({"-Proof.lean": code, "Other.lean": code}))
        invoke(CLI, "stream", self.graph, "--semantic", data=data)

    def test_coordinate_beginning_with_dash(self):
        """An exported key must disambiguate same-named declarations in either file."""
        nodes = invoke(CLI, "export", self.graph)["nodes"]
        key = next(n["id"] for n in nodes if n["name"] == "same" and n["id"].startswith("-"))
        invoke(CLI, "proof-slice", self.graph, "same", fail=True)
        for prefix in ([], ["--"]):
            proof = invoke(CLI, "proof-slice", self.graph, *prefix, key, "--limit", "5")
            self.assertEqual(proof["target"]["id"], key)
            self.assertEqual(proof["nodeCount"], 1)

    def test_invalid_options(self):
        """Handle missing values, invalid bounds and duplicates the same way on all reports."""
        cases = [("--limit",), ("--budget", "0"), ("--bad", "1"), ("--",),
                 ("--budget", "1", "--budget", "2"), ("--limit", "2", "--limit", "2")]
        for command in ("redundancy", "motifs", "proof-slice"):
            for args in cases:
                with self.subTest(command=command, args=args):
                    invoke(CLI, command, self.graph, *args, fail=True)


if __name__ == "__main__":
    CLI = sys.argv.pop(1)
    unittest.main()
