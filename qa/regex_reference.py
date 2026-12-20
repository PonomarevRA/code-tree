"""Compare bounded Python fixtures with the local standard library regex compiler."""
import ast
import hashlib
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest

import stream


# The public compiler exposes the capture slots but not its reference opcodes.
# List reference operands in source order and resolve names via groupindex.
PATTERNS = (
    (r"^(?:plain|other)$", ()),
    (r"\(escaped\)[()]\\1", ()),
    (r"(?P<word>\w+)\s+(?P=word)", ("word",)),
    (r"(?P<left>a)(b)(?P<right>c)\3(?P=left)\2", (3, "left", 2)),
    (r"((a)(?P<inner>b))(?P=inner)\1", ("inner", 1)),
    (r"(?=(ab))\1(?!c)", (1,)),
    (r"(?<=prefix)(?P<key>[^=]+)=(?P=key)", ("key",)),
    (r"(?i:(?P<user>[a-z]+)):(?P=user)", ("user",)),
    (r"(a)(?#fake \1)(b)\2", (2,)),
    (r"(?x)(?P<tag> [#()] ) \# (?P=tag) # (fake) \2", ("tag",)),
    ("(?x:(a) # (ignored)\n (?-x:#(b)) )" + r"\2", (2,)),
    (r"(a)[\1()]\123\077\1", (1,)),
    (r"(a)(b)(c)(d)(e)(f)(g)(h)(i)(j)\10\1", (10, 1)),
    (r"🐈(?P<item>[^\]]+)\](?P=item)", ("item",)),
    (r"""(?P<quote>['"])?word(?(quote)x|y)""", ("quote",)),
    (r"(a)?(?(1)b|c)\1", (1, 1)),
)

INVALID = (
    r"(?P<bad>a", r"(a)[abc", r"(a))", r"(a)\2",
    r"(?P=x)", r"(?P<x>a)(?P<x>b)", r"(\1)",
)


def host(literal):
    """Generate source for ingestion without running the host program."""
    return f"import re\nrule = re.compile({literal})\n"


class CompilerReference(unittest.TestCase):
    """Compare exported facts from both raw and ordinary Python strings."""

    step = stream.Streaming.step

    def setUp(self):
        """Streaming.step verifies snapshots and compares reversed input order."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic"]

    def export(self, files):
        """Keep fixtures isolated by file even when they reuse a capture name."""
        self.step(files)
        graph = stream.invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-python"]["errors"], 0)
        by_file = {path: [] for path in files}
        for node in graph["nodes"]:
            if node["kind"].startswith("embedded:regex"):
                by_file[node["file"]].append(node)
        references = {}
        for edge in graph["links"]:
            if edge["relation"] == "references":
                references.setdefault(edge["source"], []).append(edge["target"])
        return by_file, references

    def compare(self, nodes, links, compiled, operands):
        """Check slot allocation in source order and exact local edge endpoints."""
        nodes.sort(key=lambda n: (n["line"], n["column"]))
        roots = [n for n in nodes if n["kind"] == "embedded:regex"]
        self.assertEqual([n["name"] for n in roots], ["Regex"])
        captures = [n for n in nodes if n["kind"] == "embedded:regex-capture"]
        self.assertEqual(len(captures), compiled.groups)
        names = {number: name for name, number in compiled.groupindex.items()}
        for slot, capture in enumerate(captures, 1):
            self.assertEqual(capture["signature"], str(slot))
            self.assertEqual(capture["name"], names.get(slot, str(slot)))
        uses = [n for n in nodes if n["kind"] in
                ("embedded:regex-backreference", "embedded:regex-condition")]
        self.assertEqual(len(uses), len(operands))
        for use, operand in zip(uses, operands):
            self.assertEqual(use["name"], str(operand))
            slot = operand if isinstance(operand, int) else compiled.groupindex[operand]
            self.assertEqual(links.get(use["id"]), [captures[slot - 1]["id"]])

    def test_capture_slots_and_references(self):
        """Compile only controlled constants. Never run a match or a substitution."""
        samples = {}
        for index, (pattern, operands) in enumerate(PATTERNS):
            samples[f"raw{index}.py"] = (f'r"""{pattern}"""', operands)
            samples[f"ordinary{index}.py"] = (repr(pattern), operands)
        # Here Python itself consumes the octal escape before the regex parser.
        samples["octal.py"] = (r"'(a)\1'", ())
        files = {path: host(literal) for path, (literal, _) in samples.items()}
        by_file, links = self.export(files)
        for path, (literal, operands) in samples.items():
            with self.subTest(file=path, literal=literal):
                compiled = re.compile(ast.literal_eval(literal))
                self.compare(by_file[path], links, compiled, operands)

    def test_invalid(self):
        """Broken groups and unresolved references must leave no partial graph."""
        files = {}
        for index, pattern in enumerate(INVALID):
            with self.assertRaises(re.error):
                re.compile(pattern)
            files[f"broken{index}.py"] = host(repr(pattern))
        by_file, _ = self.export(files)
        for path, nodes in by_file.items():
            with self.subTest(file=path):
                self.assertEqual(nodes, [])


def compiler_sources():
    """Index the local CPython compiler sources when Python ships their text."""
    source = Path(re.__file__).parent
    files = {}
    digests = {}
    for name in ("_parser.py", "_compiler.py"):
        data = (source / name).read_bytes()
        files[name] = data.decode("utf-8")
        digests[name] = hashlib.sha256(data).hexdigest()
    with tempfile.TemporaryDirectory() as tmp:
        graph = Path(tmp) / "snapshot"
        result = stream.invoke(stream.BINARY, "stream", graph, "--index", "--semantic",
                               data=b"".join(stream.frames(files)))
        if not stream.invoke(stream.BINARY, "verify", graph)["verified"]:
            raise ValueError("compiler source graph failed verification")
        export = stream.invoke(stream.BINARY, "export", graph)
    nodes = {n["id"]: n for n in export["nodes"]}
    calls = set()
    for edge in export["links"]:
        if edge["relation"] == "calls":
            caller = nodes[edge["source"]]["name"]
            callee = nodes[edge["target"]]["name"]
            calls.add((caller, callee))
    print(json.dumps({"version": sys.version.split()[0], "sha256": digests,
                      "graph": result, "calls": sorted(calls)}, indent=2))


if __name__ == "__main__":
    stream.BINARY = sys.argv[1]
    if sys.argv[2:] == ["--compiler"]:
        compiler_sources()
    else:
        unittest.main(argv=sys.argv[:1])
