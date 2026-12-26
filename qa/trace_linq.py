"""End-to-end C# trace cases for deferred LINQ operators and Task payloads."""
from pathlib import Path
import sys
import tempfile
import unittest

from stream import invoke


class Pipeline(unittest.TestCase):
    """Build one isolated snapshot per fixture and trace UTF-16 token positions."""

    def build(self, body, extra=None):
        """Include the framework namespaces used by these lexical C# examples."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)/'sources'
        self.root.mkdir()
        self.snapshot = self.root.parent/'snapshot'
        self.source = """using System.Linq;
using System.Threading.Tasks;
using Microsoft.EntityFrameworkCore;
class Row { public string Num { get; set; } }
class A {
""" + body + '\n}\n'
        self.files = {'A.cs': self.source, **(extra or {})}
        for name, source in self.files.items():
            (self.root/name).write_text(source, encoding='utf-8')
        invoke(BINARY, 'build', self.root, self.snapshot, '--incremental', '--semantic', '--segmented')

    def trace(self, marker, direction='backward', name='A.cs'):
        """Start at the first token of a unique source fragment."""
        source = self.files[name]
        prefix = source[:source.index(marker)]
        column = 1 + len(prefix.rsplit('\n', 1)[-1].encode('utf-16-le'))//2
        cursor = f'{name}:{prefix.count(chr(10))+1}:{column}'
        return invoke(BINARY, 'trace', self.snapshot, '--source', self.root,
                      '--at', cursor, '--direction', direction)

    def test_fluent_projection(self):
        """Preserve field data and keep the predicate separate from the payload."""
        self.build("""static async Task<string> Run(Row[] rows) {
    var list = rows.Where(x => x.Num != null).Select((x) => x.Num).ToList();
    var saved = await Task.FromResult(list.FirstOrDefault()).ConfigureAwait(false);
    if (saved == null) return null;
    return saved;
}""")
        result = self.trace('saved ==')
        relations = [edge['relation'] for edge in result['edges']]
        self.assertTrue({'filter','element','member','project','task-result','configure-await',
                         'await'} <= set(relations), result)
        self.assertEqual(relations.count('terminal'), 2)
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        self.assertEqual(sum(n['kind']=='lambda' for n in result['nodes']), 1)
        forward = self.trace('rows)', 'forward')
        self.assertEqual(sum(n['kind']=='lambda' for n in forward['nodes']), 2)
        self.assertIn('saved', {n['name'] for n in forward['nodes']})

    def test_query_and_predicate_terminal(self):
        """A range variable survives where but its guard cannot prove cardinality."""
        self.build("""static string Query(Row[] records) {
    var names = from r in records where r.Num != null select r.Num;
    var name = names.SingleOrDefault(item => item != null);
    if (name == null) return null;
    return name;
}""")
        result = self.trace('name ==')
        self.assertTrue({'element','filter','project','member','terminal'} <=
                        {edge['relation'] for edge in result['edges']}, result)
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        self.assertNotIn('item', {n['name'] for n in result['nodes']})

    def test_constant_and_deferred_capture(self):
        """Selectors that ignore their item must not create an item-to-value edge."""
        self.build("""static void Run(Row[] rows, string captured) {
    if (captured == null) return;
    var constants = rows.Select(static x => "redacted").ToArray();
    var names = rows.Select(x => captured);
    captured = null;
    var read = names.FirstOrDefault();
    if (read == null) return;
}""")
        forward = self.trace('rows,', 'forward')
        self.assertFalse({'constants','names','read'} & {n['name'] for n in forward['nodes']})
        capture = self.trace('captured);')
        self.assertEqual(capture['roots'][0]['coverage'], 'unknown')
        back = self.trace('read ==')
        self.assertIn('captured', {n['name'] for n in back['nodes']})
        self.assertNotIn('rows', {n['name'] for n in back['nodes']})
        constants = self.trace('constants =')
        self.assertNotIn('redacted', str(constants))

    def test_immediate_await_and_task_guard(self):
        """Task identity and the payload have distinct null evidence."""
        self.build("""static async Task Run(Task<string> pending) {
    var task = Task.FromResult<string>(null);
    if (task == null) return;
    if (pending == null) return;
    var other = await pending.ConfigureAwait(false);
    if (other == null) return;
    var nested = await (await Task.FromResult(pending));
    if (nested == null) return;
    var payload = await System.Threading.Tasks.Task.FromResult<string>(null).ConfigureAwait(false);
    if (payload == null) return;
}""")
        self.assertEqual(self.trace('task ==')['roots'][0]['coverage'], 'unknown')
        self.assertEqual(self.trace('payload ==')['roots'][0]['coverage'], 'null-path')
        self.assertEqual(self.trace('other ==')['roots'][0]['coverage'], 'unknown')
        self.assertEqual(self.trace('nested ==')['roots'][0]['coverage'], 'unknown')

    def test_projection_after_await_and_returned_dto(self):
        """Member selection must survive a returned Task and reject sibling fields."""
        self.build("""static Task<Row> Echo(string data) => Task.FromResult(new Row { Num = data });
static async Task<string> Run(Row[] rows, string extra, Row request) {
    var values = await Task.FromResult(rows);
    var first = values.Where(x => x.Num == request.Num)
                      .Select(x => new { Num = x.Num, Other = extra }).FirstOrDefault();
    var result = await Echo(first.Num).ConfigureAwait(false);
    if (result.Num == null) return null;
    return result.Num;
}""")
        back = self.trace('Num == null')
        self.assertTrue({'member-state','member-write','project','argument','result','await'} <=
                        {e['relation'] for e in back['edges']}, back)
        names = {n['name'] for n in back['nodes']}
        self.assertIn('rows', names)
        self.assertFalse({'Other','extra','request'} & names)
        comparison = self.trace('request)', 'forward')
        self.assertIn(('Num','check'), {(n['name'],n['kind']) for n in comparison['nodes']})
        self.assertNotIn('first', {n['name'] for n in comparison['nodes']})

    def test_async_terminal_control_argument(self):
        """Only a known cancellation parameter can be separated from the payload."""
        self.build("""static async Task Run(IQueryable<Row> rows, System.Threading.CancellationToken token) {
    var values = await rows.Select(x => x.Num).ToListAsync(cancellationToken: token);
    var next = await rows.Select(x => x.Num).SingleOrDefaultAsync(s => s != null, token);
    if (next == null) return;
    if (values == null) return;
}""")
        for marker in ('next ==','values =='):
            result = self.trace(marker)
            self.assertTrue({'terminal','project','await'} <= {e['relation'] for e in result['edges']})
            self.assertNotIn('token', {n['name'] for n in result['nodes']})
            self.assertEqual(result['roots'][0]['coverage'], 'unknown')

    def test_forwarded_task_guard(self):
        """Returning a guarded Task from a helper does not prove anything about its result."""
        self.build("""static Task<string> Echo(Task<string> task) {
    if (task == null) throw new System.Exception();
    return task;
}
static async Task Run(Task<string> input) {
    var answer = await Echo(input).ConfigureAwait(false);
    if (answer == null) return;
}""")
        result = self.trace('answer ==')
        self.assertTrue({'argument','result','await'} <= {e['relation'] for e in result['edges']})
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')

    def test_selector_writes_invalidate_member_guard(self):
        """A terminal may execute a write registered before or after a guard."""
        for query in (
            'if (a.Num == null) return; var list = rows.Select(x => a.Num = x.Num).ToList();',
            'var q = rows.Select(x => a.Num = x.Num); if (a.Num == null) return; q.ToList();',
        ):
            with self.subTest(query=query):
                self.build("""static void Sink(string value) { if (value == null) return; }
static void Run(Row[] rows, Row a) {
    """ + query + """
    Sink(a.Num);
}""")
                result = self.trace('value ==')
                self.assertEqual(result['status'], 'partial')
                self.assertEqual(result['roots'][0]['coverage'], 'unknown')
                self.assertFalse(any('guard' in n for n in result['nodes']))

    def test_constant_projection_assigned_to_member(self):
        """Parse the assignment before interpreting the right-hand LINQ chain."""
        self.build("""static void Sink(string value) { if (value == null) return; }
static void Run(Row[] rows, Row a) {
    var copy = (a.Num = rows.Select(x => "constant").FirstOrDefault());
    Sink(a.Num);
}""")
        result = self.trace('value ==')
        self.assertTrue({'member-write','project','terminal'} <= {e['relation'] for e in result['edges']})
        self.assertNotIn('rows', {n['name'] for n in result['nodes']})

    def test_select_many_projection(self):
        """Flatten one level, preserving the selected child's full member path."""
        self.build("""class Parent { public Row[] Children { get; set; } }
static void Run(Parent[] parents, string other) {
    var value = parents.SelectMany(p => p.Children).FirstOrDefault().Num;
    var constant = parents.SelectMany(p => p.Children, (p, c) => other).Single();
    if (value == null) return;
    if (constant == null) return;
}""")
        back = self.trace('value ==')
        self.assertIn('flatten', {e['relation'] for e in back['edges']})
        self.assertIn(('parents', '[].Children[].Num'),
                      {(n['name'], n.get('projection')) for n in back['nodes']}, back)
        captured = self.trace('constant ==')
        self.assertIn('other', {n['name'] for n in captured['nodes']})
        self.assertNotIn('parents', {n['name'] for n in captured['nodes']})
        self.assertEqual(captured['roots'][0]['coverage'], 'unknown')

