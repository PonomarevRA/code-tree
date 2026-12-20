"""Score frozen, extension-blinded snippets independently of scanner implementation."""
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

FIXTURE = Path(__file__).with_name('unseen_fixtures.json')
LOCK = 'f26c81bbdd5946778afc57887b5f5cda20152552eed57a09c95c4d0f525bcf19'
MEASURES = ('declarations', 'calls')
IDENT = r'[A-Za-z_][A-Za-z0-9_]*'
HEAD = re.compile(r'^\s*(?:' + IDENT + r'[ \t]+)+(' + IDENT + r')\s*\(')
PAREN = re.compile(r'\b(' + IDENT + r')\s*\(')
CONTROL = {'return', 'if', 'else', 'while', 'for', 'switch', 'throw', 'new', 'case'}


def corpus():
    """Validate the fixed truth independently of the parser, with opaque filenames."""
    raw = FIXTURE.read_bytes()
    if sha256(raw).hexdigest() != LOCK:
        raise ValueError('changed unseen fixtures require a new, separately versioned evaluation')
    files, languages = {}, {}
    truth = {m: Counter() for m in MEASURES}
    for group, case in enumerate(json.loads(raw)['cases'], 1):
        for i, example in enumerate(case['examples']):
            filename = f'example{i}.u{group:02d}'
            languages[filename] = case['language']
            files[filename] = '\n'.join(example['source']) + '\n'
            nodes = {}
            for line, name in example['declarations']:
                if name in nodes or name not in example['source'][line-1]:
                    raise ValueError((filename, line, name))
                nodes[name] = (filename, line, name)
                truth['declarations'][nodes[name]] += 1
            for caller, line, column, target in example['calls']:
                raw_line = example['source'][line-1].encode('utf-16-le')
                if not raw_line[2*(column-1):].decode('utf-16-le').startswith(target):
                    raise ValueError((filename, line, column, target))
                truth['calls'][nodes[caller], line, column, nodes[target]] += 1
    return files, languages, truth


def regex_control(files):
    """A simple line-oriented control with no dialect, nesting or literal awareness."""
    results = {m: Counter() for m in MEASURES}
    for filename, text in files.items():
        lines = text.splitlines()
        headers, names = {}, {}
        for number, line in enumerate(lines, 1):
            match = HEAD.match(line)
            if not match or line.split()[0] in CONTROL:
                continue
            name = match.group(1)
            key = (filename, number, name)
            results['declarations'][key] += 1
            names[name] = None if name in names else key
            headers[number] = (key, match.start(1))
        caller = None
        for number, line in enumerate(lines, 1):
            caller, skip = headers.get(number, (caller, None))
            if caller is None:
                continue
            for match in PAREN.finditer(line):
                target = names.get(match.group(1))
                if target is None or match.start(1) == skip:
                    continue
                column = 1 + len(line[:match.start(1)].encode('utf-16-le'))//2
                results['calls'][caller, number, column, target] += 1
    return results


def cli(binary, *args):
    """Only a successful CLI JSON reply counts as a measurement."""
    result = subprocess.run([binary, *args], capture_output=True, check=True, timeout=60)
    return json.loads(result.stdout)


def run(binary, files):
    """Supply only plaintext and opaque paths. Labels and language names stay outside."""
    with TemporaryDirectory() as tmp:
        root = Path(tmp)/'src'
        root.mkdir()
        for name, text in files.items():
            (root/name).write_bytes(text.encode())
        dest = Path(tmp)/'out'
        stats = cli(binary, 'build', root, dest, '--infer', '--index')
        if not cli(binary, 'verify', dest)['verified']:
            raise AssertionError('verification failed')
        graph = cli(binary, 'export', dest)
        sizes = {name: (dest/name).stat().st_size for name in ('graph.ctg', 'facts.cti')}
    return graph, dict(stats=stats, bytes=sizes)


def extract(graph):
    """Retain all non-container declarations and every calls edge, including repeats."""
    results = {m: Counter() for m in MEASURES}
    nodes = {}
    for node in graph['nodes']:
        if node['id'] in nodes:
            raise ValueError('duplicate node id')
        key = (node['file'], node['line'], node['name'])
        nodes[node['id']] = key
        if node['kind'] not in ('module', 'project'):
            results['declarations'][key] += 1
    for edge in graph['links']:
        if edge['relation'] == 'calls':
            key = (nodes[edge['source']], edge['line'], edge['column'], nodes[edge['target']])
            results['calls'][key] += 1
    return results


def compare(expected, actual):
    """Multiset micro counts. Empty prediction sets have no measurable precision."""
    tp = sum((expected & actual).values())
    fp = sum((actual - expected).values())
    fn = sum((expected - actual).values())
    return dict(tp=tp, fp=fp, fn=fn,
                precision=tp/(tp+fp) if tp+fp else None,
                recall=tp/(tp+fn) if tp+fn else None,
                f1=2*tp/(2*tp+fp+fn) if tp+fp+fn else None)


def grouped(data, languages):
    """Charge cross-language errors to the caller, preserving the complete target."""
    groups = {label: {m: Counter() for m in MEASURES} for label in set(languages.values())}
    for measure, rows in data.items():
        for key, count in rows.items():
            file = key[0] if measure == 'declarations' else key[0][0]
            groups[languages[file]][measure][key] += count
    return groups


def evaluate(expected, actual, languages):
    """Preserve false positive and missed coordinates so totals can be audited."""
    gold = grouped(expected, languages)
    found = grouped(actual, languages)
    scores, differences = {}, {}
    for label in sorted(gold):
        scores[label] = {m: compare(gold[label][m], found[label][m]) for m in MEASURES}
    for m in MEASURES:
        differences[m] = dict(extra=sorted((actual[m] - expected[m]).elements()),
                              missed=sorted((expected[m] - actual[m]).elements()))
    return dict(micro={m: compare(expected[m], actual[m]) for m in MEASURES},
                byLanguage=scores, differences=differences)


def main(binary):
    """Publish both scores against an identical frozen input manifest."""
    files, languages, truth = corpus()
    graph, info = run(binary, files)
    result = dict(fixtureSha256=LOCK, binarySha256=sha256(binary.read_bytes()).hexdigest(),
                  files=languages, build=info,
                  regex=evaluate(truth, regex_control(files), languages),
                  inferred=evaluate(truth, extract(graph), languages))
    print(json.dumps(result, indent=2, ensure_ascii=False))


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve(strict=True))
