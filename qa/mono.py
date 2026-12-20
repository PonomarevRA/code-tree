"""C# facts for Mono-style field receivers, property types and params arrays."""
from collections import Counter
from pathlib import Path
import sys
import unittest

import stream
from cache_check import rows

stream.BINARY = Path(sys.argv.pop(1)).resolve()


class Mono(unittest.TestCase):
    """Each step checks both indexed artifacts against an independent full build."""
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def calls(self):
        """Retain caller name and full target signature to distinguish overload changes."""
        graph = stream.invoke(stream.BINARY, 'export', self.snapshot)
        nodes = {n['id']: n for n in graph['nodes']}
        return Counter((nodes[e['source']]['name'], nodes[e['target']]['signature']) for e in graph['links'])

    def test_overload_delta(self):
        """A later static property disambiguates two constructors without retaining its body."""
        self.step({'Use.cs': 'using Lib; class App { void Run() { new Engine(Settings.Path); } }',
                   'Lib.cs': '''namespace Lib {
                       public class Engine { public Engine(string p) {} public Engine(int n) {} }
                   }'''})
        self.assertFalse(self.calls())
        text = 'public static class Settings { public static string Path => "MONO_MARKER"; }'
        change = self.step({'Settings.cs': text})
        self.assertEqual(change['rebound'], 2)
        self.assertEqual(self.calls(), {('Run', 'Lib.Engine.Engine(string)'): 1})
        for row in rows(self.snapshot):
            self.assertNotIn(b'MONO_MARKER', row)
        self.step({'Settings.cs': 'class Settings { public static int Path { get; } }'})
        self.assertEqual(self.calls(), {('Run', 'Lib.Engine.Engine(int)'): 1})
        self.step({'Settings.cs': 'class Settings { public int Path { get; } }'})
        self.assertFalse(self.calls())
        self.step({'Settings.cs': None})

    def test_receiver_delta(self):
        """Resolve the declared property type in the owner's namespace despite a namesake."""
        text = '''namespace Lib {
            public class Project { public Tasks Targets { get; } }
            public class Tasks { public void Copy() {} }
            public class Local { public void Copy() {} }
        }'''
        self.step({'Project.cs': text, 'Test.cs': '''using Lib;
            namespace Test {
                class Tasks { public void Copy() {} }
                class User { Project project; void Run() { project.Targets.Copy(); } }
            }'''})
        self.assertEqual(self.calls(), {('Run', 'Lib.Tasks.Copy()'): 1})
        self.step({'Project.cs': text.replace('Tasks Targets', 'Local Targets')})
        self.assertEqual(self.calls(), {('Run', 'Lib.Local.Copy()'): 1})
        self.step({'Project.cs': text.replace('public Tasks Targets', 'private Tasks Targets')})
        self.assertFalse(self.calls())
        self.step({'Project.cs': text.replace('public Tasks Targets', 'public static Tasks Targets')})
        self.assertFalse(self.calls())

    def test_shadowing(self):
        """This-qualified receivers select fields while local names shadow unqualified fields."""
        self.step({'Test.cs': '''class App {
            void Run(Other service) { service.Do(); this.service.Do(); }
            void Unknown(dynamic service) { service.Do(); }
            void Own() { service.Do(); }
            private readonly Service service = new Service();
        }''', 'Lib.cs': '''class Service { public void Do() {} }
                             class Other { public void Do() {} }'''})
        self.assertEqual(self.calls(), {('Run', 'Service.Do()'): 1, ('Run', 'Other.Do()'): 1,
                                        ('Own', 'Service.Do()'): 1})

    def test_ambiguous_import(self):
        """Two matching imported classes cannot supply a unique property owner."""
        text = '''namespace NS {
            public class Box { public Content Value { get; } }
            public class Content { public void Save() {} }
        }'''
        self.step({'Use.cs': 'using A; using B; class M { void Run(Box b) { b.Value.Save(); } }',
                   'A.cs': text.replace('NS', 'A'), 'B.cs': text.replace('NS', 'B')})
        self.assertFalse(self.calls())
        self.step({'B.cs': None})
        self.assertEqual(self.calls(), {('Run', 'A.Content.Save()'): 1})

    def test_params(self):
        """Verify the expanded, empty and array forms and reject incompatible arguments."""
        self.step({'A.cs': '''class App {
            void Check(string name, params string[] values) {}
            void Check(string name, string single) {}
            void Run(string[] args) {
                Check("example"); Check("single", "a"); Check("many", "a", "b");
                Check("array", args); Check("bad", 1, 2); Check();
            }
        }'''})
        self.assertEqual(self.calls(), {('Run', 'App.Check(string, string[])'): 3,
                                        ('Run', 'App.Check(string, string)'): 1})


if __name__ == '__main__':
    unittest.main()
