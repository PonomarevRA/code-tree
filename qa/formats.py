"""Graph contracts for documents, Helm, Objective-C and Metal."""
import json
import sys
import unittest
from cache_check import rows
import stream
from stream import invoke


SAMPLE = {
    'Worker.h': '@protocol Job\n-(void)run;\n@end\n@interface Base\n@end\n'
                '@interface Worker : Base <Job>\n@property int count;\n@end\n',
    'Worker.m': '#import "Worker.h"\n@implementation Worker\n- (void)draw:(int)x at:(int)y { }\n'
                '- (void)run { [self draw:1 at:2]; [lib newFunctionWithName:@"fill"]; }\n@end\n',
    'render.metal': '#include <metal_stdlib>\nusing namespace metal;\nfloat helper(float x) { return x * 2; }\n'
                    'kernel void fill(device float* out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n'
                    '    out[i] = helper(out[i]);\n}\n',
    'README.md': '# Title\n[go](docs/intro.md#quick-start)\n',
    'docs/intro.md':'# Quick start\n',
    'config.toml':'[tool.settings]\nname = "value"\n',
    'values.yaml':'image:\n  tag: latest\ndefaults: &defaults\n  foo: 7\nother: *defaults\n',
    'templates/_helpers.tpl':'{{- define "demo.tag" -}}{{ .Values.image.tag }}{{- end -}}\n',
    'templates/test.yaml':'name: {{ include "demo.tag" . }}\n'
}


def edges(graph):
    """Decode the graph independently of declaration order."""
    names = {n['id']:n['signature'] for n in graph['nodes']}
    return [(names[e['source']],e['relation'],names[e['target']]) for e in graph['links']]


