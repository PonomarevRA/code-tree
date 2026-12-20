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
