"""One detector, host strings and source-free incremental projections."""
import json
import sys
import unittest

import stream
from stream import invoke

CASES = {
    'sql': ('SELECT id FROM app.users JOIN teams t ON t.id = users.id', 'table', 'app.users'),
    'graphql': ('query Find($id: ID!) { me: user(id:$id) { name } }', 'field', 'user'),
    'html': ('<div data-x="hidden"><b>hi</b></div>', 'element', 'b'),
    'css': ('.card { color: #abc; }', 'property', 'color'),
    'liquid': ('{{ customer.name | upcase }}', 'filter', 'upcase'),
    'jinja': ('{% if user %}{{ user.name | upper }}{% endif %}', 'filter', 'upper'),
    'shell': ("echo 'secret' | grep ok", 'command', 'grep'),
    'powershell': ('Get-Process | Select-Object Id', 'command', 'Select-Object'),
    'dynamic-linq': ('Age > @0 && Name.Contains("abc")', 'function', 'Contains'),
    'jsonata': ('$sum(Order.Items.Price)', 'function', '$sum'),
    'jmespath': ('people[?age > `20`].name', 'field', 'name'),
}


def recognize(value, *args):
    """Pass only the decoded fragment via stdin."""
    return invoke(stream.BINARY, 'detect-language', *args, data=value.encode())


class Detection(unittest.TestCase):
    def test_languages(self):
        """Confirm the public labels independently of a host file."""
        cases = {key: row[0] for key, row in CASES.items()}
        cases.update(regex=r'^[A-Z]+\d{2}$', xpath='//book[@id]',
                     xquery='for $b in /books return $b', jsonpath='$.store.book[*].title')
        for language, sample in cases.items():
            with self.subTest(language=language):
                result = recognize(sample)
                self.assertEqual(result['language'], language)
                self.assertTrue(0 < result['score'] <= 100 and result['reason'])
                self.assertNotIn(sample, json.dumps(result))

    def test_context(self):
        """A short ambiguous expression can be identified by its receiving API."""
        for api, value, language in [('jmespath.search', 'foo.bar', 'jmespath'),
                                     ('Jinja2', '{{ name }}', 'jinja'),
                                     ('Liquid', '{{ name }}', 'liquid'),
                                     ('Regex', 'abc', 'regex')]:
            with self.subTest(api=api):
                self.assertEqual(recognize(value)['language'], 'unknown')
                self.assertEqual(recognize(value, '--context', api)['language'], language)

    def test_abstain(self):
        """File names, ordinary prose and log messages have no language."""
        for value in ['', '/usr/local/bin', '//server/share', 'https://example.com/a',
                      'Select a value from the list', 'INFO user logged in', '{{ name }}',
                      '//line ::', '/*line ::*/', '//line foo::123abc', '/doc/child::9',
                      'items.price', 'foo.bar', 'a < b && c > d', '{"id": 42}', 'x' * 16384]:
            with self.subTest(value=value[:40]):
                got = recognize(value)
                self.assertEqual((got['language'], got['score']), ('unknown', 0))

    def test_invalid(self):
        """Reject oversized and malformed inputs without partial decoding."""
        for data in (b'\xff', b'q\x00', b'x' * 16385):
            invoke(stream.BINARY, 'detect-language', data=data, fail=True)
        invoke(stream.BINARY, 'detect-language', '--context', 'x' * 257, fail=True)


