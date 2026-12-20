"""Score reviewed Lua, Luau and Roblox source locations against existing snapshots.

Run open_sites.py MAPROOT PROJECTS --cli PATH with a subdirectory per project
under each root. Every probe is declared independently of the graph. The totals
describe this fixed sample only, not project-wide precision or recall.
"""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
from typing import NamedTuple


class Symbol(NamedTuple):
    """A function or method definition, including the line of its name."""
    file: str
    line: int
    name: str


class Call(NamedTuple):
    """A resolved call that must have the right enclosing function and destination."""
    caller: Symbol
    line: int
    target: Symbol


class Ignored(NamedTuple):
    """A function-like spelling in a comment or string, with a real enclosing file."""
    file: str
    line: int
    name: str


PARSER = 'lparser.c'
AST = 'Ast/src/Parser.cpp'
SUB = 'Analysis/src/Subtyping.cpp'
PATH = 'Analysis/src/TypePath.cpp'
TYPES = 'tests/conformance/explicit_type_instantiations.luau'
INLINE = 'tests/conformance/jit_inliner.luau'
BINDING = 'src/Binding.lua'
CREATE = 'src/createSignal.lua'
STORE = 'src/Store.lua'
SIGNAL = 'src/Signal.lua'
HOOKS = 'modules/react/src/ReactHooks.lua'

# Reject a source revision change before interpreting any line-based scores.
DIGESTS = {
    'lua': {
        PARSER: '918436a59eb67e22e08cc0aede69926a9af9ee106c97ce6bd9568b05c728a8c6',
    },
    'luau': {
        AST: '6f8700ac6de7c512cde1ab514606aa49a59dd0bedc659f54ec6c2679f89d717e',
        SUB: 'd3e4a45d6fd8b6f97121390b13c96e4764a3789768d0c9c496c9fa800d1a04dc',
        PATH: '02f3f312e1c78eaaf12913db3247ec3739c7c3962f704080cb726b6e4dae94a7',
        INLINE: '544ea1d5f07f31b3d6d4560d16130b69e18a390b2ad4220ee9cc0c747bd1097b',
        TYPES: 'd9b8aa1127d6e203744320d6097c3e8b743293e803495c74aec25a99eb123cd3',
    },
    'roact': {
        BINDING: 'e4fe5d4fc98df564d3a6a5d5778c9dea5bc1948b443fb93e6fbc89db3239bad2',
        CREATE: '29d941627c9c0794fe4d8de1e149ce4b6d3e90959454d7876cd011077bec1cad',
    },
    'rodux': {
        STORE: 'cb379cf492dc604f7fa128ad3993b60bb467edb857462ab3d8f844bc84373d1f',
        SIGNAL: '0b5d3ab6a0c2e0ba4e8fd45e1fb1b22f18fdc06f154b5c0ab281b3f915dbf53f',
    },
    'react-lua': {
        HOOKS: '1720b3f63b54905c8704caefaf62cacfa475fd261dd3b5c11e4452d148089793',
    },
}

