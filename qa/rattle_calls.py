"""Check exact Rattle module and constructor identities across streamed revisions."""
import sys
import unittest

import stream
from stream import invoke


class RattleCalls(unittest.TestCase):
    """Exercise basic and semantic providers, comparing updates to reversed clean builds."""

    step = stream.Streaming.step

    def setUp(self):
        """Use a separate source-free snapshot per test."""
        stream.Streaming.setUp(self)
        self.flags = ["--semantic", "--incremental", "--segmented"]

    def links(self):
        """Return resolved use and call sites with target kinds and unresolved names."""
        graph = invoke(stream.BINARY, "export", self.snapshot)
        self.assertEqual(graph["metadata"]["providers"]["native-rattle"]["errors"], 0)
        nodes = {n["id"]: n for n in graph["nodes"]}
        links = []
        for edge in graph["links"]:
            if edge["relation"] not in {"uses", "calls"}:
                continue
            source, target = nodes[edge["source"]], nodes[edge["target"]]
            self.assertEqual(source["file"].split("/")[0], target["file"].split("/")[0])
            links.append((source["name"], edge["relation"], target["name"], target["kind"]))
        missed = [site["name"] for n in nodes.values() for site in n.get("unresolved", [])]
        return links, missed

    def test_reexports(self):
        """Keep each explicit public hop and do not expose private or anonymous imports."""
        module = """pub use crate::parts::{Ready as Status, Runner};
pub(crate) use crate::parts::Token;
use crate::parts::Private;
pub use crate::parts::Hidden as _;
"""
        files = {
            "pkg/src/api.rt": module,
            "pkg/src/parts.rt": "struct Ready; struct Runner; struct Token; struct Private; struct Hidden;",
            "pkg/src/main.rt": "use crate::api::{Status, Runner, Token, Private, Hidden};",
        }
        self.step(files)
        links, missed = self.links()
        self.assertCountEqual(missed, ["Private", "Hidden"])
        for name in ("Status", "Runner", "Token"):
            self.assertIn((name, "uses", name, "import"), links)
        self.assertIn(("Status", "uses", "Ready", "struct"), links)
        self.step({"pkg/src/api.rt": module.replace("pub use", "use")})
        self.assertCountEqual(self.links()[1], ["Status", "Runner", "Private", "Hidden"])

    def test_grouped_self(self):
        """A grouped self imports its enclosing module for qualified references."""
        self.flags = []
        self.step({"pkg/src/units/worker.rt": "pub fn start() {}",
                   "pkg/src/run.rt": """use crate::units::worker::{self, start as run};
fn check() { worker::start(); run(); external::start(); }
"""})
        links, missed = self.links()
        self.assertIn(("worker", "uses", "pkg/src/units/worker.rt", "module"), links)
        self.assertEqual(links.count(("check", "calls", "start", "function")), 2)
        self.assertEqual(missed, ["start"])

    def test_crate_boundary(self):
        """A super path cannot leave its crate and match another package on disk."""
        self.step({"pkg/src/lib.rt": "pub fn here() {}",
                   "pkg/src/part.rt": """use super::super::super::other::src::outside;
fn run() { super::here(); outside(); super::super::super::other::src::outside(); }
""", "other/src/lib.rt": "pub fn outside() {}"})
        links, missed = self.links()
        self.assertEqual(links, [("run", "calls", "here", "function")])
        self.assertEqual(missed, ["outside"] * 3)

    def test_constructors(self):
        """Recognize tuple constructors and patterns without inventing runtime calls."""
        source = """pub enum Status<T> {
    #[attr(flag, option)] Ready(T, T),
    Count = tag(1, 2),
    Empty, Named { member: T },
}
pub struct Pair<T>(T, T);
impl Status { fn make() { Self::Ready(1, 2); } }
"""
        caller = """use crate::types::{Pair, Status as State};
use crate::types::Status::Ready as Found;
fn run() {
    let Pair(a, b) = Pair(1, 2);
    Pair(a, b);
    State::Ready(1, 2);
    Found(3, 4);
    State::Empty(); State::Named(); State::member(); Other::Ready(1, 2);
}
"""
        self.step({"pkg/src/types.rt": source, "pkg/src/use_it.rt": caller,
                   "other/src/types.rt": source})
        links, missed = self.links()
        self.assertCountEqual(missed, ["Empty", "Named", "member", "Ready"])
        self.assertFalse(any(edge[1] == "calls" for edge in links))
        self.assertEqual(links.count(("run", "uses", "Pair", "struct")), 3)
        self.assertEqual(links.count(("run", "uses", "Ready", "rattle-variant")), 2)
        self.assertEqual(links.count(("make", "uses", "Ready", "rattle-variant")), 2)
        self.step({"pkg/src/types.rt": source.replace("Ready(T, T)", "Ready")})
        links, missed = self.links()
        self.assertEqual(missed.count("Ready"), 3)
        self.assertIn("Found", missed)
        self.assertNotIn(("run", "uses", "Ready", "rattle-variant"), links)

    def test_changed_kind(self):
        """Changing a tuple constructor into a function must invalidate the relation kind."""
        self.step({"pkg/src/types.rt": "pub struct Wrap(u8);",
                   "pkg/src/main.rt": "use crate::types::Wrap; fn main() { Wrap(0); }"})
        self.assertIn(("main", "uses", "Wrap", "struct"), self.links()[0])
        self.step({"pkg/src/types.rt": "pub fn Wrap(x: u8) {}"})
        self.assertIn(("main", "calls", "Wrap", "function"), self.links()[0])

    def test_forwarded_targets(self):
        """Follow explicit public chains to a function, type and its separately defined method."""
        definitions = """pub enum Result { Found(u8) }
pub struct Pair(u8);
pub struct Device;
pub fn worker() {}
pub fn replacement() {}
"""
        api = "pub use crate::types::{Result as State, Pair, Device, worker as start};"
        main = """use crate::front::{State as Choice, Pair, Client, start as run};
impl Client { fn info() {} }
fn check() { Choice::Found(0); Pair(1); Client::open(); run(); }
"""
        files = {
            "pkg/src/types.rt": definitions,
            "pkg/src/impls.rt": "impl crate::types::Device { pub fn open() {} }",
            "pkg/src/api.rt": api,
            "pkg/src/front.rt": "pub use crate::api::{State, Pair, Device as Client, start};",
            "pkg/src/main.rt": main,
            "other/src/types.rt": definitions,
        }
        self.step(files)
        links, missed = self.links()
        self.assertFalse(missed)
        for edge in [("Client", "uses", "Device", "struct"),
                     ("check", "uses", "Found", "rattle-variant"),
                     ("check", "uses", "Pair", "struct"),
                     ("check", "calls", "open", "method"),
                     ("check", "calls", "worker", "function")]:
            self.assertIn(edge, links)
        self.step({"pkg/src/api.rt": api.replace("worker", "replacement")})
        links, missed = self.links()
        self.assertFalse(missed)
        self.assertIn(("check", "calls", "replacement", "function"), links)
        self.assertNotIn(("check", "calls", "worker", "function"), links)
        self.step({"pkg/src/impls.rt": None})
        self.assertEqual(self.links()[1], ["open"])
        self.step({"pkg/src/impls.rt": files["pkg/src/impls.rt"]})
        self.assertFalse(self.links()[1])
        self.step({"pkg/src/types.rt": definitions.replace("Found(u8)", "Lost(u8)")})
        self.assertEqual(self.links()[1], ["Found"])

    def test_module_alias(self):
        """After a caller-only edit, a module alias still finds its member provider."""
        caller = "use crate::api::engine; fn run() { engine::start(); }"
        self.step({"pkg/src/api.rt": "pub use crate::worker as engine;",
                   "pkg/src/worker.rt": "pub fn start() {} pub fn stop() {}",
                   "pkg/src/main.rt": caller})
        self.assertIn(("run", "calls", "start", "function"), self.links()[0])
        self.step({"pkg/src/main.rt": caller.replace("start", "stop")})
        self.assertIn(("run", "calls", "stop", "function"), self.links()[0])
        self.step({"pkg/src/worker.rt": "pub fn start() {}"})
        self.assertEqual(self.links()[1], ["stop"])

    def test_cycles(self):
        """No cycle or competing re-export can select a bare helper of the same name."""
        self.flags = []
        self.step({"pkg/src/a.rt": "pub use crate::b::go;",
                   "pkg/src/b.rt": "pub use crate::a::go;",
                   "pkg/src/c.rt": "pub fn go() {}",
                   "pkg/src/main.rt": "fn check() { crate::a::go(); }"})
        self.assertEqual(self.links()[1], ["go"])
        self.step({"pkg/src/b.rt": "pub use crate::c::go;"})
        self.assertIn(("check", "calls", "go", "function"), self.links()[0])
        self.step({"pkg/src/b.rt": "pub use crate::c::go; pub use crate::d::go;",
                   "pkg/src/d.rt": "pub fn go() {}"})
        links, missed = self.links()
        self.assertIn("go", missed)
        self.assertFalse(any(edge[0] == "check" for edge in links))

    def test_conflicting_aliases(self):
        """Report ambiguous imported names at the call site in either import order."""
        names = ["use crate::a::work as run;", "use crate::b::work as run;"]
        caller = "fn check() { run(); run::child(); }"
        self.step({"pkg/src/a.rt": "pub fn work() {}",
                   "pkg/src/b.rt": "pub fn work() {} pub mod work { pub fn child() {} }",
                   "pkg/src/main.rt": "".join(names) + caller})
        for order in (names, names[::-1]):
            self.step({"pkg/src/main.rt": "".join(order) + caller})
            links, missed = self.links()
            self.assertIn("run", missed)
            self.assertIn("child", missed)
            self.assertFalse(any(edge[0] == "check" for edge in links))

    def test_duplicate_targets(self):
        """Two candidates with the same full constructor key must stay ambiguous."""
        self.step({"pkg/src/types.rt": "pub enum Choice { Yes(u8) }",
                   "pkg/src/types/mod.rt": "pub enum Choice { Yes(u8) }",
                   "pkg/src/main.rt": "fn main() { crate::types::Choice::Yes(1); }"})
        links, missed = self.links()
        self.assertEqual(missed, ["Yes"])
        self.assertFalse(links)
        self.step({"pkg/src/types/mod.rt": None})
        self.assertEqual(self.links()[0], [("main", "uses", "Yes", "rattle-variant")])


if __name__ == "__main__":
    stream.BINARY = sys.argv.pop(1)
    unittest.main()
