"""Compare LF, CRLF, CR and incremental parity on a fixed provider matrix."""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import tempfile

from design import blend
from formats import SAMPLE
from language_matrix import CASES
from stream import frames, invoke
from template_ir import LOW, TEMPLATES


def groups():
    """Preserve original case paths within each project namespace."""
    language = {key + '/' + path: body for key, files in CASES.items() for path, body in files.items()}
    language.update({
        'm.erl': '-module(m).\n-export([run/0]).\nleaf() -> ok.\nrun() -> leaf().',
        'x.rkt': '#lang racket\n(define (leaf) 1)\n(define (run) (leaf))',
        'x.scm': '(define (leaf) 1)\n(define (run) (leaf))',
        'x.lisp': '(defun leaf () 1)\n(defun run () (leaf))',
        'x.clj': '(defn leaf [] 1)\n(defn run [] (leaf))',
        'x.zzq': 'fn leaf() { return 1; }\nfn run() { return leaf(); }',
    })
    hardware = {
        'soc.dtsi': '/ { led: led {}; };',
        'board.dts': '/dts-v1/;\n#include "soc.dtsi"\n/ { };',
        'top.sv': 'module Top;\n Leaf inst();\nendmodule',
        'cell.v': 'module Leaf(input clk);\nendmodule',
        'cell.vhd': 'entity Cpu is port(Inp : in bit; Q : out bit); end;',
        'app.pio': '.program pulse\nagain: jmp pin, again',
        'board.kicad_pcb': '(kicad_pcb (footprint "Device:R" (fp_text reference "R1") (pad "1" smd rect (net "GND"))))',
        'x.scad': 'module mount() { bracket(); }\nmodule bracket() { sphere(3); }',
        'part.step': "DATA;\n#1=VERTEX_POINT('',#2);\n#2=CARTESIAN_POINT('',(1.,2.,3.));\nENDSEC;",
        'scene.blend': blend(),
        'platformio.ini': '[env:control]\nboard = esp32dev',
        'fw/sketch.yaml': 'profiles:\n    bench:\n        fqbn: "arduino:avr:uno"',
        'sdkconfig': 'CONFIG_LED_GPIO=4\nCONFIG_LIGHT_PIN=04',
        'test.ioc': 'Mcu.Name=STM32F407VGTx\nPA10.Signal=GPXTI10\nPB10.Signal=GPXTI10',
    }
    projects = {
        'CMakeLists.txt': 'project(demo)\nadd_executable(myapp app.c)',
        'app.c': 'int main(void) {return 0;}',
        'a/a.csproj': '<Project><ItemGroup><ProjectReference Include="../b/b.csproj"/></ItemGroup></Project>',
        'b/b.csproj': '<Project/>',
        'app/build.gradle': "dependencies { implementation project(':lib') }",
        'lib/build.gradle.kts': 'plugins { java }',
        'tsconfig.json': '{"files":["main.ts"]}',
        'main.ts': 'function main() {}',
    }
    return [('code', language, ['--infer']), ('formats', SAMPLE | LOW | TEMPLATES, []),
            ('hardware', hardware, []), ('projects', projects, ['--semantic'])]


def variants(files, ending):
    """Insert one blank line so one-line fixtures also test a real row transition."""
    return {k: ('\n' + v + '\n').replace('\n', ending) if isinstance(v, str) else v
            for k, v in files.items()}


def project(graph):
    """Compare source and target identity and coordinates, including repeated sites."""
    nodes = {}
    buckets = defaultdict(lambda: {'nodes': [], 'edges': []})
    for n in graph['nodes']:
        pos = (n['provider'], n['file'], n['name'], n['kind'], n['signature'], n['line'], n['column'])
        nodes[n['id']] = pos
        buckets[n['provider']]['nodes'].append(pos)
    for e in graph['links']:
        src, dst = nodes[e['source']], nodes[e['target']]
        buckets[src[0]]['edges'].append((src, e['relation'], dst, e['line'], e['column']))
    for value in buckets.values():
        value['nodes'].sort()
        value['edges'].sort()
    return buckets


def build(binary, path, files, flags, previous=None, directory=False):
    """Validate the complete snapshot and retain the exported semantics."""
    command = ['update', previous, path] if previous else ['stream', path, '--index', *flags]
    if directory:
        source = path.with_suffix('.sources')
        for name, body in files.items():
            target = source / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(body.encode())
        invoke(binary, 'build', source, path, '--index', *flags)
    else:
        invoke(binary, *command, data=b''.join(frames(files)))
    if not invoke(binary, 'verify', path)['verified']:
        raise ValueError('snapshot verification failed')
    return invoke(binary, 'export', path)


