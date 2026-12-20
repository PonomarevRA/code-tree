"""Direct jumps, potential repeat paths and lexical scopes in the public graph."""
from collections import Counter
from itertools import product
import sys
import unittest

import kernel
from stream import invoke


JUMP = 'structure:goto'
LABEL = 'structure:label'


def point(source, spelling):
    """Locate a unique source token using one-based UTF-16 coordinates."""
    prefix, token, suffix = source.partition(spelling)
    if not token or spelling in suffix:
        raise ValueError(spelling)
    line = prefix.rsplit('\n', 1)[-1]
    return prefix.count('\n') + 1, len(line.encode('utf-16-le')) // 2 + 1


class Goto(unittest.TestCase):
    """Check graph edges independently of node names or serialization order."""
    setUp = kernel.Kernel.setUp
    start = kernel.Kernel.start
    edit = kernel.Kernel.edit

    def read(self):
        """Enforce local, singly owned jump sites and prevent accidental call edges."""
        self.assertTrue(invoke(kernel.CLI, 'verify', self.current)['verified'])
        data = invoke(kernel.CLI, 'export', self.current)
        for provider in data['metadata']['providers'].values():
            self.assertEqual(provider['errors'], 0)
        self.nodes = {node['id']: node for node in data['nodes']}
        self.assertEqual(len(self.nodes), len(data['nodes']))
        self.edges = data['links']
        self.flow = []
        self.parents = {}
        sites = {key for key, n in self.nodes.items() if n['kind'] in (JUMP, LABEL)}
        for edge in self.edges:
            src, dst = edge['source'], edge['target']
            if src not in sites and dst not in sites:
                continue
            a, b = self.nodes[src], self.nodes[dst]
            self.assertEqual(a['file'], b['file'], edge)
            relation = edge['relation']
            if relation == 'contains':
                self.assertNotIn(dst, self.parents)
                self.parents[dst] = a
                continue
            self.assertIn(relation, ('jumps_to', 'may_repeat'), edge)
            jump, label = (a, b) if relation == 'jumps_to' else (b, a)
            self.assertEqual((jump['kind'], label['kind']), (JUMP, LABEL))
            self.flow.append((a['file'], relation, a['line'], b['line']))
        self.assertEqual(set(self.parents), sites)
        for key in sites:
            self.assertEqual(self.nodes[key]['provider'], 'native-structure')

    def sites(self, kind):
        """Retain repeated occurrences on the same line."""
        return [n for n in self.nodes.values() if n['kind'] == kind]

    def test_hosts(self):
        """A label and a backward branch form one candidate cycle in every host."""
        body = 'void run(int x) {\nretry:\n x++;\n if (x < 3) goto retry;\n}'
        cases = {
            'a.c': (body, 'retry:', 'goto'),
            'a.cpp': (body, 'retry:', 'goto'),
            'a.cs': ('class Box { ' + body + ' }', 'retry:', 'goto'),
            'a.go': ('package main\nfunc run(x int) {\nretry:\n x++\n if x < 3 { goto retry }\n}', 'retry:', 'goto'),
            'a.bas': ('10 PRINT "x"\n20 IF X THEN GOTO 10\n30 END\n', '10 PRINT', 'GOTO'),
            'a.vba': ('Sub Run()\nRetry:\n If ok Then GoTo retry\nEnd Sub\n', 'Retry:', 'GoTo'),
            'a.vb': ('Module M\n Sub Run()\n10: x += 1\n If x < 3 Then GoTo 10\n End Sub\nEnd Module\n',
                     '10:', 'GoTo'),
        }
        files = {path: code for path, (code, _, _) in cases.items()}
        self.start(files, '--structure=loops')
        self.read()
        for path, (code, label, jump) in cases.items():
            with self.subTest(file=path):
                target, origin = point(code, label), point(code, jump)
                positions = [(n['kind'], n['line'], n['column']) for n in self.nodes.values()
                             if n['file'] == path and n['kind'] in (JUMP, LABEL)]
                self.assertCountEqual(positions, [(LABEL, *target), (JUMP, *origin)])
                self.assertCountEqual([e[1:] for e in self.flow if e[0] == path],
                                      [('jumps_to', origin[0], target[0]), ('may_repeat', target[0], origin[0])])

    def test_mask_and_tree(self):
        """A repeat path never creates a cycle in the lexical tree."""
        files = {'a.c': 'void run(int x) { again: if (x--) goto again; }'}
        root = self.root
        for option in ('--semantic', '--structure=none', '--structure=branches',
                       '--structure=loops', '--structure'):
            with self.subTest(option=option):
                self.root = root / option
                self.root.mkdir()
                self.start(files, option)
                self.read()
                if option not in ('--structure=loops', '--structure'):
                    self.assertFalse(self.sites(LABEL) + self.sites(JUMP))
                    continue
                self.assertEqual(len(self.sites(JUMP)), 1)
                self.assertEqual(len(self.sites(LABEL)), 1)
                jump, = self.sites(JUMP)
                label, = self.sites(LABEL)
                self.assertEqual(self.parents[jump['id']]['name'], 'if' if option == '--structure' else 'run')
                self.assertEqual(self.parents[label['id']]['name'], 'run')
                owner = self.parents[label['id']]['id']
                rows = invoke(kernel.CLI, 'tree', self.current, owner)['rows']
                kinds = Counter(row['node']['kind'] for row in rows)
                self.assertEqual((kinds[JUMP], kinds[LABEL]), (1, 1))
                self.assertCountEqual([e[1] for e in self.flow], ['jumps_to', 'may_repeat'])

    def test_barriers(self):
        """A forward transfer, a return and an intervening unconditional jump break fallthrough."""
        self.start({'a.c': '''void run(void) {
    goto done;
again: return;
    goto again;
done: goto exit;
    goto done;
exit: return;
}''', 'b.bas': '10 GO TO 30\n20 GOTO 10\n30 END\n'}, '--structure')
        self.read()
        self.assertCountEqual(self.flow, [('a.c', 'jumps_to', 2, 5), ('a.c', 'jumps_to', 4, 3),
                                          ('a.c', 'jumps_to', 5, 7), ('a.c', 'jumps_to', 6, 5),
                                          ('b.bas', 'jumps_to', 1, 3), ('b.bas', 'jumps_to', 2, 1)])

    def test_nested_stops(self):
        """Inside one conditional arm a return, STOP or unconditional jump blocks repetition."""
        self.start({'a.c': """void run(int x) {
    if (x) {
        again: return;
        goto again;
    }
}""", 'b.bas': '10 IF A THEN\n20 STOP\n30 GOTO 20\n40 END IF\n',
                    'c.cpp': """void run(int x) {
    if (x) {
        retry: goto end;
        goto retry;
    }
end: return;
}"""}, '--structure=loops')
        self.read()
        self.assertCountEqual(self.flow, [('a.c', 'jumps_to', 4, 3), ('b.bas', 'jumps_to', 3, 2),
                                          ('c.cpp', 'jumps_to', 3, 6), ('c.cpp', 'jumps_to', 4, 3)])

    def test_alternative_exits(self):
        """A branch cannot fall through when both arms transfer control away."""
        self.start({'a.bas': '10 IF X THEN 30 ELSE 30\n20 GOTO 10\n30 END\n',
                    'b.bas': '10 IF X THEN STOP ELSE END\n20 GOTO 10\n',
                    'c.c': 'void run(int x) { top: if(x) return; else return; goto top; }\n'},
                   '--structure=loops')
        self.read()
        self.assertCountEqual(self.flow, [('a.bas', 'jumps_to', 1, 3), ('a.bas', 'jumps_to', 1, 3),
                                          ('a.bas', 'jumps_to', 2, 1), ('b.bas', 'jumps_to', 2, 1),
                                          ('c.c', 'jumps_to', 1, 1)])

    def test_lexical_parent(self):
        """Flow joins must not move else-if siblings in the lexical tree."""
        self.start({'s.c': """void run(int n) {
    if (n == 0) n++;
    else if (n == 1) n--;
    else goto done;
done: return;
}"""}, '--structure')
        graph = invoke(kernel.CLI, 'export', self.current)
        nodes = {n['id']: n for n in graph['nodes']}
        owners = [nodes[e['source']]['name'] for e in graph['links']
                  if e['relation'] == 'contains' and nodes[e['target']]['kind'] == 'structure:else']
        self.assertEqual(owners, ['run', 'run'])

    def test_multihop(self):
        """A jump bypassing END closes the cycle only if it reaches the back edge."""
        paths = '10 GOTO 30\n20 END\n30 GOTO 10\n'
        self.start({'a.bas': paths}, '--structure')
        self.read()
        self.assertCountEqual(self.flow, [('a.bas', 'jumps_to', 1, 3), ('a.bas', 'jumps_to', 3, 1),
                                          ('a.bas', 'may_repeat', 1, 3)])
        self.edit({'a.bas': paths.replace('GOTO 30', 'GOTO 20')})
        self.read()
        self.assertCountEqual(self.flow, [('a.bas', 'jumps_to', 1, 2), ('a.bas', 'jumps_to', 3, 1)])

    def test_basic_exhaustive(self):
        """Compare all 512 three-line programs with an independent reachability walk."""
        choices = ['END', 'PRINT X']
        for target in (10, 20, 30):
            choices.extend([f'GOTO {target}', f'IF X THEN GOTO {target}'])
        files, expected = {}, []
        for index, program in enumerate(product(choices, repeat=3)):
            path = f'case{index}.bas'
            files[path] = ''.join(f'{i * 10} {text}\n' for i, text in enumerate(program, 1))
            successors = {1: [], 2: [], 3: []}
            for line, text in enumerate(program, 1):
                if line < 3 and (text == 'PRINT X' or text.startswith('IF ')):
                    successors[line].append(line + 1)
                if 'GOTO ' in text:
                    target = int(text.split()[-1]) // 10
                    successors[line].append(target)
                    expected.append((path, 'jumps_to', line, target))
            # Explore every label separately. Cycles in unreachable code still
            # describe a possible route between that label and the jump.
            for target in (1, 2, 3):
                pending, seen = [target], set()
                while pending:
                    line = pending.pop()
                    if line in seen:
                        continue
                    seen.add(line)
                    if target <= line and target in successors[line]:
                        expected.append((path, 'may_repeat', target, line))
                    pending.extend(successors[line])
        self.start(files, '--structure=loops')
        self.read()
        self.assertCountEqual(self.flow, expected)

    def test_switch_arm(self):
        """A return in one switch arm leaves a path through the other values."""
        self.start({'a.cs': """class G {
  void F(int x) {
  again:
    switch (x) { case 0: return; }
    goto again;
  }
}
"""}, '--structure=loops')
        self.read()
        self.assertCountEqual(self.flow, [('a.cs', 'jumps_to', 5, 3), ('a.cs', 'may_repeat', 3, 5)])

    def test_ambiguous_and_unbound(self):
        """Repeated names are local to methods, including broken or duplicated labels."""
        self.start({'a.cpp': '''void f() { again: goto again; }
void g() { again: goto again; }
void h() { goto again; }
void broken() { twice: ; twice: ; goto twice; }
''', 'b.vba': '''Sub First()
Again: GoTo Again
End Sub
Sub Second()
GoTo Again
End Sub
'''}, '--structure=loops')
        self.read()
        self.assertEqual(len(self.sites(JUMP)), 6)
        self.assertCountEqual(self.flow, [(path, rel, line, line)
                                          for path, line in [('a.cpp', 1), ('a.cpp', 2), ('b.vba', 2)]
                                          for rel in ('jumps_to', 'may_repeat')])

    def test_hidden_lambda(self):
        """Lambda visibility must not alter a local label namespace."""
        self.start({'a.cpp': """void run() {
outer: ;
    auto action = []() {
        inner: goto inner;
        goto outer;
    };
    goto outer;
}
"""}, '--structure=loops')
        self.read()
        self.assertEqual(len(self.sites(JUMP)), 3)
        self.assertFalse(self.sites('structure:lambda'))
        self.assertCountEqual(self.flow, [('a.cpp', 'jumps_to', 4, 4), ('a.cpp', 'may_repeat', 4, 4),
                                          ('a.cpp', 'jumps_to', 7, 2), ('a.cpp', 'may_repeat', 2, 7)])

    def test_basic_numbers(self):
        """Numeric spelling, shorthand and multiple statements share physical line coordinates."""
        self.start({'a.bas': '0010 PRINT X\r\n20 IF X THEN 10 ELSE X = 1\r\n30 IF X > 9 THEN GO TO 40\r\n35 X = X + 1 : GO TO 10\r\n40 END\r\n'},
                   '--structure=loops')
        self.read()
        self.assertCountEqual(self.flow, [('a.bas', 'jumps_to', 2, 1), ('a.bas', 'jumps_to', 3, 5),
                                          ('a.bas', 'jumps_to', 4, 1), ('a.bas', 'may_repeat', 1, 2),
                                          ('a.bas', 'may_repeat', 1, 4)])

    def test_labels_are_not_calls(self):
        """A label may have the same spelling as another procedure. Keep actual calls."""
        source = """Sub Main()
Restart:
  If i > 20 Then GoTo Done
  i = i + 1
  GoTo Restart
Done:
  Exit Sub
End Sub
Sub Restart()
End Sub
Sub Done()
End Sub
Sub Real()
  Call Restart()
  Call Done()
End Sub
"""
        self.start({'a.vba': source}, '--structure')
        self.read()
        self.assertCountEqual(self.flow, [('a.vba', 'jumps_to', 3, 6), ('a.vba', 'jumps_to', 5, 2),
                                          ('a.vba', 'may_repeat', 2, 5)])
        calls = [(self.nodes[e['source']]['name'], self.nodes[e['target']]['name'], e['line'])
                 for e in self.edges if e['relation'] == 'calls']
        self.assertCountEqual(calls, [('Real', 'Restart', 14), ('Real', 'Done', 15)])

    def test_lexical_exclusions(self):
        """Inactive code, error handlers, literals and indirect targets supply no direct transfers."""
        self.start({'a.c': '''void f(void *ptr) {
#if 0
again: goto again;
#endif
    /* goto hidden; */
    const char *s = "dead: goto dead;";
    goto *ptr;
}''', 'a.cs': '''class A { void F(int n) {
  // goto dead;
  switch (n) { case 1: goto case 2; case 2: goto default; default: break; }
} }''', 'a.bas': '''10 REM GOTO 10
20 PRINT "GOTO 10" : REM GOTO 20
30 END
''', 'a.vb': '''Sub F()
On Error GoTo Handler
' GoTo Handler
Handler:
On Error GoTo 0
End Sub
'''}, '--structure')
        self.read()
        self.assertFalse(self.sites(JUMP))
        self.assertFalse(self.flow)

    def test_retarget_and_delete(self):
        """Every delta must equal the independent cold build, including reverse edges."""
        code = 'void run() {\nold: ;\n /* 🐈 */ goto old;\nnext: ;\n}'
        self.start({'x.c': code, 'keep.c': 'void keep() {}'}, '--structure=loops', '--segmented')
        self.read()
        self.assertEqual(len(self.sites(JUMP)), 1)
        self.assertEqual(self.sites(JUMP)[0]['column'], point(code, 'goto')[1])
        self.assertCountEqual(self.flow, [('x.c', 'jumps_to', 3, 2), ('x.c', 'may_repeat', 2, 3)])
        self.edit({'x.c': code.replace('goto old', 'goto next')})
        self.read()
        self.assertEqual(self.flow, [('x.c', 'jumps_to', 3, 4)])
        self.edit({'x.c': code.replace('old:', 'removed:')})
        self.read()
        self.assertEqual(len(self.sites(JUMP)), 1)
        self.assertFalse(self.flow)
        self.edit({'x.c': None})
        self.read()
        self.assertFalse(self.sites(JUMP) + self.sites(LABEL))


if __name__ == '__main__':
    kernel.CLI = sys.argv.pop(1)
    unittest.main()