    def test_two_select_many_inputs(self):
        """The outer and inner rows have independent paths in the result selector."""
        self.build("""class Parent { public Row[] Children { get; set; } public string Key; }
static void Run(Parent[] parents) {
    var pair = parents.SelectMany(p => p.Children,
        (parent, child) => new { Name = child.Num, Id = parent.Key }).First();
    if (pair.Name == null) return;
    if (pair.Id == null) return;
}""")
        for marker, expected in (('Name ==', '[].Children[].Num'), ('Id ==', '[].Key')):
            result = self.trace(marker)
            paths = {n.get('projection') for n in result['nodes'] if n['name'] == 'parents'}
            self.assertEqual(paths, {expected}, result)

    def test_filter_order_and_block(self):
        """Control inputs and indices cannot leak into the projected value."""
        self.build("""static void Run(Row[] rows, string key, string other, string safe) {
    if (safe == null) return;
    var result = rows.Where((r, index) => r.Num != key && r.Num != other)
        .OrderBy(row => key).Select(static (Row row) => { var value = row.Num; return value; })
        .FirstOrDefault();
    if (result == null) return;
    if (safe == null) return;
}""")
        result = self.trace('result ==')
        names = {n['name'] for n in result['nodes']}
        self.assertTrue({'rows','value','Num','OrderBy'} <= names, result)
        self.assertFalse({'key','other','index'} & names)
        for marker in ('key,', 'other,'):
            front = self.trace(marker, 'forward')
            self.assertIn('check', {n['kind'] for n in front['nodes']}, front)
            self.assertNotIn('result', {n['name'] for n in front['nodes']})
        self.assertEqual(self.trace('safe == null) return;\n}')['roots'][0]['coverage'], 'guarded')

