"""Exercise XML query scanners through ordinary stream and delta ingestion."""
from collections import Counter
import hashlib
from pathlib import Path
import sys
import unittest
from xml.etree import ElementTree
import stream
from formats import edges
from stream import invoke

XSL = "http://www.w3.org/1999/XSL/Transform"


class Queries(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Use the verified graph from the latest cold or incremental build."""
        return invoke(stream.BINARY, "export", self.snapshot)

    def test_match_predicate(self):
        """Do not copy the literal part of a match predicate to a name or an edge."""
        self.flags = ["--semantic","--incremental","--segmented"]
        self.step({"a.xsl":f"""<xsl:stylesheet xmlns:xsl="{XSL}">
            <xsl:template match="row[@a='PRIVATE_LITERAL']"/>
            </xsl:stylesheet>"""})
        graph=self.graph()
        self.assertNotIn("PRIVATE_LITERAL",str(graph))
        self.assertEqual([n["name"] for n in graph["nodes"] if n["kind"]=="xslt-match"],["match"])

    def test_namespace_and_import(self):
        """Namespace URI and arity survive an alias and module replacement."""
        self.flags = ["--semantic", "--incremental", "--segmented"]
        source = '''import module namespace p = "urn:lib" at "lib/a.xqm";
          declare variable $limit := 10;
          declare function local:ask($v) { p:pick($v, $limit) };
          local:ask(7)'''
        lib = '''module namespace q = "urn:lib";
          declare function q:pick($v) {$v};
          declare function q:pick($v,$n) {$v + $n};'''
        self.step({"app/main.xq":source, "app/lib/a.xqm":lib, "other.xqm":lib})
        g = self.graph()
        self.assertIn(("app/main.xq", "includes", "app/lib/a.xqm"), edges(g))
        self.assertIn(("app/main.xq", "calls", "local:ask"), edges(g))
        self.assertIn(("local:ask", "uses", "limit"), edges(g))
        target = [e["target"] for e in g["links"] if e["relation"] == "calls" and
                  e["source"].startswith("app/main.xq:3:")]
        self.assertEqual(len(target), 1)
        self.assertTrue(target[0].startswith("app/lib/a.xqm:3:"))
        self.step({"app/lib/a.xqm":lib.replace("urn:lib", "urn:other")})
        self.assertNotIn(("local:ask", "calls", "q:pick"), edges(self.graph()))
        self.step({"app/lib/a.xqm":None})
        self.assertFalse(any(e[1] == "includes" for e in edges(self.graph())))
        self.step({"app/lib/a.xqm":lib})
        self.assertIn(("local:ask", "calls", "q:pick"), edges(self.graph()))

    def test_xpath(self):
        """Nested comments, doubled quotes and shadowed bindings stay separate."""
        self.step({"rows.xpath":'''(: $void (: /not/a/path :) :)
            for $x in /db/book[@id="a""/ghost/$bad"]
            return (let $x := $x/title return $x/@lang, $x/price)'''})
        g = self.graph()
        self.assertEqual(g["metadata"]["unresolved"], 0)
        self.assertEqual([n["name"] for n in g["nodes"] if n["kind"] == "xpath-step"],
                         ["db", "book", "title", "price"])
        self.assertEqual([n["name"] for n in g["nodes"] if n["kind"] == "xpath-attribute"],
                         ["id", "lang"])
        targets = Counter(e["target"].split(":")[1] for e in g["links"] if e["relation"] == "uses")
        self.assertEqual(targets, {"2":2, "3":1})

    def test_constructors(self):
        """Only enclosed expressions contribute calls inside literal XML."""
        self.step({"main.xquery":'''declare function local:f($x) { $x };
          <row title="{local:f(1)}">local:f(0)<!--{local:f(2)}--><q>{{local:f(3)}}</q>
            <![CDATA[{local:f(5)}]]>{local:f(4)}</row>'''})
        self.assertEqual(edges(self.graph()).count(("main.xquery", "calls", "local:f")), 2)

    def test_constructor_arity(self):
        """An empty XML element contributes one argument without fake calls."""
        self.step({"row.xq":"""declare function local:id($arg) { $arg };
                  local:id(<row title="local:id(1)"/>)"""})
        self.assertEqual(edges(self.graph()).count(("row.xq", "calls", "local:id")), 1)

    def test_limits(self):
        """Reject extreme nesting before unbounded descent or partial output."""
        self.step({"deep.xq":"some $x in "*500 + "1", "nested.xpath":"("*500 + "1" + ")"*500})
        self.assertEqual(sum(p["errors"] for p in self.graph()["metadata"]["providers"].values()), 2)

    def test_xslt(self):
        """Check aliasing, local shadowing, literal attributes and direct includes."""
        main = f'''<s:stylesheet xmlns:s="{XSL}" xmlns:f="urn:f">
          <s:include href="base.xsl"/>
          <s:variable name="code" select="1"/>
          <s:template match="/rows">
            <s:variable select="f:next($code)" name="code"/>
            <q title="{{$code}}" data="f:next(2)"/>
            <s:call-template name="header"/>
            <s:value-of select="&quot;f:next($code)&quot;"/>
            <!-- <s:call-template name="ghost"/> -->
            <s:call-template xmlns:s="urn:other" name="ghost"/>
          </s:template>
        </s:stylesheet>'''
        base = f'''<xsl:transform xmlns:xsl="{XSL}" xmlns:t="urn:f">
          <xsl:template name="header"/>
          <xsl:function name="t:next"><xsl:param name="n"/>
            <xsl:sequence select="$n+1"/>
          </xsl:function>
        </xsl:transform>'''
        self.step({"main.xslt":main, "base.xsl":base})
        g = self.graph()
        self.assertEqual(g["metadata"]["unresolved"], 0)
        self.assertIn(("main.xslt", "includes", "base.xsl"), edges(g))
        self.assertIn(("/rows", "calls", "header"), edges(g))
        self.assertIn(("code", "calls", "t:next"), edges(g))
        self.assertEqual(sum(e[1] == "calls" for e in edges(g)), 2)
        uses = sorted((e["line"], int(e["target"].split(":")[1])) for e in g["links"]
                      if e["source"].startswith("main.") and e["relation"] == "uses")
        self.assertEqual(uses, [(5,3), (6,5)])
        self.step({"base.xsl":None})
        self.assertFalse(any(e[1] == "calls" for e in edges(self.graph())))

    def test_competing_templates(self):
        """Adding a second import revokes an edge until a local template shadows both."""
        self.flags = ["--semantic", "--incremental", "--segmented"]
        sheet = '<xsl:stylesheet xmlns:xsl="' + XSL + '">{}</xsl:stylesheet>'
        header = '<xsl:template name="head"/>'
        imports = '<xsl:include href="a.xsl"/><xsl:include href="b.xsl"/>'
        caller = '<xsl:template name="entry"><xsl:call-template name="head"/></xsl:template>'
        self.step({"a.xsl":sheet.format(header), "b.xsl":sheet.format(""),
                   "main.xsl":sheet.format(imports+caller)})
        self.assertIn(("entry", "calls", "head"), edges(self.graph()))
        self.step({"b.xsl":sheet.format(header)})
        self.assertNotIn(("entry", "calls", "head"), edges(self.graph()))
        self.step({"main.xsl":sheet.format(imports+caller+header)})
        links = [e for e in self.graph()["links"] if e["relation"] == "calls"]
        self.assertEqual(len(links), 1)
        self.assertTrue(links[0]["target"].startswith("main.xsl:"))

    def test_malformed(self):
        """Do not expose partial facts from broken markup or declarations."""
        self.step({"bad.xsl":f'<xsl:template xmlns:xsl="{XSL}" name="first">',
                   "entities.xslt":'<!DOCTYPE root SYSTEM "file:///never"><root/>',
                   "bad.xql":"declare function local:f() { (:broken };",
                   "bad.xpath":"/name[true()"})
        g = self.graph()
        self.assertEqual(sum(p["errors"] for p in g["metadata"]["providers"].values()), 4)
        self.assertEqual(g["nodes"], [])

    def test_positions(self):
        """Astral characters and escaped quotes preserve original UTF-16 offsets."""
        code = "declare function local:id($v) {$v}; (: 🐈 :) local:id('a''b')"
        self.step({"input.xql":code})
        calls = [e for e in self.graph()["links"] if e["relation"] == "calls"]
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0]["column"], 1+len(code[:code.rindex("local:id")].encode("utf-16-le"))//2)

    @unittest.skipUnless("--sympy" in sys.argv, "supply pinned MathML stylesheet")
    def test_sympy(self):
        """Compare declarations and all named-template calls with an XML reader."""
        data = Path(sys.argv[sys.argv.index("--sympy")+1]).read_bytes()
        self.assertEqual(hashlib.sha256(data).hexdigest(),
                         "85a5fb7a664e7c3ebf9db9f90632bddc5f82f399924bc2a88006c806c5b56810")
        tree = ElementTree.fromstring(data)
        self.flags = ["--semantic", "--incremental", "--segmented"]
        self.step({"mmltex.xsl":data.decode()})
        graph = self.graph()
        counts = Counter(n["kind"] for n in graph["nodes"])
        tags = list(tree.iter("{"+XSL+"}template"))
        self.assertEqual(counts["xslt-template"], sum("name" in t.attrib for t in tags))
        self.assertEqual(counts["xslt-template"]+counts["xslt-match"], len(tags))
        for label in ["param", "variable"]:
            self.assertEqual(counts["xslt-"+label], len(list(tree.iter("{"+XSL+"}"+label))))
        self.assertEqual(Counter(e[2] for e in edges(graph) if e[1] == "calls"),
                         Counter(t.attrib["name"] for t in tree.iter("{"+XSL+"}call-template")))


if __name__ == "__main__":
    stream.BINARY = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