DISPATCHER = Symbol(HOOKS, 46, 'resolveDispatcher')
CHECKS = {
    'lua': [
        Symbol(PARSER, 2171, 'luaY_parser'),
        Symbol(PARSER, 2052, 'statement'),
        Call(Symbol(PARSER, 2171, 'luaY_parser'), 2187, Symbol(PARSER, 2153, 'mainfunc')),
        Call(Symbol(PARSER, 2153, 'mainfunc'), 2165, Symbol(PARSER, 877, 'statlist')),
        Call(Symbol(PARSER, 877, 'statlist'), 881, Symbol(PARSER, 2052, 'statement')),
        Call(Symbol(PARSER, 2052, 'statement'), 2083, Symbol(PARSER, 1989, 'funcstat')),
    ],
    'luau': [
        Symbol(AST, 378, 'parseBlock'),
        Call(Symbol(AST, 366, 'parseChunk'), 368, Symbol(AST, 378, 'parseBlock')),
        Call(Symbol(AST, 378, 'parseBlock'), 382, Symbol(AST, 394, 'parseBlockNoScope')),
        Call(Symbol(AST, 394, 'parseBlockNoScope'), 406, Symbol(AST, 444, 'parseStat')),
        Call(Symbol(SUB, 1789, 'isSubTailCovariantWith'), 1805, Symbol(PATH, 256, 'tail')),
        Call(Symbol(SUB, 3254, 'isCovariantWith'), 3271, Symbol(PATH, 202, 'mt')),
        Ignored(AST, 336, 'lookahead'),
        Symbol(TYPES, 2, 'identity'),
        Symbol(TYPES, 15, 'typePacks'),
        Symbol(TYPES, 23, 'method'),
        Call(Symbol(INLINE, 9, 'caller'), 10, Symbol(INLINE, 6, 'positive')),
        Call(Symbol(INLINE, 32, 'caller'), 33, Symbol(INLINE, 19, 'compute')),
    ],
    'roact': [
        Symbol(BINDING, 13, 'getValue'),
        Symbol(BINDING, 23, '__tostring'),
        Symbol(CREATE, 36, 'disconnect'),
        Call(Symbol(BINDING, 13, 'getValue'), 14, Symbol(BINDING, 36, 'getValue')),
        Call(Symbol(BINDING, 17, 'map'), 18, Symbol(BINDING, 65, 'map')),
        Call(Symbol(BINDING, 40, 'create'), 43, Symbol(CREATE, 15, 'createSignal')),
        Ignored(CREATE, 4, 'createSignal'),
    ],
    'rodux': [
        Symbol(STORE, 9, 'reportReducerError'),
        Symbol(STORE, 159, 'dispatch'),
        Symbol(SIGNAL, 58, 'new'),
        Call(Symbol(STORE, 46, 'new'), 68, Symbol(SIGNAL, 58, 'new')),
        Call(Symbol(SIGNAL, 69, 'connect'), 93, Symbol(SIGNAL, 16, 'immutableAppend')),
        Call(Symbol(SIGNAL, 95, 'disconnect'), 114, Symbol(SIGNAL, 31, 'immutableRemoveValue')),
        Ignored(SIGNAL, 76, 'connect'),
    ],
    'react-lua': [
        DISPATCHER,
        Symbol(HOOKS, 76, 'useContext'),
        Symbol(HOOKS, 122, 'useState'),
        Symbol(HOOKS, 246, 'useMemo'),
        Symbol(HOOKS, 304, 'useOpaqueIdentifier'),
        Call(Symbol(HOOKS, 76, 'useContext'), 81, DISPATCHER),
        Call(Symbol(HOOKS, 163, 'useRef'), 164, DISPATCHER),
        Call(Symbol(HOOKS, 246, 'useMemo'), 247, DISPATCHER),
        Call(Symbol(HOOKS, 304, 'useOpaqueIdentifier'), 305, DISPATCHER),
        Ignored(HOOKS, 293, 'useTransition'),
        Ignored(HOOKS, 294, 'resolveDispatcher'),
    ],
}


def graph_facts(graph):
    """Index observed sites once, keeping unresolved calls for negative checks."""
    nodes = {}
    definitions = set()
    seen = set()
    for node in graph['nodes']:
        path = node['file']
        key = Symbol(path, node['line'], node['name'])
        nodes[node['id']] = key
        if node['kind'] in ('function', 'method'):
            definitions.add(key)
            seen.add(key)
        for item in node.get('unresolved', []):
            seen.add(Symbol(path, item['line'], item['name']))
    calls = set()
    for edge in graph['links']:
        if edge['relation'] == 'calls':
            caller = nodes[edge['source']]
            calls.add(Call(caller, edge['line'], nodes[edge['target']]))
            seen.add(Symbol(caller.file, edge['line'], edge['name']))
    return definitions, calls, seen


def score_project(graph, project, root):
    """Match exact source sites, withholding negative credit on unparsed files."""
    for path, expected in DIGESTS[project].items():
        if hashlib.sha256((root / project / path).read_bytes()).hexdigest() != expected:
            raise ValueError(f'{project}/{path} differs from reviewed source')
    definitions, calls, seen = graph_facts(graph)
    files = {key.file for key in definitions}
    rows = []
    for probe in CHECKS[project]:
        if isinstance(probe, Call):
            row = dict(kind='call', caller=probe.caller, line=probe.line, target=probe.target,
                       matched=probe in calls)
        elif isinstance(probe, Ignored):
            observed = probe.file in files
            row = dict(kind='ignored', site=probe, observed=observed,
                       matched=observed and Symbol(*probe) not in seen)
        else:
            row = dict(kind='declaration', site=probe, matched=probe in definitions)
        rows.append(row)
    return dict(matched=sum(row['matched'] for row in rows), total=len(rows), checks=rows)


def main():
    """Emit a repeatable comparison for the five pinned source trees in MAPROOT."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('maproot', type=Path)
    parser.add_argument('projects', type=Path)
    parser.add_argument('--cli', type=Path, default=Path('out/native/code-tree'))
    parser.add_argument('--check', action='store_true', help='require every reviewed site to match')
    args = parser.parse_args()
    projects = {}
    for project in CHECKS:
        raw = subprocess.check_output([args.cli, 'export', args.maproot / project])
        projects[project] = score_project(json.loads(raw), project, args.projects)
    report = dict(projects=projects, matched=sum(p['matched'] for p in projects.values()),
                  total=sum(p['total'] for p in projects.values()))
    print(json.dumps(report, indent=2))
    if args.check and report['matched'] != report['total']:
        raise SystemExit('reviewed sites changed')


if __name__ == '__main__':
    main()
