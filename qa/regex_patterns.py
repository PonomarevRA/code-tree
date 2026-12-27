"""Exercise regex structure, source coordinates and source-free updates through the CLI."""
import json
import sys
import unittest

import stream
from cache_check import rows
from query_literals import column
from stream import frames, invoke


class Patterns(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Compare each delta with an independent build using reversed file order."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def graph(self):
        """Fail if a rejected expression poisoned a valid host file."""
        graph = invoke(stream.BINARY, "export", self.snapshot)
        for provider in graph["metadata"]["providers"].values():
            self.assertEqual(provider["errors"], 0)
        return graph

    def nodes(self, kind):
        """Collect only nodes of the requested structural kind."""
        return [n for n in self.graph()["nodes"] if n["kind"] == kind]

    def references(self):
        """Check exact capture destinations even when different patterns share names."""
        graph = self.graph()
        nodes = {n["id"]: n for n in graph["nodes"]}
        result = []
        for edge in graph["links"]:
            if edge["relation"] != "references":
                continue
            source, target = nodes[edge["source"]], nodes[edge["target"]]
            if not source["kind"].endswith("regex-backreference"):
                continue
            self.assertEqual(source["file"], target["file"])
            self.assertTrue(target["kind"].endswith("regex-capture"))
            result.append((source["name"], target["name"], target["signature"]))
        return result

    def test_standalone(self):
        """Operators keep their scope. A class and a comment hide fake groups."""
        self.flags = []
        self.step({"rule.regex": r"(?x)^(?:(?<id>[a-z()]{2,5}?)|(?=end)z+)\k<id>$ # (fake)",
                   "other.regexp": r"(?<=/)([0-9]++)\1"})
        self.assertEqual(len(self.nodes("regex")), 2)
        self.assertEqual(len(self.nodes("regex-capture")), 2)
        self.assertEqual(len(self.nodes("regex-group")), 1)
        self.assertEqual(len(self.nodes("regex-alternation")), 1)
        self.assertEqual(len(self.nodes("regex-quantifier")), 3)
        self.assertEqual(len(self.nodes("regex-character-class")), 2)
        self.assertGreaterEqual(len(self.nodes("regex-assertion")), 2)
        self.assertCountEqual(self.references(), [("id", "id", "1"), ("1", "1", "1")])
        graph = self.graph()
        nodes = {n["id"]: n for n in graph["nodes"]}
        parents = {e["target"]: nodes[e["source"]]["kind"] for e in graph["links"]
                   if e["relation"] == "contains"}
        for capture in self.nodes("regex-capture"):
            expected = "regex-group" if capture["name"] == "id" else "regex"
            self.assertEqual(parents[capture["id"]], expected)

    def test_languages(self):
        """Cover direct APIs, raw string delimiters, escaped bodies and slash literals."""
        files = {
            "rx.go": 'package main\nvar r = regexp.MustCompile(\x60(a+)\x60)\n',
            "rx.rs": 'fn main() { let r = Regex::new(r#"([a-z]+)"#); }',
            "rx.java": r'class Rx { Pattern p = Pattern.compile("(\\d+)"); }',
            "rx.cs": r'class Rx { bool F(string s) { return Regex.IsMatch(s, @"(\w+)"); } }',
            "rx.py": r'result = re.search(r"(\w+)", text)',
            "rx.cpp": 'auto rx = std::regex(R"tag((foo))tag");',
            "rx.c": 'void f(){ regcomp(&rx, "(ab)", REG_EXTENDED); }',
            "rx.js": r'const x = new RegExp("(\\w+)", "i");',
            "rx.ts": r'const x = /([/])\//gi;',
        }
        self.step(files)
        for kind in ("embedded:regex", "embedded:regex-capture"):
            self.assertCountEqual([n["file"] for n in self.nodes(kind)], files.keys())
        self.assertEqual(next(n["signature"] for n in self.nodes("embedded:regex")
                              if n["file"] == "rx.ts"), "javascript gi")

    def test_dotnet(self):
        """Named slots follow unnamed slots, including source generator attributes."""
        code = r'''class Rx {
    [GeneratedRegex(@"(?<prefix>a)(b)\1\2")]
    private static partial Regex Get();
    bool Check(string input) => Regex.IsMatch(input, @"(?<s>c)\k<s>");
}'''
        self.step({"rx.cs": code})
        self.assertCountEqual(self.references(), [("1", "1", "1"), ("2", "prefix", "2"), ("s", "s", "1")])

    def test_projection(self):
        """A decoded newline and astral characters do not move sites in the original."""
        code = r'const x = "🐈"; const r = new RegExp("🐈\n(?<id>\\w+)\\k<id>");'
        self.step({"rx.js": code})
        for kind, token in [("regex", '"🐈\\n'), ("regex-capture", "(?<"), ("regex-backreference", r"\\k")]:
            node, = self.nodes("embedded:" + kind)
            self.assertEqual((node["line"], node["column"]), (1, column(code, token)))
        self.assertEqual(self.references(), [("id", "id", "1")])

    def test_jsonpath(self):
        """Map nested regex offsets through the surrounding JSONPath and C# string."""
        code = r'class T { void M() { t.SelectTokens("$.items[?(@.id =~ /(?<x>\\w+)\\k<x>/i)]"); } }'
        self.step({"rx.cs": code})
        root, = self.nodes("embedded:regex")
        path, = self.nodes("embedded:jsonpath")
        self.assertTrue(any(e["relation"] == "contains" and e["source"] == path["id"]
                            and e["target"] == root["id"] for e in self.graph()["links"]))
        self.assertEqual(root["signature"], "dotnet i")
        self.assertEqual(root["column"], column(code, "/(?<"))
        self.assertEqual(self.nodes("embedded:regex-backreference")[0]["column"], column(code, r"\\k"))
        self.assertEqual(self.references(), [("x", "x", "1")])
        self.step({"rx.cs": code.replace(")]", ")BROKEN]")})
        self.assertFalse(self.nodes("embedded:regex"))
        self.step({"rx.cs": code.replace("(?<x>", "((")})
        self.assertFalse(self.nodes("embedded:regex"))
        self.assertEqual(len(self.nodes("embedded:jsonpath-field")), 2)

    def test_js_template(self):
        """Recognize executable subexpressions but keep the rest of a template opaque."""
        code = "const value = \x60/ignore/ \x24{input.replace(/foo(bar)/g, '')}\x60;"
        self.step({"view.ts": code})
        node, = self.nodes("embedded:regex")
        self.assertEqual(node["column"], column(code, "/foo"))
        self.assertEqual(node["signature"], "javascript g")

    def test_python_raw_fstring_before_static_pattern(self):
        """
        Skip the dynamic module header without swallowing the next regex.
        """
        source = r'''import re
header = re.compile(rf"{name}\s*\{{")
tail = re.compile(r"(?P<end>done)")
'''
        self.step({"module.py": source})
        root, = self.nodes("embedded:regex")
        capture, = self.nodes("embedded:regex-capture")
        self.assertEqual((root["line"], capture["name"]), (3, "end"))

    def test_python_fragments(self):
        """A reference in a later fragment points back across ordinary source comments."""
        code = '''import re
expr = re.compile(
    r"(?P<code>[A-Z]+)"  # (fake)
    r"-(?P=code)", re.IGNORECASE
)
other = re.compile(r"(partial)" f"{suffix}")
'''
        self.step({"part.py": code})
        root, = self.nodes("embedded:regex")
        self.assertEqual((root["line"], root["signature"]), (3, "python i"))
        ref, = self.nodes("embedded:regex-backreference")
        self.assertEqual((ref["line"], ref["column"]), (4, 8))
        self.assertEqual(self.references(), [("code", "code", "1")])

    def test_flags_and_quoting(self):
        """Engine flags control capture modes and escapes protect ordinary text."""
        self.step({"read.py": 'rx = re.compile(r"(one) # (ignored)", re.X)\n',
                   "r.java": r'class R { Pattern p = Pattern.compile("\\Q(ignored)\\E(ok)"); }',
                   "read.cs": r'class R { Regex rx = new Regex(@"(ignored)(?<good>x)", RegexOptions.ExplicitCapture); }',
                   "zero.java": r'class R { Pattern p = Pattern.compile("(ignored)", Pattern.LITERAL); }'})
        self.assertCountEqual([(n["file"], n["name"]) for n in self.nodes("embedded:regex-capture")],
                              [("read.py", "1"), ("r.java", "1"), ("read.cs", "good")])
        self.assertEqual(len(self.nodes("embedded:regex")), 3)

    def test_invalid_and_limits(self):
        """Reject incomplete, unbounded and unsupported structures as whole units."""
        self.step({"broken.regex": "((a)",
                   "deep.regexp": "(" * 257 + "a" + ")" * 257,
                   "valid.py": 'import re\nx = re.compile("' + "a" * 16385 + '")\ny = re.compile("(ok)")\n'})
        graph = invoke(stream.BINARY, "export", self.snapshot)
        providers = graph["metadata"]["providers"]
        self.assertEqual(providers["native-regex"]["errors"], 2)
        self.assertEqual(providers["native-python"]["errors"], 0)
        self.assertEqual([(n["file"], n["line"]) for n in graph["nodes"] if n["kind"].endswith("regex-capture")],
                         [("valid.py", 3)])

    def test_assignment(self):
        """Follow an immediate use and stop if the local was reassigned."""
        self.step({"ok.js": 'const body = "(foo)"; const rx = new RegExp(body, "i");',
                   "ok.py": 'pat = r"(bar)"\ncompiled = re.compile(pat, re.X)\n',
                   "bad.py": 'pat = r"(fake)"\npat = get_pattern()\ncompiled = re.compile(pat)\n',
                   "ok.cs": 'class T { bool F(string s) { string pat = "(foo)"; return Regex.IsMatch(s, pat); } }'})
        self.assertCountEqual([(n["file"], n["signature"]) for n in self.nodes("embedded:regex")],
                              [("ok.js", "javascript i"), ("ok.py", "python x"), ("ok.cs", "dotnet")])

    def test_context_boundaries(self):
        """Comments, member access and unsupported flags cannot change the language."""
        self.step({"main.js": '''const a = obj.return / count / denominator;
const b = $return / count / denominator;
const matcherRegex = "(fake)" /* join */ + suffix;
const r = new RegExp("$.abc", flags);
function ok() { return /foo(bar)/; }''',
                   "r.java": 'class R { Pattern p = Pattern.compile("$.abc", Pattern.LITERAL); }',
                   "a.py": 'p = re.compile(r"(ok)" # comment\n)\n'})
        self.assertCountEqual([(n["file"], n["line"]) for n in self.nodes("embedded:regex")],
                              [("main.js", 5), ("a.py", 1)])
        self.assertFalse(self.nodes("embedded:jsonpath"))

    def test_exclusions(self):
        """Skip unrelated text, comments, non-pattern arguments, division and dynamic input."""
        self.step({"skip.js": r'''const quotient = (a + b) / c / d;
const text = "/not[re]/g"; // /\d+/
const output = new RegExp("x" + suffix);
const description = "new RegExp('fake')";
/* const pattern = /ignore/; */
const broken = /unfinished(/;
''', "skip.cs": r'''class T { bool M() { return Regex.IsMatch("(input)", pattern); } }''',
                   "skip.py": '''# re.compile("(ignored)")
value = re.compile(f"({dynamic})")
other = re.compile(r"(")
print("(?P<fake>x)")
'''})
        self.assertFalse(self.nodes("embedded:regex"))

    def test_ordinary_mode(self):
        """Host expansion requires semantic mode. JSONPath syntax in a regex stays local."""
        self.flags = []
        code = 'const r = new RegExp("$.abc");'
        self.step({"rx.js": code})
        self.assertFalse(self.nodes("embedded:regex"))
        self.snapshot = None
        self.flags = ["--semantic"]
        self.step({"rx.js": code})
        self.assertEqual(len(self.nodes("embedded:regex")), 1)
        self.assertFalse(self.nodes("embedded:jsonpath"))

    def test_privacy_and_delta(self):
        """Keep literal contents out of graph and facts across replacement and deletion."""
        sentinel = "BODY_PRIVATE_73027"
        code = 'import re\nrx = re.compile(r"(?P<id>' + sentinel + ')(?P=id)")\n'
        self.step({"a.py": code, "stay.py": "def keep(): pass\n"})
        archive = self.root / "rx.cta"
        invoke(stream.BINARY, "pack", self.snapshot, archive)
        self.assertEqual(self.references(), [("id", "id", "1")])
        self.assertNotIn(sentinel, json.dumps(self.graph()))
        for data in rows(self.snapshot):
            self.assertNotIn(sentinel.encode(), data)
        for replacement in (code.replace("id", "word"), None):
            changes = {"a.py": replacement}
            invoke(stream.BINARY, "archive-update", archive, data=b"".join(frames(changes)))
            self.step(changes)
            self.assertTrue(invoke(stream.BINARY, "verify", archive)["verified"])
            self.assertEqual(self.graph(), invoke(stream.BINARY, "export", archive))
            self.assertEqual(self.references(), [("word", "word", "1")] if replacement else [])


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
