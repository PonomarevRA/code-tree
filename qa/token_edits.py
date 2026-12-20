"""Compare in-session token updates and automatic routing with fresh native scans."""
import sys
import unittest
import local


class TokenEdits(unittest.TestCase):
    setUp = local.Local.setUp
    put = local.Local.put
    start = local.Local.start
    command = local.Local.command
    refresh = local.Local.refresh
    finish = local.Local.finish

    def test_replacement(self):
        """Insertion, line shifts and shrinking must preserve enclosing links and suffix sites."""
        files = {
            'A.java':('class A { int f(){return 1;} int g()', ' int h(){return g();} }'),
            'A.ts':('class A { f(){return 1;} g()', ' h(){return this.g();} }'),
            'A.js':('function f(){return 1;} function g()', ' function h(){return g();}'),
            'A.c':('int f(){return 1;} int g()', ' int h(){return g();}'),
            'A.cs':('class A { int f(){return 1;} int g()', ' int h(){return g();} }'),
            'A.cpp':('int f(){return 1;} int g()', ' int h(){return g();}')
        }
        for name,(prefix,suffix) in files.items():
            self.put(name,prefix+'{return 2;}'+suffix)
        record = self.start()
        self.assertEqual(record['syntaxErrors'],0)
        for name,(prefix,suffix) in files.items():
            target = 'this.f()' if name.endswith('.ts') else 'f()'
            for i,body in enumerate(('{ /*😀*/ return '+target+'; }',
                                     '{\r\n if (1) { return '+target+'; }\r\n return 5;\r\n}',
                                     '{return 2;}')):
                with self.subTest(name=name,i=i):
                    self.put(name,prefix+body+suffix)
                    report = self.refresh(f'{name}-{i}')
                    # The C preprocessor masks each UTF-16 unit inside comments
                    # with one space before handing bytes to the lexer.
                    prepared = body.replace('😀','  ') if name.endswith(('.c','.cpp')) else body
                    self.assertEqual(report['lexBytes'],len(prepared.encode()))
                    self.assertGreater(report['tokensReused'],0)
                    self.assertGreater(report['tokensLexed'],0)
        self.put('A.java','class B { int f(){return 1;} int g(){return 2;} }')
        self.assertEqual(self.refresh('signature')['tokensReused'],0)

    def test_csharp_literals(self):
        """Rebase C# string and numeric categories across guarded declarations."""
        prefix = ('class A {\n#if ENABLED\n'
                  '  int @begin(){ string s = @"{start}"; return 12; }\n'
                  '  decimal edit()')
        suffix = ('\n  decimal finish(){ return edit()+4.3m; }\n'
                  '#endif\n}')
        self.put('Test.cs',prefix+'{return 0m;}'+suffix)
        self.start('--define','ENABLED')
        for i,body in enumerate(('{ var @v = $"{{start}} {@begin()}"; return 1.5m; }',
                                 '{ string s = @"literal{}"; return 2m; }',
                                 '{return 0m;}')):
            self.put('Test.cs',prefix+body+suffix)
            report = self.refresh('cs-'+str(i),'--define','ENABLED')
            self.assertGreater(report['tokensReused'],0)
            self.assertEqual(report['lexBytes'],len(body))

    def test_many_methods(self):
        """Exercise compact rows at the scale of qa/method_bench.py."""
        source = 'class Many {\n  int left(){return 0;}\n  int next(){return 1;}\n'
        body = '{\n    int value = 0;\n'+'    value += left();\n'*18+'    return value;\n  }'
        source += ''.join(f'  int m{i}() '+body+'\n' for i in range(800))+'}\n'
        self.put('Many.java',source)
        initial = self.start()
        self.assertEqual(initial['lexBytes'],len(source))
        self.put('Many.java',source.replace('+= left();','+= next();',1))
        report = self.refresh('many')
        self.assertEqual(report['lexBytes'],len(body))
        self.assertGreater(report['tokensReused'],100000)
        self.assertEqual(report['tokensLexed']+report['tokensReused'],initial['tokensLexed'])

    def test_literals(self):
        """Template boundaries, comments, regexes and invalid edits must not leak stale facts."""
        prefix = 'function left(){return 1;} function next(){return 2;} function g()'
        suffix = ' function after(){return g();}'
        self.put('code.js',prefix+'{return 0;}'+suffix)
        self.start()
        bodies = [
            "{ return /[}]/.test('}') ? left() : next(); }",
            '{return `word ${left() + next()}`;}',
            '{/* } */return next();}',
            '{return "unterminated; }',
            '{return left();}',
            '{return next();}'
        ]
        for i,body in enumerate(bodies):
            self.put('code.js',prefix+body+suffix)
            report = self.refresh('literal-'+str(i))
            if i==3:
                self.assertEqual(report['tokensReused'],0)
            if i==5:
                self.assertGreater(report['tokensReused'],0)

    def test_auto(self):
        """Select per file. Shrinking an oversized file must restore syntax-only declarations."""
        source = 'type Token = number; function f(){return 1;}'
        self.put('large.ts',source+'/*'+'a'*(1<<20)+'*/')
        self.put('script.min.js','function f(){return 0;}')
        self.put('small.ts',source)
        self.put('values.yaml','name: one\n')
        self.put('a.go','package hello\nfunc Run() {}')
        report = self.start('--auto')
        self.assertEqual((report['autoTree'],report['autoNative'],report['full']),(1,4,1))
        self.assertEqual(self.command('inspect script.min.js')['provider'],'native-javascript')
        self.assertEqual(self.command('inspect values.yaml')['provider'],'native-yaml')
        self.put('large.ts',source)
        small = self.refresh('small','--auto')
        self.assertEqual((small['autoTree'],small['full'],small['added']),(1,1,1))
        self.put('large.ts',source+'/*'+'b'*(1<<20)+'*/')
        large = self.refresh('large','--auto')
        self.assertEqual((large['autoNative'],large['added']),(1,0))

    def test_template_depth_and_cr(self):
        """Refuse a slice when lexer state outside it is uncertain."""
        prefix = 'const s = `text`; function g()'
        self.put('code.js',prefix+'{return 1;}')
        self.put('code.java','class A {\rint g(){return 2;} }')
        self.start()
        self.put('code.js',prefix+'{return `word ${left() + next()}`;}')
        self.assertEqual(self.refresh('template')['tokensReused'],0)
        self.put('code.java','class A {\rint g(){return 3;} }')
        self.assertEqual(self.refresh('old-mac')['tokensReused'],0)


if __name__=='__main__':
    local.LOCAL,local.NATIVE = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