    def test_block_mutates_capture(self):
        """Deferred assignments invalidate previous evidence on repeated enumeration."""
        self.build("""static void Run(Row[] rows, string value) {
    var query = rows.Select(r => { value = r.Num; return value; });
    if (value == null) return;
    query.ToArray();
    var used = value;
    if (used == null) return;
}""")
        result = self.trace('used ==')
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        self.assertFalse(any('guard' in n for n in result['nodes']))

    def test_async_callback_boundaries(self):
        """Capture origins survive await while callback results stay inside the delegate."""
        self.build("""static string Run(string captured, string original) {
    if (captured == null) return null;
    System.Func<Task<string>> callback = async () => {
        var copy = await ValueTask.FromResult(captured).ConfigureAwait(false);
        return copy;
    };
    return original;
}""")
        result = self.trace('copy;')
        self.assertTrue({'task-result','configure-await','await','assign'} <=
                        {e['relation'] for e in result['edges']}, result)
        self.assertIn('captured', {n['name'] for n in result['nodes']})
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        forward = self.trace('captured,', 'forward')
        self.assertNotIn('callback', {n['name'] for n in forward['nodes']})
        self.assertFalse(any(n['kind'] == 'return' for n in forward['nodes']))

    def test_value_task_payloads(self):
        """Only immediate, unshadowed ValueTask wrappers establish payload evidence."""
        self.build("""static async Task Run(Task<string> pending) {
    var wrapped = System.Threading.Tasks.ValueTask.FromResult<string>(null).AsTask();
    var answer = await ValueTask.FromResult<string>(null).AsTask()
        .ConfigureAwait(continueOnCapturedContext: false);
    var nested = await (await ValueTask.FromResult(pending));
    if (answer == null) return;
    if (wrapped == null) return;
    if (nested == null) return;
}""")
        answer = self.trace('answer ==')
        self.assertEqual(answer['roots'][0]['coverage'], 'null-path', answer)
        self.assertIn('AsTask', {n['name'] for n in answer['nodes']})
        for marker in ('wrapped ==', 'nested =='):
            self.assertEqual(self.trace(marker)['roots'][0]['coverage'], 'unknown')
        self.build("""class Local { public Task<string> FromResult(string data) => null; }
static async Task Run(Local ValueTask, string key) {
    var answer = await ValueTask.FromResult(key);
    if (answer == null) return;
}""")
        self.assertNotIn('task-result', {e['relation'] for e in self.trace('answer ==')['edges']})