class Fragments(unittest.TestCase):
    step = stream.Streaming.step

    def setUp(self):
        """Compare each incremental graph against a fresh build in reverse order."""
        stream.Streaming.setUp(self)
        self.flags = ['--semantic', '--incremental', '--segmented']

    def graph(self):
        """Only successful host scans may satisfy a negative test."""
        graph = invoke(stream.BINARY, 'export', self.snapshot)
        for stats in graph['metadata']['providers'].values():
            self.assertEqual(stats['errors'], 0)
        return graph

    def test_links(self):
        """Each static literal yields a root and a correctly located child."""
        files = {}
        for key, (value, _, _) in CASES.items():
            files[key + '.py'] = 'def read():\n    return ' + json.dumps(value) + '\n'
        self.step(files)
        graph = self.graph()
        owners = {link['target']: link['source'] for link in graph['links']
                  if link['relation'] == 'contains'}
        for key, (_, kind, name) in CASES.items():
            with self.subTest(key=key):
                path = key + '.py'
                nodes = [n for n in graph['nodes'] if n['file'] == path]
                roots = [n for n in nodes if n['kind'] == 'embedded:' + key]
                self.assertEqual(len(roots), 1, nodes)
                root = roots[0]
                self.assertIn(root['id'], owners)
                children = [n for n in nodes if n['kind'] == f'embedded:{key}:{kind}' and n['name'] == name]
                self.assertEqual(len(children), 1, nodes)
                child = children[0]
                self.assertEqual(owners.get(child['id']), root['id'])
                line = files[path].splitlines()[1]
                self.assertEqual((child['line'], child['column']), (2, line.index(name, 10) + 1))

    def test_go_directives(self):
        """Keep XPath axes distinct from line directives in the Go compiler tests."""
        for path in ['/books/child::book', '//book[ancestor::library]', '/books/ child :: book',
                     '//a/descendant-or-self::*', '//book[child::author and parent::shelf]']:
            self.assertEqual(recognize(path)['language'], 'xpath', path)
        self.step({'lines.go': 'package p\nfunc check(){ f("//line ::", "/*line ::*/", "//line foo::123abc") }'})
        self.assertFalse(any('xpath' in node['kind'] for node in self.graph()['nodes']))

    def test_hosts(self):
        """Exercise language-specific quote handling and API names."""
        self.step({
            'Example.cs': 'class Q { void F(){ var users = db.Query<User>(@"SELECT x FROM Users"); } }',
            'Example.java': 'class Q { void f(){ stmt.executeQuery("SELECT x FROM Users"); } }',
            'ef.cs': 'class E { void F(){ db.Users.FromSqlRaw("""SELECT x FROM Users"""); } }',
            'a.ts': 'const q = gql`query Data { viewer { name } }`;',
            'b.js': 'const q = "query Data { viewer { name } }";',
            'a.go': 'package a\nfunc f(){ db.Query(`SELECT x FROM Users`) }',
            'b.rs': 'fn f() { let x = r#"SELECT x FROM Users"#; }',
            'a.cpp': 'void f(){ auto q = R"x(SELECT x FROM Users)x"; }',
            'b.c': 'void f(){ const char *s = "SELECT x FROM Users"; }',
        })
        nodes = self.graph()['nodes']
        self.assertCountEqual([n['file'] for n in nodes if n['kind'] in ('embedded:sql', 'embedded:graphql')],
                              list(self.files))

    def test_incomplete_query_in_host(self):
        """An unfinished SQL literal must not reject its C# host or a sibling query."""
        host = 'class Q { void Run(){ db.Query("SELECT id FROM ignored WHERE id IN ("); db.Query("SELECT id FROM kept"); } }'
        for value in (host, host.replace('IN (', 'IN (1)'), host):
            self.step({'Example.cs': value})
            nodes = self.graph()['nodes']
            tables = [n['name'] for n in nodes if n['kind'] == 'embedded:sql:table']
            self.assertCountEqual(tables, ['kept'] if value == host else ['ignored', 'kept'])

    def test_reject(self):
        """No facts from incomplete fragments, comments or interpolations."""
        self.step({'bad.js': '''
// query("SELECT * FROM fake")
let a = `SELECT * FROM users WHERE id = ${id}`;
let b = "SELECT * FROM foo" /* append */ + extra;
let c = prefix + /* append */ "SELECT * FROM fake";
let multi = "SELECT * FROM fake" /* append */
   + extra;
let other = prefix + // append
   "SELECT * FROM fake";
let d = "SELECT * FROM users WHERE x = (";
let e = "query Broken { field";
let s = "Select a value from the list";
''', 'f.py': 'x = f"SELECT * FROM users WHERE id = {identifier}"\n'})
        self.assertFalse([n for n in self.graph()['nodes'] if n['kind'].startswith('embedded:')])

    def test_limits(self):
        """Refuse truncated graphs when the number or length of tokens exceeds the budget."""
        too_many = '<div>' + '<br>' * 256 + '</div>'
        too_long = 'SELECT id FROM ' + 'x' * 129
        self.step({'a.py': f'a = "{too_many}"\nb = "{too_long}"\nc = "SELECT id FROM good"\n'})
        nodes = self.graph()['nodes']
        tables = [n['name'] for n in nodes if n['kind'] == 'embedded:sql:table']
        self.assertEqual(tables, ['good'])
        self.assertFalse([n for n in nodes if n['kind'] == 'embedded:html'])

    def test_projection(self):
        """Keep quoted private values out of facts and locate names after escapes."""
        source = r'''def read():
    return "SELECT '🐈SENTINEL_8493'\nFROM " "products"
'''
        self.step({'a.py': source, 'keep.py': 'def keep(): pass\n'})
        nodes = self.graph()['nodes']
        tables = [n for n in nodes if n['kind'] == 'embedded:sql:table']
        self.assertEqual([n['name'] for n in tables], ['products'])
        prefix = source.splitlines()[1].split('products')[0]
        self.assertEqual((tables[0]['line'], tables[0]['column']), (2, len(prefix.encode('utf-16-le')) // 2 + 1))
        for path in self.snapshot.iterdir():
            self.assertNotIn(b'SENTINEL_8493', path.read_bytes())
        self.step({'a.py': source.replace('products', 'orders')})
        self.step({'a.py': None})
        self.assertFalse([n for n in self.graph()['nodes'] if n['kind'].startswith('embedded:')])

    def test_database_calls(self):
        """Recognize transactional statements and conflict clauses only with SQL evidence."""
        self.step({'db.py': r"""def run(db):
    db.execute('BEGIN IMMEDIATE')
    db.executemany('INSERT OR IGNORE INTO orders(id) VALUES (?)', rows)
    db.executescript('-- ignore SELECT * FROM fake\n /* note */ SELECT 1 AS one')
    db.execute('PRAGMA page_size')
    db.execute('DROP TABLE orders')
    return 'begin'
"""})
        nodes = self.graph()['nodes']
        def names(kind):
            return [n['name'] for n in nodes if n['kind'] == 'embedded:sql:' + kind]
        self.assertCountEqual(names('statement'), ['BEGIN', 'INSERT', 'SELECT', 'PRAGMA', 'DROP'])
        self.assertCountEqual(names('table'), ['orders', 'orders'])

    def test_roles(self):
        """Use receiver and argument position before inferring an ambiguous dialect."""
        self.step({
            'a.cs': 'class A { bool F() { return Regex.IsMatch("$.secret", pattern); } }',
            'b.py': '''def run():
    re.search('(ok)', '^fake$')
    jmespath.search('user.id', 'private.name')
    print('$.hidden')
    print('SELECT * FROM private')
    return jsonata('$.orders')
''',
            'c.js': 'const q = "SELECT * FROM orders WHERE a IS NOT DISTINCT FROM b";',
        })
        nodes = self.graph()['nodes']
        self.assertFalse([n for n in nodes if n['kind'] == 'embedded:jsonpath'])
        self.assertEqual([n['file'] for n in nodes if n['kind'] == 'embedded:regex'], ['b.py'])
        for kind, expected in [('jsonata:field', ['orders']), ('jmespath:field', ['user', 'id']),
                               ('sql:table', ['orders'])]:
            self.assertCountEqual([n['name'] for n in nodes if n['kind'] == 'embedded:' + kind], expected)

    def test_default(self):
        """The default non-semantic pipeline does not expand strings."""
        self.flags = []
        self.step({'a.py': 'x = "SELECT * FROM products"\n'})
        self.assertFalse([n for n in self.graph()['nodes'] if n['kind'].startswith('embedded:')])


if __name__ == '__main__':
    stream.BINARY = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
