"""Use real Lean type and body references to validate the same receiver expressions in a CTG."""
from pathlib import Path
from tempfile import TemporaryDirectory
import json
import subprocess
import sys


def elaborated_uses(lean, fixture):
    """Collect kernel expression constants, not just declarations visible in the module."""
    output = subprocess.check_output([lean, str(fixture)], encoding="utf8", timeout=90)
    callers = {line.split()[1] for line in output.splitlines() if line.startswith("SEEN ")}
    uses = {tuple(line.split()[1:]) for line in output.splitlines() if line.startswith("USES ")}
    return callers, uses


def receiver_targets(graph):
    """Disambiguate same-spelled field nodes by following their owning structure."""
    nodes = {node["id"]: node["name"] for node in graph["nodes"]}
    for edge in graph["links"]:
        if edge["relation"] == "contains" and nodes[edge["target"]] in {"val", "count", "mp", "mpr", "left"}:
            nodes[edge["target"]] = nodes[edge["source"]] + "." + nodes[edge["target"]]
    result = set()
    for edge in graph["links"]:
        if edge["relation"] == "uses":
            result.add((nodes[edge["source"]], nodes[edge["target"]]))
    return result


def verify(binary, lean, folder):
    """Check selected compiler targets, including competing fields and triangle examples."""
    source = Path(__file__).with_name("Receivers.lean")
    fixture = folder / source.name
    fixture.write_bytes(source.read_bytes())
    seen, truth = elaborated_uses(lean, fixture)
    # Lean elaborates against its own prelude. The static graph needs only
    # the corresponding field headers to give those projections targets.
    (folder / "Lean.lean").write_text("""structure Iff (a b : Prop) : Prop where
  intro ::
  mp : a → b
  mpr : b → a
structure And (a b : Prop) : Prop where
  left : a
  right : b
""", encoding="utf8")
    snapshot = folder.parent / "graph"
    subprocess.run([binary, "build", folder, snapshot, "--semantic"], check=True, stdout=subprocess.PIPE)
    graph = json.loads(subprocess.check_output([binary, "export", snapshot]))
    actual = receiver_targets(graph)
    callers = {"Box.showValue", "bound", "different", "family", "readCount", "readOther",
               "keepLocal", "keepGlobal", "localValue", "total", "otherTotal",
               "useForward", "useReverse", "useApplied", "useLocal", "usePair"}
    targets = {"Box.val", "Data.count", "Other.count", "Data.primeRemainder_le",
               "Other.primeRemainder_le", "Data.exists_family_covolumeSq_le", "base", "middle",
               "G", "Box.showValue", "existsZero", "applyIff", "Iff.mp", "Iff.mpr", "And.left"}
    expected = {(s, t) for s, t in truth if s in callers and t in targets}
    projections = {("useForward", "Iff.mp"), ("useReverse", "Iff.mpr"), ("useApplied", "Iff.mp"),
                   ("useLocal", "Iff.mpr"), ("usePair", "And.left")}
    if seen != callers or not projections <= expected:
        raise AssertionError("compiler probe missed callers")
    selected = {(s, t) for s, t in actual if s in callers and t in targets}
    if selected != expected:
        raise AssertionError((expected - selected, selected - expected))
    check_candidates(binary, snapshot)
    print(f"{len(expected)} local dependency pairs matched in {len(callers)} declarations")


def check_candidates(binary, snapshot):
    """Require examples where equal target sets still compute demonstrably different values."""
    result = json.loads(subprocess.check_output(
        [binary, "redundancy", snapshot, "--limit", "100"]))
    pairs = {tuple(node["name"] for node in group["sources"])
             for group in result["repeatedSets"]["examples"]}
    if ("total", "otherTotal") not in pairs:
        raise AssertionError("missing equal dependency sets")
    paths = {(row["source"]["name"], row["via"]["name"], row["target"]["name"])
             for row in result["twoHop"]["examples"]}
    for name in ("total", "otherTotal"):
        if (name, "middle", "base") not in paths:
            raise AssertionError(f"missing direct edge and alternative path for {name}")


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        root = Path(tmp) / "src"
        root.mkdir()
        verify(sys.argv[1], sys.argv[2], root)
