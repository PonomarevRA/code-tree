"""End-to-end C# value flow and null evidence over native snapshots."""
from pathlib import Path
import sys
import tempfile
import unittest

from stream import frames, invoke


class Trace(unittest.TestCase):
    """Select tokens by text to keep the intended cursor clear in each case."""

    def build(self, body, *, extra=None, flags=('--incremental', '--semantic', '--segmented')):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)/'sources'
        self.root.mkdir()
        self.files = {'A.cs': 'class A {\n'+body+'\n}\n', **(extra or {})}
        for name, content in self.files.items():
            (self.root/name).write_text(content, encoding='utf-8')
        self.snapshot = self.root.parent/'snapshot'
        invoke(BINARY, 'build', self.root, self.snapshot, *flags)

    def at(self, marker, offset=0, name='A.cs'):
        data = self.files[name]
        prefix = data[:data.index(marker)+offset]
        column = 1+len(prefix.rsplit('\n', 1)[-1].encode('utf-16-le'))//2
        return f'{name}:{prefix.count(chr(10))+1}:{column}'

    def trace(self, *points, options=(), fail=False):
        args = [item for point in points for item in ('--at', point)]
        return invoke(BINARY, 'trace', self.snapshot, '--source', self.root, *args, *options, fail=fail)

    def test_cross_file(self):
        self.build("""static void Safe(int? a) { if (a == null) return; B.Relay(a); }
static void Risk(int? b) { B.Relay(b); }""", extra={
            'B.cs': """class B {
  public static void Relay(int? x) { var copy = x; Show(copy); }
  static void Show(int? num) { if (num == null) return; }
}"""})
        point = self.at('num ==', 1, 'B.cs')
        result = self.trace(point)
        self.assertEqual(result['status'], 'complete')
        self.assertEqual(result['parsedFiles'], 2)
        self.assertEqual(result['roots'][0]['coverage'], 'mixed')
        by_method = {v['method']: v for v in result['nodes'] if v['kind']=='read'}
        self.assertEqual(by_method['A.Safe(int?)']['guard']['line'], 2)
        self.assertEqual(by_method['A.Risk(int?)']['coverage'], 'unproven')
        self.assertEqual(sum(e['relation']=='argument' for e in result['edges']), 3)
        self.assertIn('assign', {e['relation'] for e in result['edges']})

    def test_all_guarded(self):
        self.build("""static void Test(string num) { if (num == null) return; }
static void One(string x) { if (x is null) throw new System.Exception(); Test(x); }
static void Two(string y) { if (y != null) Test(y); }""", flags=('--incremental',))
        result = self.trace(self.at('num =='))
        self.assertEqual(result['roots'][0]['coverage'], 'guarded')
        self.assertEqual({v['guard']['line'] for v in result['nodes'] if 'guard' in v}, {3,4})

    def test_assignment_invalidates_check(self):
        self.build("""static void Test(string n) { if (n == null) return; }
static void Reset(string s) { if (s == null) return; s = null; Test(s); }""")
        point = self.at('n ==')
        result = self.trace(point)
        self.assertEqual(result['roots'][0]['coverage'], 'null-path')
        self.assertFalse(any('guard' in v for v in result['nodes']))
        forward = self.trace(self.at('s =='), options=('--direction', 'forward'))
        self.assertFalse(any('.Test(' in v['method'] for v in forward['nodes']))

    def test_named_arguments_and_return_context(self):
        self.build("""static string Pick(string left, string right) { return right; }
static void Run(string arg) {
    if (arg is null) return;
    var good = Pick(right: arg, left: null);
    var bad = Pick(right: null, left: arg);
    if (good == null) return;
    if (bad == null) return;
}""")
        one, two = self.at('good =='), self.at('bad ==')
        result = self.trace(one, two, one)
        roots = result['roots']
        self.assertEqual(roots[0], roots[2])
        self.assertEqual([r['coverage'] for r in roots], ['guarded','null-path','guarded'])
        contexts = {v['context'] for v in result['nodes'] if '.Pick(' in v['method']}
        self.assertEqual(len(contexts), 2)
        self.assertNotIn(0, contexts)
        forward = self.trace(self.at('arg is'), options=('--direction', 'forward'))
        self.assertIn('good', {n['name'] for n in forward['nodes']})
        self.assertNotIn('bad', {n['name'] for n in forward['nodes']})

    def test_nested_calls_and_both(self):
        self.build("""static string Echo(string value) => value;
static void Check(string arg) {
    if (arg == null) return;
    var copy = Echo(Echo(arg));
    if (copy == null) return;
}""")
        start, end = self.at('arg =='), self.at('copy ==')
        result = self.trace(start, end, options=('--direction', 'both'))
        self.assertEqual([r['coverage'] for r in result['roots']], ['unproven', 'guarded'])
        self.assertEqual(sum(e['relation']=='result' for e in result['edges']), 2)
        self.assertEqual(len(set(map(str, result['edges']))), len(result['edges']))

    def test_incomplete_callers_and_budget(self):
        self.build("""static void Test(string n) { if (n == null) return; }
static void Send(string x) { while (true) { Test(x); } }""")
        point = self.at('n ==')
        result = self.trace(point)
        self.assertEqual(result['status'], 'partial')
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        limited = self.trace(point, options=('--budget', '1'))
        self.assertEqual(limited['status'], 'budget-exhausted')
        self.assertEqual(limited['visited'], 1)
        self.assertEqual(limited['roots'][0]['coverage'], 'unknown')

    def test_recursion(self):
        self.build("""static void Loop(string value) { Loop(value); }""")
        result = self.trace(self.at('value);'))
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        self.assertLess(result['visited'], 5)

    def test_unrelated_later_loop_and_archive(self):
        self.build("""static void Test(string n) {
    if (n == null) return;
    while (true) { }
}
static void Caller(string arg) { if (arg is not null) Test(arg); }""",
                   flags=('--semantic','--incremental','--archive','--segmented'))
        point = self.at('n ==')
        result = self.trace(point)
        self.assertEqual(result['roots'][0]['coverage'], 'guarded')
        forward = self.trace(point, options=('--direction', 'forward'))
        self.assertEqual(forward['status'], 'partial')

    def test_unknown_external_and_conditional_return(self):
        self.build("""static string Maybe(string input) {
    if (input is null) return null;
    return input;
}
static void Test(string token) {
    var external = Foreign.Load();
    if (external is null) return;
    var maybe = Maybe(token);
    if (maybe is null) return;
}""")
        result = self.trace(self.at('external is'), self.at('maybe is'))
        self.assertEqual(result['status'], 'partial')
        self.assertEqual([r['coverage'] for r in result['roots']], ['unknown','mixed'])

    def test_variadic_does_not_alias_first_element(self):
        self.build("""static void Sink(string fixedArg, params string[] values) {
    if (values == null) return;
    if (fixedArg == null) return;
}
static void Caller(string s) { if (s == null) return; Sink(s, s, ""); }""")
        result = self.trace(self.at('values =='), self.at('fixedArg =='))
        self.assertEqual(result['status'], 'partial')
        self.assertEqual([r['coverage'] for r in result['roots']], ['unknown','guarded'])
        self.assertEqual(sum(e['relation']=='argument' for e in result['edges']), 1)

    def test_forwarded_array_and_plain_interpolation(self):
        self.build("""static void Sink(params string[] values) { if (values == null) return; }
static void Pass(string key, params string[] items) {
    if (items is null) return;
    var label = $"{{{key}}}";
    Sink(items);
}""")
        result = self.trace(self.at('values =='))
        self.assertEqual(result['roots'][0]['coverage'], 'guarded')
        self.assertEqual(sum(e['relation']=='argument' for e in result['edges']), 1)

    def test_unknown_consumer_preserves_known_input(self):
        self.build("""static void Test(string x) {
    if (x is null) return;
    System.Console.WriteLine(x);
}""")
        point = self.at('x);')
        back = self.trace(point)
        both = self.trace(point, options=('--direction', 'both'))
        self.assertEqual(back['roots'][0]['coverage'], 'guarded')
        self.assertEqual(both['roots'], back['roots'])
        self.assertEqual(both['status'], 'partial')
        self.assertTrue(both['nodes'][0]['incompleteEffects'])

    def test_null_branch_retains_check(self):
        self.build("""static void Check(string value) {}
static void Test(string x) { if (x != null) return; Check(x); }""")
        forward = self.trace(self.at('x !='), options=('--direction','forward'))
        self.assertIn('value', {n['name'] for n in forward['nodes']})
        back = self.trace(self.at('x);'))
        self.assertEqual(back['roots'][0]['coverage'], 'null-path')
        self.assertIn('check', {n['kind'] for n in back['nodes']})

    def test_position_utf16(self):
        self.build('static void Run(string x) { /* 🌊 */ if (x == null) return; }')
        point = self.at('x ==')
        result = self.trace(point)
        self.assertEqual(result['nodes'][0]['column'], int(point.split(':')[-1]))
        self.assertEqual(result['roots'][0]['coverage'], 'unproven')

    def test_relocated_method_on_new_generation(self):
        self.build('static void Test(string x) { if (x == null) return; }',
                   flags=('--incremental', '--semantic', '--segmented', '--docs'))
        first = self.trace(self.at('x =='))
        self.assertEqual(first['roots'][0]['coverage'], 'unproven')
        # Insert an earlier file and move the declaration in the original.
        change = {'0.cs': 'class Before { static void Call(string a) { if(a!=null) A.Test(a); } }',
                  'A.cs': '\n'+self.files['A.cs'].replace('static void', 'public static void')}
        self.files.update(change)
        for name, text in change.items():
            (self.root/name).write_text(text)
        updated = self.root.parent/'updated'
        invoke(BINARY, 'update', self.snapshot, updated, data=b''.join(frames(change)))
        self.snapshot = updated
        result = self.trace(self.at('x =='), self.at('a!=', name='0.cs'))
        self.assertEqual(result['roots'][0]['coverage'], 'guarded')
        self.assertEqual(result['nodes'][0]['method'], 'A.Test(string)')
        self.assertEqual(result['nodes'][0]['line'], 3)
        self.assertIn('argument', {e['relation'] for e in result['edges']})

    def test_http_to_flush(self):
        """Keep a complete connected path from a body element to the candidate write."""
        files = Path(__file__).with_name('trace_http')
        self.build('', extra={p.name: p.read_text() for p in files.iterdir()
                              if p.suffix in ('.cs', '.csproj')})
        start = self.at('request,', name='Controller.cs')
        check = self.at('Num ==', name='Controller.cs')
        store = self.at('SaveChanges', name='Controller.cs')
        forward = self.trace(start, options=('--direction','forward'))
        self.assertEqual(forward['nodes'][0]['source'], 'http-binding')
        self.assertEqual([n['name'] for n in forward['nodes'] if n.get('candidate')],
                         ['Add', 'SaveChangesAsync'])
        self.assertTrue(any(n['kind']=='check' and n['file']=='Controller.cs'
                            for n in forward['nodes']))
        for point in (check, store):
            result = self.trace(point)
            self.assertEqual(result['roots'][0]['coverage'], 'unknown')
            self.assertEqual(result['status'], 'partial')
            origins = [n for n in result['nodes'] if n.get('source')]
            self.assertEqual([n.get('projection') for n in origins], ['Items[].Num'])
            relations = {e['relation'] for e in result['edges']}
            self.assertTrue({'argument','element','project','terminal','member-write',
                             'member-state','await','result'} <= relations)
            self.assertEqual('flush' in relations, point==store)
        low = self.trace(store, options=('--budget','2'))
        self.assertEqual(low['status'], 'budget-exhausted')
        self.assertEqual(low['visited'], 2)

    def test_member_argument_isolation(self):
        """A DTO guard is not a proof about its fields, even with aliases and names."""
        self.build("""static void Inspect(Row dto) {
    if (dto.Num == null) return;
    if (dto.Num2 == null) return;
}
static void Relay(Row x) { Inspect(dto: x); }
static void Post([FromQuery] string key, string other) {
    var one = new Row { Num = other, Num2 = null };
    var two = new Row { Num = other };
    var alias = one;
    if (key == null) return;
    alias.Num = key;
    Relay(one);
}""")
        num, other = self.at('Num =='), self.at('Num2 ==')
        result = self.trace(num, other)
        self.assertEqual([r['coverage'] for r in result['roots']], ['guarded', 'null-path'])
        self.assertNotIn('other', {n['name'] for n in result['nodes']})
        self.assertIn('key', {n['name'] for n in result['nodes']})
        forward = self.trace(self.at('key, '), options=('--direction','forward'))
        self.assertEqual([n['name'] for n in forward['nodes'] if n['method'].startswith('A.Inspect')
                          and n['kind']=='check'], ['Num'])
        stale = self.trace(self.at('other)'), options=('--direction','forward'))
        self.assertFalse(any('Inspect' in n['method'] for n in stale['nodes']))

    def test_member_write_back(self):
        """Only the matching parameter and invocation can change a caller's object."""
        self.build("""static void Set(Row target, string value) { target.Num = value; }
static void Bind([FromRoute] string first, string second) {
    var left = new Row();
    var right = new Row();
    Set(value: first, target: left);
    Set(right, second);
    if (left.Num == null) return;
    if (right.Num == null) return;
}""")
        point = self.at('left.Num', 5)
        result = self.trace(point)
        self.assertEqual({n['name'] for n in result['nodes'] if n.get('source')}, {'first'})
        self.assertFalse({'second','right'} & {n['name'] for n in result['nodes']})
        self.assertIn('write-back', {e['relation'] for e in result['edges']})
        forward = self.trace(self.at('first,'), options=('--direction','forward'))
        self.assertEqual([n['line'] for n in forward['nodes'] if n['kind']=='check'], [8])
        self.assertFalse(any(n['name']=='right' for n in forward['nodes']))

    def test_write_back_kills_only_overwritten_member(self):
        """Pass the new field and preserve its sibling across another call."""
        self.build("""static void Change(Row dst, string source) { dst.Num = source; }
static void Send(Row sent) {
    if (sent.Num == null) return;
    if (sent.Code == null) return;
}
static void Map(string old, string fresh, string token) {
    var row = new Row { Num = old, Code = token };
    Change(row, fresh);
    Send(row);
}""")
        for marker, expected in [('Num ==', 'fresh'), ('Code ==', 'token')]:
            result = self.trace(self.at(marker))
            inputs = {n['name'] for n in result['nodes'] if n['kind']=='parameter'
                      and '.Map(' in n['method']}
            self.assertEqual(inputs, {expected})
        for marker, expected in [('fresh,', ['Num']), ('token)', ['Code']), ('old,', [])]:
            result = self.trace(self.at(marker), options=('--direction','forward'))
            self.assertEqual([n['name'] for n in result['nodes'] if n['kind']=='check'], expected)

    def test_property_never_inherits_receiver_guard(self):
        """A null check on a request cannot prove a member or another invocation."""
        self.build("""static void Inspect(Row data) { if (data.Num == null) return; }
static void Post(Row body) { if(body == null) return; Inspect(body); }""")
        result = self.trace(self.at('Num =='))
        self.assertEqual(result['roots'][0]['coverage'], 'unproven')
        self.assertFalse(any('guard' in n for n in result['nodes']))

    def test_persistence_boundaries(self):
        """No cross-batch, cross-context or ordinary collection Add edges."""
        self.build("""static void Store(Db db, Db other, Row fresh, Row stale) {
    db.Rows.Add(stale);
    db.SaveChanges();
    other.Rows.Add(stale);
    cache.Add(stale);
    db.Rows.Update(fresh);
    db.SaveChangesAsync();
    db.Rows.Add(stale);
    db = other;
    db.SaveChanges();
}""")
        result = self.trace(self.at('SaveChangesAsync'))
        self.assertEqual([n['name'] for n in result['nodes'] if n['kind']=='sink'],
                         ['SaveChangesAsync', 'Update'])
        self.assertIn('fresh', {n['name'] for n in result['nodes']})
        self.assertNotIn('stale', {n['name'] for n in result['nodes']})
        self.assertEqual(self.trace(self.at('Add(stale);\n    db ='))['nodes'][0]['kind'], 'result')
        self.assertEqual(self.trace(self.at('cache.Add',6))['nodes'][0]['kind'], 'result')


    def test_nested_dto_uses_latest_specific_path(self):
        """A changed property takes precedence over its containing object."""
        self.build("""static void Inspect(Dto dto) { if (dto.Body.Num == null) return; }
static void Post(string first, string last) {
    var data = new Dto { Body = new Row { Num = first } };
    data.Body.Num = last;
    Inspect(data);
}""")
        back = self.trace(self.at('Num =='))
        self.assertEqual({n['name'] for n in back['nodes'] if n['kind']=='parameter'},
                         {'dto', 'last'})
        for marker, flows in [('first,', False), ('last)', True)]:
            result = self.trace(self.at(marker), options=('--direction','forward'))
            self.assertEqual(any(n['kind']=='check' for n in result['nodes']), flows)

    def test_rebinding_field_breaks_pending_batch(self):
        """An explicit or implicit this field can switch database contexts."""
        for receiver in ('db', 'this.db'):
            for rebind in (False, True):
                with self.subTest(receiver=receiver, rebind=rebind):
                    update = f'{receiver} = other;' if rebind else ''
                    self.build(f"""Db db;
void Post(Row stale, Db other) {{
    {receiver}.Rows.Add(stale);
    {update}
    {receiver}.SaveChanges();
}}""")
                    result = self.trace(self.at('SaveChanges'))
                    self.assertEqual('flush' in {e['relation'] for e in result['edges']}, not rebind)

    def test_unrelated_context_field_does_not_break_batch(self):
        """The spelling of an initializer on another instance is not an identity."""
        self.build("""Db db;
void Post(Row row, Db other) {
    db = new Db();
    db.Rows.Add(row);
    var config = new Config { db = other };
    config.db = other;
    this.db.SaveChanges();
}""")
        result = self.trace(self.at('SaveChanges'))
        self.assertIn('flush', {e['relation'] for e in result['edges']})
        self.assertIn('row', {n['name'] for n in result['nodes']})
        self.assertNotIn('other', {n['name'] for n in result['nodes']})

    def test_save_uses_only_surviving_fields(self):
        """A wildcard query drops superseded versions and retains untouched siblings."""
        self.build("""static void Set(Row dst, string input) { dst.Num = input; }
static void Post(Db db, string stale, string fresh, string sibling) {
    var row = new Row { Num = stale, Other = sibling };
    Set(row, fresh);
    db.Rows.Add(row);
    db.SaveChanges();
}""")
        result = self.trace(self.at('SaveChanges'))
        inputs = {n['name'] for n in result['nodes'] if n['kind']=='parameter'
                  and '.Post(' in n['method']}
        self.assertEqual(inputs, {'fresh','sibling'})
        for marker, persisted in [('stale,', False), ('fresh,', True), ('sibling)', True)]:
            result = self.trace(self.at(marker), options=('--direction','forward'))
            self.assertEqual('flush' in {e['relation'] for e in result['edges']}, persisted)

    def test_receiver_and_constructor_frames(self):
        """The matching creation site supplies the property, in both directions."""
        self.build("""static void Go(string payload, string other) {
    var opt = new Options { Num = payload };
    var service = new Service(opt);
    var alt = new Service(new Options { Num = other });
    var n = service.Read();
    if (n == null) return;
    var m = alt.Read();
    if (m == null) return;
}""", extra={'Service.cs': """class Service {
    private readonly Options _options;
    public Service(Options options) { _options = options; }
    public string Read() { return _options.Num; }
}
class Options { public string Num {get;set;} }"""})
        for point, param, excluded in [('n ==','payload','other'),('m ==','other','payload')]:
            result = self.trace(self.at(point))
            names = {n['name'] for n in result['nodes']}
            self.assertIn(param, names)
            self.assertNotIn(excluded, names)
            self.assertTrue({'initialize','receiver','argument'} <= {e['relation'] for e in result['edges']})
        forward = self.trace(self.at('payload,'), options=('--direction','forward'))
        self.assertEqual([n['name'] for n in forward['nodes'] if n['kind']=='check'], ['n'])

    def test_constructor_captures_mutable_reference(self):
        """A later write through another alias can invalidate a nested field."""
        for inside, outside in [
            ('_settings = p;', 'o.Num = null;'),
            ('_settings = p;', 'var alias = o; alias.Num = null;'),
            ('_settings = p; _settings.Num = null;', ''),
            ('p.Num = null; _settings = p;', ''),
            ('_settings = p; p.Num = null;', ''),
        ]:
            with self.subTest(inside=inside, outside=outside):
                self.build(f"""class Opt {{ public string Num; }}
Opt _settings;
A(Opt p) {{ {inside} }}
string Read() {{ return _settings.Num; }}
static void Test() {{
    var o = new Opt {{ Num = "good" }};
    var item = new A(o);
    {outside}
    var used = item.Read();
    if (used == null) return;
}}""")
                result = self.trace(self.at('used =='))
                self.assertEqual(result['roots'][0]['coverage'], 'unknown')
                self.assertEqual(result['status'], 'partial')
                self.assertIn('constructor-alias', {n.get('gap') for n in result['nodes']})
                self.assertIn('initialize', {e['relation'] for e in result['edges']})
                forward = self.trace(self.at('Num = "good"'), options=('--direction','forward'))
                self.assertIn('constructor-alias', {n.get('effectGap') for n in forward['nodes']})

    def test_receiver_write_back(self):
        """A mutation of this changes later reads on this instance only."""
        self.build("""string _value;
public A(string v) { _value = v; }
void Set(string z) { _value = z; }
string Read() { return _value; }
static void Test(string payload, string previous) {
    var item = new A(previous);
    item.Set(payload);
    var check = item.Read();
    if (check == null) return;
}""")
        doc = self.trace(self.at('check =='))
        names = {n['name'] for n in doc['nodes']}
        self.assertIn('payload', names)
        self.assertNotIn('previous', names)
        self.assertIn('write-back', {e['relation'] for e in doc['edges']})
        for marker, reaches in [('payload,',True),('previous)',False)]:
            result = self.trace(self.at(marker), options=('--direction','forward'))
            self.assertEqual(any(n['kind']=='check' for n in result['nodes']), reaches)

    def test_conditional_instance_write(self):
        """An uncertain change invalidates the constructor's non-null evidence."""
        for mutation, coverage in [('_value = null;', 'null-path'),
                                   ('if (flag) _value = null;', 'unknown'),
                                   ('Reset();', 'unknown')]:
            with self.subTest(mutation=mutation):
                self.build(f"""string _value;
public A(string v) {{ _value = v; }}
void Reset() {{ _value = null; }}
void Clear(bool flag) {{ {mutation} }}
string Read() {{ return _value; }}
static void Test(bool flag) {{
    var item = new A("ok");
    item.Clear(flag);
    var check = item.Read();
    if (check == null) return;
}}""")
                doc = self.trace(self.at('check =='))
                self.assertEqual(doc['roots'][0]['coverage'], coverage)

    def test_implicit_activation(self):
        """Without an actual receiver, an injection remains a candidate."""
        self.build("""readonly Options _settings;
public A(Options cfg) { _settings = cfg; }
void Check() { if (_settings.Num == null) return; }""", extra={
            'Types.cs': 'class Options { public string Num { get; set; } }'})
        result = self.trace(self.at('Num =='))
        self.assertEqual(result['status'], 'partial')
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        self.assertEqual(result['nodes'][0]['gap'], 'unbound-receiver')
        self.assertIn('cfg', {n['name'] for n in result['nodes']})
        self.assertIn('injection-candidate', {e['relation'] for e in result['edges']})
        forward = self.trace(self.at('cfg)'), options=('--direction','forward'))
        self.assertIn('unbound-receiver', {n.get('effectGap') for n in forward['nodes']})
        self.assertIn('Num', {n['name'] for n in forward['nodes']})

    def test_primary_record_and_replacement(self):
        """Replacing the property stops the original constructor value."""
        self.build("""static void Go(string data, string replacement) {
    var row = new Data(data);
    if (row.Num == null) return;
    row.Num = replacement;
    if (row.Num is null) return;
}""", extra={'Data.cs': 'class Data { public string Num {get;set;} public Data(string n) { Num = n; } }'})
        after = self.trace(self.at('Num is'))
        self.assertIn('replacement', {n['name'] for n in after['nodes']})
        self.assertNotIn('data', {n['name'] for n in after['nodes']})
        # Exercise the positional record separately from a mutable property.
        self.build("""static void Go(string data) {
    var row = new Data(data);
    if (row.Num == null) return;
}""", extra={'Data.cs': 'record Data(string Num);'})
        first = self.trace(self.at('Num =='))
        self.assertIn('data', {n['name'] for n in first['nodes']})
        self.assertIn('initialize', {e['relation'] for e in first['edges']})

    def test_guard_helper(self):
        """Only an unconditional guard with all normal exits checked can certify a use."""
        for test, use, proven in [
            ('if (v == null) throw new System.Exception();', 'Guard(x);', True),
            ('if (v == null) return;', 'Guard(x);', False),
            ('if (v == null) throw new System.Exception();', 'if (flag) Guard(x);', False),
            ('if (v == null) throw new System.Exception();', 'Guard(x); x = null;', False),
            ('if (v == null) throw new System.Exception();', 'Guard(other);', False),
        ]:
            with self.subTest(test=test, use=use):
                self.build(f"""static void Guard(string v) {{ {test} }}
static void Send(string x, string other, bool flag) {{ {use} Sink(x); }}
static void Sink(string argument) {{ if (argument == null) return; }}""")
                doc = self.trace(self.at('argument =='))
                self.assertEqual(doc['roots'][0]['coverage']=='guarded', proven)
                self.assertEqual('guard-call' in {e['relation'] for e in doc['edges']}, proven)
                if proven:
                    guard = next(n['guardCall'] for n in doc['nodes'] if 'guardCall' in n)
                    self.assertEqual((guard['line'],guard['method']), (3,'A.Guard(string)'))

    def test_custom_throw_helper(self):
        """A project method with the framework spelling may do nothing."""
        self.build("""static void Guard(string value) { ArgumentNullException.ThrowIfNull(value); }
static void Run(string source) { Guard(source); var used = source; if (used == null) return; }""",
                   extra={'V.cs':'static class ArgumentNullException { public static void ThrowIfNull(string value) {} }'})
        doc = self.trace(self.at('used =='))
        self.assertNotIn(doc['roots'][0]['coverage'], ('guarded','non-null'))
        self.assertFalse(any('guardCall' in n for n in doc['nodes']))

    def test_cast_projection(self):
        """A hidden member can differ from the one checked before the cast."""
        self.build("""class X { public string Num; }
class Y : X { public new string Num = null; }
static void Run(X source) {
    if (source.Num == null) return;
    var used = ((Y)source).Num;
    if (used == null) return;
}""")
        doc = self.trace(self.at('used =='))
        self.assertEqual(doc['roots'][0]['coverage'], 'unknown')
        self.assertTrue(any(n.get('castProjection') for n in doc['nodes']))
        self.assertFalse(any('guard' in n for n in doc['nodes']))

    def test_recursive_receiver(self):
        """A self-referential parent path must not grow until the budget runs out."""
        self.build("""A _parent;
string Read() { if (_parent == null) return null; return _parent.Read(); }""")
        doc = self.trace(self.at('_parent =='), options=('--budget','50'))
        self.assertEqual(doc['status'], 'partial')
        self.assertIn('recursive-receiver', {n.get('gap') for n in doc['nodes']})

    def test_extension_receiver(self):
        """Both spellings bind the first parameter without shifting static arguments."""
        self.build("""static void Use(string input) {
    var a = input.Echo(); if (a == null) return;
    var b = E.Echo(input); if (b == null) return;
}""", extra={'Helpers.cs':'static class E { public static string Echo(this string s) => s; }'})
        for point in ('a ==','b =='):
            doc = self.trace(self.at(point))
            self.assertIn('input', {n['name'] for n in doc['nodes'] if n['kind']=='parameter'})

    def test_validation(self):
        self.build('static void Run(string x) { if (x == null) return; }')
        point = self.at('x ==')
        for bad in ('A.cs:0:1','A.cs:1:1','../A.cs:1:1','A.py:1:1'):
            self.trace(point, bad, fail=True)
        self.trace(*([point]*65), fail=True)
        self.trace(point, options=('--budget','0'), fail=True)
        self.trace(point, options=('--direction','sideways'), fail=True)
        (self.root/'A.cs').write_text('// newer version')
        self.trace(point, fail=True)


if __name__ == '__main__':
    BINARY = sys.argv.pop(1)
    unittest.main()
