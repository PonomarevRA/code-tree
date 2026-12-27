"""Replay one-file reductions of a trusted Lean slice, without editing the inputs."""
import argparse
import difflib
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import time


def modules(path):
    """Read unique module paths in the order their imports must be compiled."""
    paths = []
    for line in path.read_text(encoding="utf-8").splitlines():
        name = Path(line)
        if (name.is_absolute() or ".." in name.parts or name.suffix != ".lean"
                or name.parts[0].startswith("-") or name in paths):
            raise ValueError(f"expected a unique relative .lean file: {line}")
        paths.append(name)
    if not paths:
        raise ValueError("empty module list")
    return paths


def read_slice(folder, paths):
    """Select only the explicitly listed sources, excluding stale build products."""
    files = {}
    for path in paths:
        source = (folder / path).resolve(strict=True)
        if folder.resolve() not in source.parents:
            raise ValueError(f"module outside source root: {path}")
        files[path] = source.read_bytes()
    return files


def delta(previous, current):
    """Reject ambiguous trials: every step changes exactly one file and saves bytes."""
    if previous is None:
        return None
    changed = [p for p in current if previous[p] != current[p]]
    if len(changed) != 1:
        raise ValueError(f"expected one changed module, found {len(changed)}")
    path = changed[0]
    if len(current[path]) >= len(previous[path]):
        raise ValueError(f"no byte reduction in {path}")
    return str(path)


def compile_slice(root, files, args):
    """Build from scratch. Only the external libraries come from the caller's LEAN_PATH."""
    source, build = root / "src", root / "build"
    build.mkdir()
    for path, content in files.items():
        local = source / path
        local.parent.mkdir(parents=True, exist_ok=True)
        local.write_bytes(content)
    probe = root / "Probe.lean"
    probe.write_bytes(args.check.read_bytes())
    env = os.environ.copy()
    search = [str(build)]
    for directory in env.get("LEAN_PATH", "").split(os.pathsep):
        if directory:
            search.append(str(Path(directory).resolve()))
    env["LEAN_PATH"] = os.pathsep.join(search)
    command = [str(args.lean.resolve()), *args.lean_arg]
    start = time.monotonic()
    for path in [*files, None]:
        if path is None:
            invocation = [*command, str(probe)]
        else:
            output = build / path.with_suffix(".olean")
            output.parent.mkdir(parents=True, exist_ok=True)
            invocation = [*command, "-o", str(output), str(path)]
        result = subprocess.run(invocation, cwd=source, env=env, timeout=args.timeout,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if result.returncode or "sorryAx" in result.stdout or "declaration uses 'sorry'" in result.stdout:
            raise ValueError(f"Lean rejected {path or 'probe'}\n{result.stdout}")
        if path is not None and result.stdout:
            print(result.stdout.rstrip(), file=sys.stderr)
    if "depends on axioms:" not in result.stdout and "does not depend on any axioms" not in result.stdout:
        raise ValueError("probe must include #print axioms for the declarations being checked")
    return result.stdout, round(time.monotonic() - start, 3)


def report_graph(root, args):
    """Measure the very same module bytes with Code Tree after compiler validation."""
    cli, graph = args.binary.resolve(), root / "snapshot"

    def invoke(*words):
        """Require a successful command and parse its JSON object."""
        return json.loads(subprocess.check_output([cli, *words], timeout=args.timeout))

    built = invoke("build", root / "src", graph, "--semantic", "--jobs", "1")
    if not invoke("verify", graph)["verified"]:
        raise ValueError("invalid graph")
    provider = built["providers"].get("native-lean", {})
    if provider.get("errors") != 0 or provider.get("files") != len(args.paths):
        raise ValueError(f"incomplete Lean analysis: {provider}")
    patterns = invoke("motifs", graph, "--limit", "1")
    proof = invoke("proof-slice", graph, "--limit", "1")
    if not patterns["complete"] or not proof["complete"]:
        raise ValueError("graph analysis exceeded its budget")
    return dict(nodes=built["nodes"], edges=built["edges"], unresolved=built["unresolved"],
                oneSite=proof["singleUse"]["oneSite"], chains=patterns["proofChains"]["groups"],
                subgraphs=patterns["similarSubgraphs"]["groups"])


def replay(args):
    """Compare every trial with one immutable compiler transcript, then emit JSON lines."""
    args.paths = modules(args.modules)
    previous = expected = None
    for index, folder in enumerate(args.stages):
        files = read_slice(folder, args.paths)
        changed = delta(previous, files)
        with TemporaryDirectory(prefix="lean-replay-") as temp:
            text, seconds = compile_slice(Path(temp), files, args)
            if expected is None:
                expected = text
            if text != expected:
                diff = difflib.unified_diff(expected.splitlines(), text.splitlines(), lineterm="")
                raise ValueError("Lean check output changed\n" + "\n".join(diff))
            graph = report_graph(Path(temp), args)
        print(json.dumps(dict(step=index, changed=changed, seconds=seconds, graph=graph,
                              bytes=sum(map(len, files.values())),
                              lines=sum(len(body.splitlines()) for body in files.values()),
                              contractSHA256=hashlib.sha256(text.encode()).hexdigest())), flush=True)
        previous = files


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lean", required=True, type=Path)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--modules", required=True, type=Path)
    parser.add_argument("--check", required=True, type=Path)
    parser.add_argument("--lean-arg", action="append", default=[])
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("stages", nargs="+", type=Path)
    try:
        replay(parser.parse_args())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