class Formats(unittest.TestCase):
    setUp = stream.Streaming.setUp
    step = stream.Streaming.step

    def graph(self):
        """Inspect exported links from a previously verified snapshot."""
        return invoke(stream.BINARY,'export',self.snapshot)

    def test_cross_file(self):
        """Cross-language links work without semantic flags or a local parser."""
        self.step(SAMPLE)
        actual = edges(self.graph())
        for expected in [('Worker.m','includes','Worker.h'),('interface Worker','inherits','interface Base'),
                         ('interface Worker','implements','protocol Job'),('-[Worker run]','calls','-[Worker draw:at:]'),
                         ('-[Worker run]','uses','fill(2)'),('fill(2)','calls','helper(1)'),
                         ('Title','links','Quick start'),('image','contains','image.tag'),('other','uses','defaults'),
                         ('tool.settings','contains','tool.settings.name'),('demo.tag','reads','image.tag'),
                         ('templates/test.yaml','includes','demo.tag')]:
            self.assertIn(expected,actual)
        self.step({'render.metal':None,'Worker.h':None,'docs/intro.md':None})
        for a,r,b in edges(self.graph()):
            self.assertNotIn(b,{'fill(2)','Worker.h','Quick start','interface Worker'})

    def test_private(self):
        """Check plain and decompressed artifacts, including block scalar contents."""
        self.step({'a.yml':'key: |\n  KEEP_PRIVATE: 42\n- name: KEEP_PRIVATE\n',
                   'a.toml':'[[tools]]\nkey = """\nKEEP_PRIVATE = true\n"""\nx = ["KEEP_PRIVATE"]\n',
                   'a.md':'# Public\n```md\n# KEEP_PRIVATE\n```\n[ref](https://x/KEEP_PRIVATE)\n',
                   'chart/templates/demo.tpl':'{{/* .Values.KEEP_PRIVATE */}} {{ "KEEP_PRIVATE" }}'})
        self.assertNotIn('KEEP_PRIVATE',json.dumps(self.graph()))
        for row in rows(self.snapshot):
            self.assertNotIn(b'KEEP_PRIVATE',row)

    def test_helm(self):
        """Two chart roots must not see each other's helper or values."""
        self.flags=['--semantic']
        files={p+'/'+k:v for p in ('a','b') for k,v in SAMPLE.items() if k.startswith(('templates/','values'))}
        self.step(files)
        graph=self.graph()
        for link in graph['links']:
            self.assertEqual(link['source'][0],link['target'][0])
        self.assertEqual(edges(graph).count(('demo.tag','reads','image.tag')),2)
        self.step({'a/values.yaml':'image:\n  repo: x','b/templates/_helpers.tpl':None})
        self.assertEqual(edges(self.graph()).count(('demo.tag','reads','image.tag')),0)
        self.step({'a/values.yaml':SAMPLE['values.yaml']})
        self.assertEqual(edges(self.graph()).count(('demo.tag','reads','image.tag')),1)

    def test_path_collisions(self):
        """Ordinary C++ and MATLAB remain available across an Objective-C rename."""
        self.flags=['--semantic']
        self.step({'a.m':'function y = leaf()\ny = 1;\nend\n','b.h':'int leaf(){return 2;}',
                   'demo.mm':SAMPLE['Worker.m'],'Worker.h':SAMPLE['Worker.h']})
        def counts():
            return {p:v['files'] for p,v in self.graph()['metadata']['providers'].items()}
        self.assertEqual(counts(),{'native-objc':2,'native-matlab':1,'native-cpp':1})
        self.step({'a.m':SAMPLE['Worker.m'],'b.h':'@interface Other\n@end'})
        self.assertEqual(counts(),{'native-objc':4})
        self.step({'demo.mm':None})
        self.assertEqual(counts(),{'native-objc':3})

    def test_markdown(self):
        """Check relative navigation, repeated headings, code and directory boundaries."""
        self.step({'folder/note.markdown':'# A\n\n[B](../root.MD#b-1) `[inline](../root.MD#b)`\n'
                   '![img](../root.MD#b) [outside](../../root.MD#b)\n',
                   'root.MD':'# B\n# B\n'})
        targets=[e['target'] for e in self.graph()['links'] if e['relation']=='links']
        self.assertEqual(targets,['root.MD:2:3'])

    def test_markdown_line_endings(self):
        """Page anchors retain UTF-16 columns through LF, CRLF and bare CR updates."""
        for newline in ('\n', '\r\n', '\r'):
            self.step({'title.md': newline.join(['😀Title', '=======', '[ref](blank.md)']),
                       'blank.md': newline + '# Heading'})
            graph = self.graph()
            page = {n['file']: n['column'] for n in graph['nodes'] if n['kind']=='markdown-page'}
            self.assertEqual(page, {'title.md': 8, 'blank.md': 1})
            self.assertIn(('😀Title', 'links', 'blank.md'), edges(graph))

    def test_chart_and_setext(self):
        """Match Chart metadata, merge aliases and Setext headings."""
        self.step({'Chart.yaml':'name: sample\nappVersion: 1.0.0',
                   'templates/NOTES.txt':'{{ .Chart.Name }} {{ .Chart.AppVersion }}',
                   'config.yml':'default: &base\n  key: 7\ncopy:\n  <<: *base\n',
                   'doc.md':'Title\n=====\n[child](#child)\nChild\n-----\n'})
        actual=edges(self.graph())
        self.assertIn(('templates/NOTES.txt','reads','appVersion'),actual)
        self.assertIn(('templates/NOTES.txt','reads','name'),actual)
        self.assertIn(('copy.<<','uses','default'),actual)
        self.assertIn(('Title','links','Child'),actual)

    def test_split_signature(self):
        """Select one kernel signature and one call while keeping physical coordinates."""
        shader = """void mps(){}
void plain(){}
kernel void pool(int x,
#ifdef NANO_MPS
                 int y [[buffer(2)]]) {
#else
                 int y [[buffer(3)]], int z) {
#endif
#ifdef NANO_MPS
    /* 😀 */ mps();
#else
    plain();
#endif
}
"""
        self.step({'pool.metal': shader})
        graph = self.graph()
        self.assertNotIn('diagnostics', graph['metadata'])
        self.assertEqual(edges(graph), [('pool(3)', 'calls', 'plain(0)')])
        self.assertEqual(graph['links'][0]['line'], 12)

        self.snapshot = None
        self.flags = ['--semantic', '--define', 'NANO_MPS']
        self.step({'pool.metal': shader})
        graph = self.graph()
        self.assertNotIn('diagnostics', graph['metadata'])
        self.assertEqual(edges(graph), [('pool(2)', 'calls', 'mps(0)')])
        link = graph['links'][0]
        self.assertEqual((link['source'], link['line'], link['column']), ('pool.metal:3:13', 10, 14))
        self.step({'pool.metal': '\n' + shader})
        self.assertEqual(self.graph()['links'][0]['line'], 11)

    def test_conditional_import_and_selector(self):
        """Reject an inactive import and malformed method, even outside semantic mode."""
        self.flags = ['--define', 'FAST']
        body = """#if defined(__OBJC__) && defined(FAST)
#import "Good.h"
#else
#import "Hidden.h"
#endif
@implementation Test
#ifdef FAST
- (void)work { [self run]; }
#else
- (void)broken { [self ignore; }
#endif
- (void)run {}
@end
"""
        self.step({'Good.h': '@interface Good\n@end', 'Hidden.h': '@interface Hidden\n@end', 'x.m': body})
        graph = self.graph()
        self.assertNotIn('diagnostics', graph['metadata'])
        self.assertIn(('-[Test work]', 'calls', '-[Test run]'), edges(graph))
        imports = [(e['name'], e['line'], e['column']) for e in graph['links'] if e['relation'] == 'includes']
        self.assertEqual(imports, [('Good.h', 2, 10)])

    def test_broken_declaration(self):
        """Drop damaged bodies without exporting their calls or suppressing diagnostics."""
        shader = """void leaf() {}
kernel void broken() { if (x) { leaf(]; } }
kernel void tail() { leaf(); }
void truncated() { leaf();
"""
        host = """@implementation Work
-(void)broken { [self tail; }
-(void)run { [self tail]; }
-(void)tail {}
@end
"""
        self.step({'x.metal': shader, 'x.mm': host})
        graph = self.graph()
        self.assertEqual(graph['metadata']['diagnostics']['failedFileCount'], 2)
        self.assertFalse({'broken', 'truncated'} & {n['name'] for n in graph['nodes']})
        calls = [edge for edge in edges(graph) if edge[1] == 'calls']
        self.assertCountEqual(calls, [('tail(0)', 'calls', 'leaf(0)'), ('-[Work run]', 'calls', '-[Work tail]')])
        self.step({'x.mm': None, 'x.metal': 'void leaf() {}\nvoid tail() { leaf(); }'})
        self.assertNotIn('diagnostics', self.graph()['metadata'])

    def test_uncertain_directive(self):
        """Unresolved probes silence both arms, while invalid nesting rejects the unit."""
        probe = '#if EXTERNAL_PROBE(FOO)\nvoid a(){}\n#else\nvoid b(){}\n#endif\nvoid safe(){}'
        self.step({'probe.metal': probe})
        self.assertEqual([n['name'] for n in self.graph()['nodes']], ['safe'])
        self.assertEqual(self.graph()['metadata']['diagnostics']['issues'][0]['code'], 'NATIVE_ANALYSIS')
        self.step({'probe.metal': 'void unsafe(){}\n#ifdef OPEN\nvoid nested(){}'})
        self.assertFalse(self.graph()['nodes'])
        self.assertEqual(self.graph()['metadata']['diagnostics']['failedFileCount'], 1)

    def test_unknown_argument_and_signature(self):
        """An omitted group cannot turn an argument, parameter or selector into an empty one."""
        shader = """void leaf() {}
void leaf(int x) {}
kernel void test() {
  leaf(3);
  leaf(
#if UNAVAILABLE(A)
  1
#else
  2
#endif
  );
  leaf();
}
void broken(
#if UNAVAILABLE(A)
int x
#else
int y
#endif
) {}
void safe() { leaf(4); }
"""
        host = """@implementation Work
- (void)leaf {}
- (void)leaf:(int)x {}
- (void)run {
  [self leaf:2];
  [self leaf
#if PROBE(A)
    :0
#else
    :1
#endif
  ];
  [self leaf];
}
- (void)broken
#if PROBE(A)
:(int)x
#else
:(int)y
#endif
{}
@end
"""
        for mode in ([], ['--semantic']):
            with self.subTest(flags=mode):
                self.flags = mode
                self.snapshot = None
                self.step({'a.metal': shader, 'x.m': host})
                graph = self.graph()
                self.assertEqual(graph['metadata']['diagnostics']['failedFileCount'], 2)
                self.assertNotIn('broken', [node['name'] for node in graph['nodes']])
                names = {node['id']: node['signature'] for node in graph['nodes']}
                calls = [(names[link['source']], names[link['target']], link['line'])
                         for link in graph['links'] if link['relation'] == 'calls']
                self.assertCountEqual(calls, [('test(0)', 'leaf(1)', 4), ('test(0)', 'leaf(0)', 12),
                                              ('safe(0)', 'leaf(1)', 21),
                                              ('-[Work run]', '-[Work leaf:]', 5),
                                              ('-[Work run]', '-[Work leaf]', 13)])

    def test_unknown_macro_writes(self):
        """Unknown writes affect conditions and alias chains until a definite define or undef."""
        shader = """void target() {}
void old() {}
#define CALL old
#define ORIGINAL old
#define INDIRECT CALL
#if EXT(A)
#define FAST 1
#undef CALL
#undef ORIGINAL
#else
#define FAST 2
#define CALL target
#endif
#ifdef FAST
kernel void active() {}
#else
kernel void impossible() {}
#endif
#if !defined(FAST)
void undefinedFast() {}
#endif
#if FAST == 0
void zero() {}
#endif
#ifdef ORIGINAL
void stale() {}
#endif
void safe() { ORIGINAL(); INDIRECT(); target(); }
#define CALL target
void restored() { INDIRECT(); }
#undef FAST
#ifndef FAST
void reset() {}
#endif
"""
        for mode in ([], ['--semantic']):
            with self.subTest(flags=mode):
                self.flags = mode
                self.snapshot = None
                self.step({'macro.metal': shader})
                graph = self.graph()
                self.assertEqual(graph['metadata']['diagnostics']['issues'][0]['code'], 'NATIVE_ANALYSIS')
                names = {n['name'] for n in graph['nodes'] if n['kind'].startswith('metal-')}
                self.assertEqual(names, {'target', 'old', 'safe', 'restored', 'reset'})
                self.assertCountEqual(edges(graph), [('safe(0)', 'calls', 'target(0)'),
                                                     ('restored(0)', 'calls', 'target(0)')])

    def test_stages(self):
        """Keep shader stages distinct and avoid choosing between two identical names."""
        self.step({'a.metal':'vertex float v(){return 1;} fragment float f(){return 2;}\n',
                   'render.metal':SAMPLE['render.metal'],'Worker.m':SAMPLE['Worker.m']})
        kinds={n['kind'] for n in self.graph()['nodes']}
        self.assertTrue({'metal-vertex','metal-fragment','metal-kernel'}<=kinds)
        self.step({'copy.metal':SAMPLE['render.metal']})
        self.assertNotIn(('-[Worker run]','uses','fill(2)'),edges(self.graph()))


if __name__=='__main__':
    stream.BINARY=sys.argv[1]
    unittest.main(argv=sys.argv[:1])
