"""Exercise compiler-backed trials, including rejected improvements. Lean is opt-in."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

DRIVER = Path(__file__).with_name("reductions.py")
BEFORE = "theorem ok : True := by\n  have h : True := trivial\n  exact h\n"


class Replay(unittest.TestCase):
    def run_pair(self, candidate):
        """Build a two-module fixture whose downstream module depends on the edited declaration."""
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            for name, proof in (("a", BEFORE), ("b", candidate)):
                folder = root / name
                folder.mkdir()
                (folder / "Proof.lean").write_text(proof)
                (folder / "Caller.lean").write_text("import Proof\ntheorem call : True := ok\n")
            (root / "names").write_text("Proof.lean\nCaller.lean\n")
            (root / "check.lean").write_text("import Caller\n#print axioms call\n#check ok\n")
            return subprocess.run(
                [sys.executable, "-B", str(DRIVER), "--binary", CLI, "--lean", LEAN,
                 "--modules", root / "names", "--check", root / "check.lean", root / "a", root / "b"],
                text=True, capture_output=True, timeout=90)

    def test_smaller_proof(self):
        """The clean build retains the statement of the caller and the tracked proof."""
        result = self.run_pair("theorem ok : True := trivial\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        old, new = map(json.loads, result.stdout.splitlines())
        self.assertLess(new["bytes"], old["bytes"])
        self.assertEqual(new["changed"], "Proof.lean")
        self.assertEqual(old["contractSHA256"], new["contractSHA256"])
        self.assertEqual(new["graph"]["oneSite"], 1)

    def test_reject(self):
        """A shorter input may fail compilation, break callers or change axioms."""
        for candidate, why in [
            ("theorem ok : True := sorry", "Lean rejected"),
            ("theorem ok : True := False.elim", "Lean rejected"),
            ("theorem ok : 0 = 0 := rfl", "Caller.lean"),
            ("axiom ok : True", "check output changed"),
            (BEFORE, "expected one changed module"),
            (BEFORE + "\n", "no byte reduction"),
        ]:
            with self.subTest(candidate=candidate):
                result = self.run_pair(candidate)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(why, result.stderr)


if __name__ == "__main__":
    CLI, LEAN = sys.argv[1:3]
    del sys.argv[1:3]
    unittest.main()
