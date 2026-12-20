"""Native semantic ingestion of query literals without executing host programs."""
import hashlib
from pathlib import Path
import re
import tempfile
import json
import sys
import unittest

import stream
from cache_check import rows
from stream import frames, invoke

ROOTS = {"embedded:jsonpath": "JSONPath", "embedded:xpath-expression": "XPath",
         "embedded:xquery-module": "XQuery"}
LITERAL_MARKER = "test-literal-not-for-export"


def column(text, spelling):
    """Calculate a one-based host column independently of the query decoder."""
    return 1 + len(text[:text.index(spelling)].encode("utf-16-le"))//2


class Literals(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Each delta is also rebuilt from reversed stream inputs by Streaming.step."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def graph(self):
        """Require successful analysis of all host files in each positive fixture."""
        result = invoke(stream.BINARY, "export", self.snapshot)
        self.assertTrue(all(v["errors"] == 0 for v in result["metadata"]["providers"].values()))
        return result

    def roots(self, graph):
        """Every query root belongs to a host symbol in its original file."""
        nodes = {n["id"]:n for n in graph["nodes"]}
        roots = [n for n in nodes.values() if n["kind"] in ROOTS]
        for root in roots:
            self.assertEqual(root["name"], ROOTS[root["kind"]])
            owners = [nodes[e["source"]] for e in graph["links"]
                      if e["target"] == root["id"] and e["relation"] == "contains"]
            self.assertTrue(any(o["file"] == root["file"] and
                                not o["kind"].startswith("embedded:") for o in owners), root)
        return roots

    def names(self, graph, kind, path):
        """Collect only symbols originating in the requested source and dialect."""
        return [n["name"] for n in graph["nodes"]
                if n["file"] == path and n["kind"] == "embedded:"+kind]

    def test_csharp(self):
        """Newtonsoft selection and the explicit JPath constructor share the dialect."""
        code = '''class Store {
  void Read(JToken t) {
    t.SelectToken("$.books.title");
    t.SelectTokens("$.books[*].price");
    var path = new JPath("$.items.name");
  }
}'''
        self.step({"Store.cs": code})
        g = self.graph()
        self.assertCountEqual([r["line"] for r in self.roots(g)], [3,4,5])
        self.assertCountEqual(self.names(g, "jsonpath-field", "Store.cs"),
                              ["books","title","books","price","items","name"])

    def test_js_ts(self):
        """Select the second argument across JavaScript and typed TypeScript hosts."""
        self.step({"main.js": "function get(obj) { return jsonpath.query(obj, '$.cart.total'); }",
                   "main.ts": 'function read(obj: object) { return jsonpath.query(obj, "$.orders.id"); }'})
        g = self.graph()
        self.assertCountEqual([r["file"] for r in self.roots(g)], ["main.js", "main.ts"])
        self.assertCountEqual(self.names(g, "jsonpath-field", "main.js"), ["cart","total"])
        self.assertCountEqual(self.names(g, "jsonpath-field", "main.ts"), ["orders","id"])

    def test_xpath_host_columns(self):
        """Count UTF-16 units in raw host source, retaining both escaped quotes."""
        line = r'    return doc.xpath("/a[@x=\"🐈\"]/price")'
        java = 'class View { String read(Document doc) { return XPath.evaluate("/orders/sum", doc); } }'
        self.step({"view.py": "def read(doc):\n"+line+"\n", "View.java":java})
        g = self.graph()
        self.assertCountEqual([(r["file"],r["line"],r["column"]) for r in self.roots(g)],
                              [("view.py",2,column(line,'"/a')), ("View.java",1,column(java,'"/orders'))])
        self.assertCountEqual(self.names(g,"xpath-step","View.java"), ["orders","sum"])
        self.assertCountEqual(self.names(g,"xpath-step","view.py"), ["a","price"])
        price = [n for n in g["nodes"] if n["kind"]=="embedded:xpath-step" and n["name"]=="price"]
        self.assertEqual([(n["line"],n["column"]) for n in price], [(2,column(line,"price"))])

    def test_xquery(self):
        """Map local FLWOR variables and path steps back into a multiline literal."""
        code = '''def read(engine):
    return engine.xquery("""for $b in /books/book
        return $b/title""")
'''
        self.step({"books.py":code})
        g = self.graph()
        self.assertEqual([(r["name"],r["line"]) for r in self.roots(g)], [("XQuery",2)])
        self.assertCountEqual(self.names(g,"xpath-step","books.py"), ["books","book","title"])
        nodes = {n["id"]:n for n in g["nodes"]}
        uses = [e for e in g["links"] if e["relation"]=="uses"
                and nodes[e["target"]]["kind"]=="embedded:xpath-binding"]
        self.assertEqual([(nodes[e["target"]]["name"],e["line"]) for e in uses], [("b",3)])
        title = next(n for n in nodes.values() if n["kind"]=="embedded:xpath-step" and n["name"]=="title")
        self.assertEqual((title["line"],title["column"]), (3,column(code.splitlines()[2],"title")))

    def test_ignore_nonliteral(self):
        """No speculative extraction from comments, unrelated strings or concatenation."""
        self.step({"view.py":'''def read(doc, field):
    # doc.xpath("/comment/path")
    sample = 'doc.xpath("/quoted/path")'
    return doc.xpath("/prefix/" + field)
''', "store.js":'''function get(obj, key) {
    /* jsonpath.query(obj, "$.comment.field"); */
    const path = "/plain/field";
    return log(path);
}''', "Store.cs":'''class Store {
    void Read(JToken t, string field) {
        // t.SelectTokens("$.comment.field");
        t.SelectToken("$.prefix." + field);
    }
}'''})
        self.assertFalse([n for n in self.graph()["nodes"] if n["kind"].startswith("embedded:")])

    def test_stored(self):
        """Rooted paths and FLWOR have their own shape. Bare paths need API evidence."""
        self.step({"store.js": 'const path = "$.plain.field";\nconst sample = "ordinary.text";',
                   "data.py": 'def read(doc):\n    path = "/books/title"\n    return doc.xpath(path)\n',
                   "run.py": 'query = "for $b in /books return $b/title"\n',
                   "App.cs": 'class App { void Load(JToken x){ string k = "order.items[0].id"; x.SelectToken(k); }}'})
        g=self.graph()
        self.assertEqual(len(self.roots(g)),4)
        self.assertEqual(self.names(g,"jsonpath-field","store.js"),["plain","field"])
        self.assertEqual(self.names(g,"jsonpath-field","App.cs"),["order","items","id"])
        self.assertEqual(self.names(g,"xpath-step","data.py"),["books","title"])
        self.assertIn("title",self.names(g,"xpath-step","run.py"))

    def test_newtonsoft(self):
        """Distinguish a root, an empty key, a dollar-prefixed key and filter comparisons."""
        self.step({"Example.cs": """class Example {
  void Run(JToken doc) {
    doc.SelectToken("");
    doc.SelectToken("['']");
    doc.SelectToken("$values[0]");
    doc.SelectTokens("..['a.b']");
    doc.SelectTokens("$.[?(@.['x'] <> 2)]");
    doc.SelectTokens("[?(true)]");
  }
}"""})
        g=self.graph()
        self.assertEqual(len(self.roots(g)),6)
        self.assertEqual(self.names(g,"jsonpath-field","Example.cs"),["['']","$values","a.b","x"])

    def test_static_and_dynamic(self):
        """A raw literal and a static template are eligible. Substitutions are not."""
        self.step({"read.cpp":'void read() { auto jsonpath = R"p($.book.name)p"; }',
                   "view.ts":"function run(x) { return [`$.store.price`, `$.store.${x}`]; }",
                   "View.cs":'class View { void Read(JToken t,string x){ t.SelectToken($"$.book.{x}"); }}'})
        g=self.graph()
        self.assertEqual(len(self.roots(g)),2)
        self.assertEqual(self.names(g,"jsonpath-field","read.cpp"),["book","name"])
        self.assertEqual(self.names(g,"jsonpath-field","view.ts"),["store","price"])

    def test_private(self):
        """Neither predicate values nor full query bodies belong in cached host facts."""
        literal = "/books/book[@id='"+LITERAL_MARKER+"']/title"
        self.step({"read.py":'def read(doc):\n    return doc.xpath("'+literal+'")\n'})
        g = self.graph()
        self.assertEqual(len(self.roots(g)), 1)
        self.assertIn("title", self.names(g,"xpath-step","read.py"))
        self.assertNotIn(LITERAL_MARKER, json.dumps(g))
        for path in self.snapshot.iterdir():
            self.assertNotIn(LITERAL_MARKER.encode(), path.read_bytes(), path.name)
        parsed = list(rows(self.snapshot))
        self.assertTrue(parsed)
        for record in parsed:
            self.assertNotIn(LITERAL_MARKER.encode(), record)

    def test_delta_archive(self):
        """Rebind query facts on edits and deletion in both storage modes."""
        code = "def read(doc):\n    return doc.xpath('/orders/item')\n"
        self.step({"main.py":code, "keep.js":"function keep() { return 1; }"})
        archive = self.root/"queries.cta"
        invoke(stream.BINARY,"pack",self.snapshot,archive)
        self.assertIn("item",self.names(self.graph(),"xpath-step","main.py"))
        for update in [code.replace("item","amount"),None]:
            change = {"main.py": update}
            invoke(stream.BINARY,"archive-update",archive,data=b"".join(frames(change)))
            self.step(change)
            g = self.graph()
            self.assertEqual(g,invoke(stream.BINARY,"export",archive))
            self.assertTrue(invoke(stream.BINARY,"verify",archive)["verified"])
            self.assertCountEqual(self.names(g,"xpath-step","main.py"),
                                  ["orders","amount"] if update else [])


def newtonsoft(path):
    """Compare literal locations with an independent scan on a pinned test file."""
    data=path.read_bytes()
    if hashlib.sha256(data).hexdigest()!="47b0592e8595553fcd370896a69f5163be243ab2a3513cd674ea19f51fcb11b1":
        raise ValueError("Expected JPathExecuteTests.cs from Json.NET 13.0.3")
    text=data.decode("utf-8-sig")
    expected=set()
    for line,s in enumerate(text.splitlines(),1):
        if s.strip().startswith("//"): continue
        for m in re.finditer(r'\.SelectTokens?\(\s*(@?")',s):
            expected.add((line,1+len(s[:m.start(1)].encode("utf-16-le"))//2))
    with tempfile.TemporaryDirectory() as work:
        folder=Path(work)/"graph"
        invoke(stream.BINARY,"stream",folder,"--semantic","--incremental","--segmented",
               data=b"".join(frames({path.name:text})))
        invoke(stream.BINARY,"verify",folder)
        graph=invoke(stream.BINARY,"export",folder)
    actual={(n["line"],n["column"]) for n in graph["nodes"] if n["kind"]=="embedded:jsonpath"}
    if len(expected)!=109 or expected!=actual: raise ValueError((expected-actual,actual-expected))
    print(json.dumps({"same_line_calls":len(expected),"located":len(actual),
                      "field_sites":sum(n["kind"]=="embedded:jsonpath-field" for n in graph["nodes"])}))


if __name__ == "__main__":
    stream.BINARY = sys.argv[1]
    if sys.argv[2:3]==["--newtonsoft"]:
        newtonsoft(Path(sys.argv[3]))
    else:
        unittest.main(argv=sys.argv[:1])
