"""Measure one local proof-language corpus using only regular source files."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import tempfile

from stream import MAGIC, invoke

PROVIDERS = {"lean": "native-lean", "agda": "native-agda", "idr": "native-idris"}


def measure(binary, root, extension, snapshot):
    """Stream one file at a time, check provider counts and verify the finished graph."""
    files = 0
    digest = sha256()
    command = [binary, "stream", snapshot, "--semantic", "--jobs", "3"]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        process.stdin.write(MAGIC)
        for path in sorted(root.rglob("*." + extension)):
            if path.is_symlink() or not path.is_file():
                continue
            name = path.relative_to(root).as_posix().encode()
            body = path.read_bytes()
            for part in (f"PUT {len(name)} {len(body)}\n".encode(), name, body):
                digest.update(part)
                process.stdin.write(part)
            files += 1
        process.stdin.write(b"END\n")
        output = process.communicate()[0]
        if process.returncode:
            raise subprocess.CalledProcessError(process.returncode, command)
    stats = json.loads(output)
    expected = {PROVIDERS[extension]: {"files": files, "errors": 0}}
    if not files or stats["providers"] != expected or not invoke(binary, "verify", snapshot)["verified"]:
        raise ValueError(f"incomplete proof-language input or invalid graph: {stats}")
    graph = invoke(binary, "export", snapshot)
    paths = {node["id"]: node["file"] for node in graph["nodes"]}
    links = Counter()
    for link in graph["links"]:
        if paths[link["source"]] != paths[link["target"]]:
            links[link["relation"]] += 1
    return {"putSha256": digest.hexdigest(), "stats": stats, "crossFile": links}


def main():
    """Keep the input read-only and discard the graph after producing totals."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("root", type=Path)
    parser.add_argument("extension", choices=PROVIDERS)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        report = measure(args.binary, args.root, args.extension, Path(work) / "graph")
        print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
