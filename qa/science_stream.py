"""Stream selected regular sources from local tarballs to Code Tree without extraction."""
import argparse
import hashlib
import json
import sys
import tarfile


def sources(archive, root, names):
    """Require an exact archive root to avoid mixing tests or other source trees."""
    with tarfile.open(archive, "r|gz", bufsize=1024 * 1024) as tar:
        for entry in tar:
            if not entry.isfile() or not entry.name.startswith(root):
                continue
            path = entry.name[len(root):]
            if not path.endswith((".lean", ".tex", ".bib", ".sty", ".cls", ".ltx", ".bibtex", ".latex")):
                continue
            if names and path.split("/")[0].removesuffix(".lean") not in names:
                continue
            if any(p in ("", "..", ".") for p in path.split("/")) or "\\" in path or "\0" in path:
                raise ValueError("invalid source path")
            if not 0 <= entry.size <= 16 << 20:
                raise ValueError("source exceeds corpus limit")
            yield path.encode(), tar.extractfile(entry).read()


def stream(archives, output):
    """Hash actual frame bytes and reject repeated paths across dependencies."""
    seen = set()
    digest = hashlib.sha256()
    size = lines = 0
    header = b"CTSTREAM1\n"
    output.write(header)
    digest.update(header)
    for spec in archives:
        archive, root, *names = spec.split(":")
        count = 0
        for path, body in sources(archive, root, set(names)):
            if path in seen:
                raise ValueError(f"duplicate source {path!r}")
            seen.add(path)
            count += 1
            size += len(body)
            lines += body.count(b"\n")
            for part in (f"PUT {len(path)} {len(body)}\n".encode(), path, body):
                output.write(part)
                digest.update(part)
        if not count:
            raise ValueError(f"no sources matched {spec!r}")
    output.write(b"END\n")
    digest.update(b"END\n")
    return dict(files=len(seen), bytes=size, newlines=lines, sha256=digest.hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", nargs="+", metavar="ARCHIVE:ROOT/[:NAME...]")
    print(json.dumps(stream(parser.parse_args().inputs, sys.stdout.buffer)), file=sys.stderr)