# One explicit positive control per route. Check every additional observed
# site against its LF counterpart, including endpoints and coordinates.
EXPECTED = {
    'bsl': ('Вывести', 'calls', 'Сумма'), 'oscript': ('Run', 'calls', 'Save'),
    '1cquery': ('ВЫБРАТЬ', 'reads', 'Справочник.Товары'), 'abap': ('ztest', 'calls', 'do_work'),
    'sql': ('CALL', 'calls', 'app.sync'), 'graphql': ('User', 'uses', 'Info'),
    'markup': ('p', 'uses', '.note'), 'cil': ('Go', 'calls', 'Add'),
    'markdown': ('Title', 'links', 'Quick start'), 'objc': ('run', 'calls', 'draw:at:'),
    'wat': ('entry', 'calls', 'leaf'), 'toml': ('tool.settings', 'contains', 'name'),
    'mustache': ('doc.mustache', 'includes', 'partials/footer.mustache'),
    'llvm': ('main', 'calls', 'leaf'),
    'liquid': ('shop/templates/item.liquid', 'includes', 'shop/snippets/tile.liquid'),
    'metal': ('fill', 'calls', 'helper'), 'helm': ('demo.tag', 'reads', 'tag'),
    'yaml': ('other', 'uses', 'defaults'),
    'twig': ('views/index.twig', 'inherits', 'views/layout.twig'),
    'handlebars': ('views/mail.hbs', 'includes', 'views/partials/header.hbs'),
    'jinja': ('main', 'calls', 'card'), 'pio': ('again', 'jumps_to', 'again'),
    'devicetree': ('board.dts', 'includes', 'soc.dtsi'), 'kicad': ('R1.1', 'connects', 'GND'),
    'verilog': ('Leaf', 'contains', 'clk'), 'vhdl': ('Cpu', 'contains', 'Q'),
    'arduino-cli': ('bench', 'contains', 'arduino:avr:uno'),
    'step': ('#1 VERTEX_POINT', 'references', '#2 CARTESIAN_POINT'),
    'platformio': ('env:control', 'contains', 'esp32dev'), 'blender': ('Gear', 'uses', 'Wheel'),
    'esp-idf': ('CONFIG_LED_GPIO', 'configures', '4'),
    'cubemx': ('GPXTI10', 'configures', 'PA10'), 'systemverilog': ('inst', 'instantiates', 'Leaf'),
    'openscad': ('mount', 'instantiates', 'bracket'), 'cmake': ('CMakeLists.txt', 'contains', 'app.c'),
    'msbuild': ('a/a.csproj', 'depends_on', 'b/b.csproj'),
    'gradle': ('app/build.gradle', 'depends_on', 'lib/build.gradle.kts'),
    'tsconfig': ('tsconfig.json', 'contains', 'main.ts'),
}
for provider in set(CASES) | {'clojure', 'lisp', 'scheme', 'racket', 'erlang', 'inferred'}:
    EXPECTED.setdefault(provider, ('run', 'calls', 'leaf'))


def run(binary, folder):
    """Build all inputs and update LF to CR in an independent snapshot."""
    observed = defaultdict(lambda: defaultdict(lambda: {'nodes': [], 'edges': [], 'errors': 0}))
    parity = {}
    for name, files, flags in groups():
        lf = folder / (name + '-lf')
        cold = folder / (name + '-cr')
        delta = folder / (name + '-delta')
        for mode, ending in [('lf', '\n'), ('crlf', '\r\n'), ('cr', '\r'), ('delta', '\r'), ('directory', '\n')]:
            path = folder / (name + '-' + mode)
            inputs = variants(files, ending)
            if mode == 'delta':
                inputs = dict(reversed(list(inputs.items())))
            graph = build(binary, path, inputs, flags, lf if mode == 'delta' else None,
                          directory=mode == 'directory')
            buckets = project(graph)
            for route, stats in graph['metadata']['providers'].items():
                target = observed[route.removeprefix('native-')][mode]
                target['errors'] += stats['errors']
                for field in ('nodes', 'edges'):
                    target[field].extend(buckets[route][field])
        parity[name] = all((cold / file).read_bytes() == (delta / file).read_bytes()
                           for file in ('graph.ctg', 'facts.cti'))
    return observed, parity


def digest(value):
    """Use a stable fingerprint to compare complete provider projections across builds."""
    data = json.dumps(value, sort_keys=True, separators=(',', ':')).encode()
    return hashlib.sha256(data).hexdigest()


def summarize(observed, parity, controls):
    """Separate positive control hits from exact equivalence on all graph locations."""
    summary = {}
    totals = Counter()
    for key, expected in sorted(EXPECTED.items()):
        result = observed[key]
        lf = result['lf']
        checks = {}
        for mode in ('lf', 'crlf', 'cr', 'delta'):
            row = result[mode]
            links = {(a[2], relation, b[2]) for a, relation, b, _, _ in row['edges']}
            checks[mode + '_hit'] = expected in links and row['errors'] == 0
        checks['directory_matches_stream'] = result['directory'] == lf
        checks['lf_matches_before'] = lf == controls[key]['lf']
        checks['cr_matches_lf'] = result['cr'] == lf
        checks['crlf_matches_lf'] = result['crlf'] == lf
        checks['delta_matches_cold'] = result['delta'] == result['cr']
        totals.update(checks)
        summary[key] = dict(expected=expected, lf_nodes=len(lf['nodes']), lf_edges=len(lf['edges']),
                            lf_projection_sha256=digest(lf), **checks)
    return dict(provider_count=len(summary), totals=totals, graph_and_facts_delta_parity=parity,
                providers=summary)


def compare(before, after):
    """Analyze identical fixture bytes using two isolated builds."""
    with tempfile.TemporaryDirectory() as d:
        old, p1 = run(before, Path(d) / 'old')
        new, p2 = run(after, Path(d) / 'new')
    return {'method': 'One positive control per route. Compare every emitted endpoint and position to LF.',
            'binary_control': 'Blender passed unchanged in all variants.',
            'binary_sha256': [hashlib.sha256(p.read_bytes()).hexdigest() for p in (before, after)],
            'groups': {name: {'files': len(files), 'flags': flags, 'frames_sha256': hashlib.sha256(
                b''.join(frames(variants(files, '\n')))).hexdigest()} for name, files, flags in groups()},
            'before': summarize(old, p1, old), 'after': summarize(new, p2, old)}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('before', type=Path)
    parser.add_argument('after', type=Path)
    args = parser.parse_args()
    print(json.dumps(compare(args.before.resolve(), args.after.resolve()), ensure_ascii=False,
                     sort_keys=True, indent=2))
