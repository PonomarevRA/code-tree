"""Compare one directed semantic relation per language fixture. QA only."""
from pathlib import Path
import json
from contextlib import redirect_stdout
import sys
import tempfile

import business
import modern
import scripts
import markup
from fixture_io import mirror
from stream import invoke

BASE = {
    'javascript': {'lib.js':'function leaf() {}\nfunction run(){ leaf(); }'},
    'typescript': {'lib.ts':'function leaf(): void {}\nfunction run(): void { leaf(); }'},
    'python': {'lib.py':'def leaf(): pass\ndef run(): leaf()'},
    'go': {'lib.go':'package lib\nfunc leaf() {}\nfunc run(){ leaf() }'},
    'c': {'lib.c':'void leaf(void) {}\nvoid run(void) { leaf(); }'},
    'cpp': {'lib.cpp':'void leaf() {}\nvoid run() { leaf(); }'},
    'java': {'Lib.java':'class Lib {\n void leaf() {}\n void run() { leaf(); }\n}'},
    'csharp': {'Lib.cs':'class Lib {\n void leaf() {}\n void run() { leaf(); }\n}'},
    'shell': {'lib.sh':'#!/bin/sh\nleaf() { echo ok; }\nrun() { leaf; }\n'},
}
CASES = BASE | modern.TEST_CASES | scripts.TEST_CASES | business.TEST_CASES | markup.TEST_CASES


def relations(graph):
    """Inspect the declared endpoints. Exclude file membership and unlocated references."""
    names = {n['id']:n.get('name',n.get('label','')) for n in graph['nodes']}
    edges = graph['links'] if 'links' in graph else graph['edges']
    return [[names[e['source']],e['relation'],names[e['target']]] for e in edges
            if e.get('relation') in ('calls','reads','writes','uses')
            and e['source'] in names and e['target'] in names]


def run(engine, files):
    """Use the same file bytes and isolated output directory for every case."""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()/'src'
        mirror(root, {k:v.encode() for k,v in files.items()})
        out = root.parent/'out'
        if engine == 'graphify':
            from graphify.extract import extract
            out.mkdir()
            with redirect_stdout(sys.stderr):
                graph = extract(sorted(p for p in root.rglob('*') if p.is_file()),
                                root=root, cache_root=out, parallel=False)
        else:
            invoke(engine,'build',root,out)
            graph = invoke(engine,'export',out)
        return dict(nodes=len(graph['nodes']), relations=relations(graph),
                    failed=len(graph.get('failed_sources',[])), skipped=len(graph.get('skipped_sources',[])))


if __name__ == '__main__':
    engine = sys.argv[1]
    result = {name:run(engine, files) for name,files in CASES.items()}
    expected = {
        'bsl':['Вывести','calls','Сумма'], 'oscript':['Run','calls','Save'],
        '1cquery':['ВЫБРАТЬ','reads','Справочник.Товары'], 'abap':['ztest','calls','do_work'],
        'sql':['CALL','calls','app.sync'], 'graphql':['User','uses','Info'], 'markup':['p','uses','.note'],
    }
    for name, case in result.items():
        target = expected.get(name, ['run','calls','leaf'])
        actual = case['relations']
        if engine == 'graphify':
            actual = [[a.removeprefix('.').removesuffix('()'),r,b.removeprefix('.').removesuffix('()')]
                      for a,r,b in actual]
        case['expected'] = target
        case['matched'] = target in actual
        if engine != 'graphify' and actual != [target]:
            raise AssertionError((name,target,actual))
    print(json.dumps(result, ensure_ascii=False, indent=2))
