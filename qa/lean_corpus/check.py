"""Compare unique, local import pairs against the matching Lean compiler's header parser."""
from pathlib import Path
import json
import sys


def compare(headers, edges):
    """Resolve compiler module names only inside the exact source tree fed to Code Tree."""
    modules = {}
    with headers.open(encoding="utf-8") as lines:
        for line in lines:
            source = line.partition("\t")[0].rstrip("\n")
            if not source.endswith(".lean"):
                raise ValueError(f"unexpected module {source!r}")
            name = source[:-5].replace("/", ".")
            if name in modules:
                raise ValueError(f"ambiguous module {name}")
            modules[name] = source
    if not modules:
        raise ValueError("no Lean modules")
    expected = set()
    with headers.open(encoding="utf-8") as lines:
        for line in lines:
            source, *imports = line.rstrip("\n").split("\t")
            for name in imports:
                if name in modules:
                    expected.add((source, modules[name]))
    actual = set()
    with edges.open(encoding="utf-8") as lines:
        for line in lines:
            source, target = line.rstrip("\n").split("\t")
            actual.add((source, target))
    missing, extra = expected - actual, actual - expected
    print(json.dumps(dict(files=len(modules), pairs=len(expected), missing=len(missing),
                          unexpected=len(extra), missingExamples=sorted(missing)[:4],
                          unexpectedExamples=sorted(extra)[:4]), ensure_ascii=False))
    return not (missing or extra)


if __name__ == "__main__":
    sys.exit(0 if compare(Path(sys.argv[1]), Path(sys.argv[2])) else 1)