    def test_scheduled_async_lambda(self):
        """Scheduling and await flags are control arguments, independent of the result."""
        self.build("""static async Task Run(string input, bool resume, System.Threading.CancellationToken stop) {
    if (input == null) return;
    var result = await Task.Run(async () => {
        var answer = await Task.FromResult(input);
        return answer;
    }, cancellationToken: stop).ConfigureAwait(resume);
    if (result == null) return;
}""")
        result = self.trace('result ==')
        relations = [e['relation'] for e in result['edges']]
        self.assertEqual(relations.count('task-result'), 2, result)
        self.assertEqual(relations.count('await'), 2)
        self.assertIn('configure-await', relations)
        names = {n['name'] for n in result['nodes']}
        self.assertTrue({'answer', 'input', 'Run'} <= names, result)
        self.assertFalse({'stop', 'resume'} & names)
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        self.assertFalse(any('guard' in n for n in result['nodes']))

    def test_scheduled_write_after_guard(self):
        """An awaited task may replace a local checked after scheduling the callback."""
        self.build("""static async Task Run(string data) {
    var pending = Task.Run(() => { data = null; return data; });
    data = "value";
    if (data == null) return;
    await pending;
    var copy = data;
    if (copy == null) return;
}""")
        result = self.trace('copy ==')
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        self.assertFalse(any('guard' in n for n in result['nodes']))

    def test_opaque_callback_and_explicit_default(self):
        """An arbitrary callback or default-value overload has no implicit payload alias."""
        self.build("""static string Ignore(System.Func<Row, string> func) => null;
static void Run(Row[] rows, string name, Row fallback) {
    var result = Ignore(item => name);
    var first = rows.FirstOrDefault(r => r.Num == name, fallback);
    if (result == null) return;
    if (first == null) return;
}""")
        front = self.trace('name,', 'forward')
        self.assertIn('name', {n['name'] for n in front['nodes'] if n['kind'] == 'read'})
        self.assertNotIn('result', {n['name'] for n in front['nodes']})
        self.assertNotIn('terminal', {e['relation'] for e in self.trace('first ==')['edges']})

    def test_call_in_predicate(self):
        """An invocation in an equality can consume values without projecting them."""
        self.build("""static string Key(string value) => value;
static void Run(Row[] rows, string expected) {
    var item = rows.FirstOrDefault(row => Key(row.Num) == expected);
    if (item == null) return;
}""")
        forward = self.trace('rows,', 'forward')
        self.assertIn(('Num', 'member-read'), {(n['name'], n['kind']) for n in forward['nodes']})
        self.assertEqual(self.trace('Key(row.Num)')['nodes'][0]['kind'], 'result')
        self.assertIn('check', {n['kind'] for n in self.trace('expected)', 'forward')['nodes']})
        self.assertNotIn('expected', {n['name'] for n in self.trace('item ==')['nodes']})

    def test_from_result_incoming_call(self):
        """A resolved FromResult definition still receives the caller's actual argument."""
        self.build('static string Read(string key) => Task.FromResult(key);', extra={
            'Task.cs': """class Task {
    public static string FromResult(string data) {
        if (data == null) return null;
        return data;
    }
}"""})
        result = self.trace('data ==', name='Task.cs')
        self.assertIn('argument', {e['relation'] for e in result['edges']})
        self.assertIn(('A.cs','key'), {(n['file'],n['name']) for n in result['nodes']})

    def test_external_task_lookalike(self):
        """Prefer resolved project code over FromResult's lexical shortcut."""
        self.build("""static async Task Run() {
    var used = await ValueTask.FromResult<string>(null);
    if (used == null) return;
}""", extra={'V.cs': """static class ValueTask {
    public static System.Threading.Tasks.Task<string> FromResult<T>(T ignored)
        => System.Threading.Tasks.Task.FromResult("constant");
}"""})
        result = self.trace('used ==')
        self.assertEqual(result['roots'][0]['coverage'], 'unknown')
        self.assertIn('V.cs', {n['file'] for n in result['nodes']})
        self.assertFalse(any(n['name']=='null' for n in result['nodes']))

    def test_shadowed_operators(self):
        """Keep user-defined methods available for ordinary interprocedural resolution."""
        self.build("""class Local {
    public string FromResult(string data) => null;
    public string FirstOrDefault() => null;
}
static void Run(Local Task, string key) {
    var custom = Task.FromResult(key);
    if (custom == null) return;
    var other = Task.FirstOrDefault();
    if (other == null) return;
}""")
        for marker in ('custom ==','other =='):
            result = self.trace(marker)
            self.assertFalse({'task-result','terminal'} & {e['relation'] for e in result['edges']})


if __name__ == '__main__':
    BINARY = sys.argv.pop(1)
    unittest.main()
