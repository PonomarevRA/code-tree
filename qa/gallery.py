"""Regenerate or verify Markdown diagrams and complete CLI exports for the gallery."""
import argparse
from collections import Counter
from html import escape
import json
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GALLERY = ROOT / 'docs/gallery'
LANGUAGES = {'.py': 'python', '.cs': 'csharp', '.cpp': 'cpp', '.c': 'c', '.h': 'c',
             '.ts': 'typescript', '.java': 'java', '.go': 'go', '.rs': 'rust',
             '.lua': 'lua', '.luau': 'lua', '.bsl': 'bsl', '.sql': 'sql', '.sol': 'solidity'}

TEXT = {
    'en': {
        'all': '[All examples](../README.md) · [Русский](README.md)',
        'columns': '| Source | Relation | Target | Source location |',
        'unresolved': '`{name}` at `{location}` has no target in this graph (`{reason}`).',
        'graph': 'Graph', 'native': 'Native analysis', 'extended': 'With the extension',
        'export': 'Full JSON export', 'reproduce': 'Reproduce from the Code Tree root',
    },
    'ru': {
        'all': '[Все примеры](../README.ru.md) · [English](README.en.md)',
        'columns': '| Откуда | Связь | Куда | Место в исходнике |',
        'unresolved': 'Обращение `{name}` в `{location}` осталось без цели в этом графе (`{reason}`).',
        'graph': 'Граф', 'native': 'Встроенный анализ', 'extended': 'С расширением',
        'export': 'Полный экспорт JSON', 'reproduce': 'Повторить из корня Code Tree',
    },
}


def flags(case, plugins, extended):
    """Use the same build profile in the runnable command and the checked export."""
    args = ['--semantic', *case.get('flags', [])]
    if extended and 'plugin' in case:
        args.extend(['--plugin', str(plugins / (case['plugin'] + '.so'))])
    return args


def build(cli, src, options):
    """Fail before publishing examples if a source cannot be processed or verified."""
    with tempfile.TemporaryDirectory() as work:
        snapshot = Path(work) / 'map'
        result = json.loads(subprocess.check_output([cli, 'build', src, snapshot, *options]))
        if any(provider['errors'] for provider in result['providers'].values()):
            raise ValueError(f'{src}: {result}')
        if not json.loads(subprocess.check_output([cli, 'verify', snapshot]))['verified']:
            raise ValueError(f'{src}: snapshot verification failed')
        graph = json.loads(subprocess.check_output([cli, 'export', snapshot]))
        if not graph['links'] or result != graph['metadata']:
            raise ValueError(f'{src}: missing links or mismatched metadata')
        return graph


def label(node):
    """Disambiguate method names and regex groups without parsing their signatures."""
    if node['kind'] == 'method':
        return node['signature']
    if node['kind'].startswith('embedded:regex-'):
        return node['name'] + ' (' + node['kind'].split('regex-')[1] + ')'
    return node['name']


def diagram(graph):
    """Group parallel links only in the picture. The site table retains every edge."""
    ids = {n['id']: f'n{i}' for i, n in enumerate(graph['nodes'])}
    counts = Counter((e['source'], e['relation'], e['target']) for e in graph['links'])
    connected = {key for a, _, b in counts for key in (a, b)}
    lines = ['~~~mermaid', 'flowchart LR']
    for node in graph['nodes']:
        if node['kind'] == 'module' and node['id'] not in connected:
            continue
        title = escape(node['signature'] if node['kind'] == 'method' else node['name'])
        kind = escape(node['kind'])
        file = escape(node['file'])
        lines.append(f'    {ids[node["id"]]}["{title}<br/>{kind}<br/>{file} · L{node["line"]}"]')
    for (src, relation, dst), count in counts.items():
        repeat = f' ×{count}' if count > 1 else ''
        lines.append(f'    {ids[src]} -->|"{escape(relation)}{repeat}"| {ids[dst]}')
    return [*lines, '~~~', '']


def sites(graph, text):
    """List every concrete site, linking to one-based source locations."""
    nodes = {node['id']: node for node in graph['nodes']}
    lines = [text['columns'], '|---|---|---|---|']
    for edge in graph['links']:
        src = nodes[edge['source']]
        dst = nodes[edge['target']]
        file = src['file']
        location = f'{file}:{edge["line"]}:{edge["column"]}'
        lines.append(f'| `{label(src)}` | `{edge["relation"]}` | `{label(dst)}` | '
                     f'[{location}](src/{file}#L{edge["line"]}) |')
    lines.append('')
    for node in graph['nodes']:
        for ref in node.get('unresolved', []):
            location = f'{node["file"]}:{ref["line"]}:{ref["column"]}'
            lines.extend([text['unresolved'].format(name=ref['name'], location=location, reason=ref['reason']), ''])
    return lines


def page(folder, case, graphs, language):
    """Render both locales from the same source and verified graph."""
    text = TEXT[language]
    description = case['en'] if language == 'en' else case
    lines = [text['all'], '', '# ' + description['title'], '', description['lesson'], '']
    commands = ['make all language-examples' if 'plugin' in case else 'make all',
                'work=$(mktemp -d)']
    for source in sorted((folder / 'src').iterdir()):
        lines.extend([f'[{source.name}](src/{source.name})', '',
                      '~~~' + LANGUAGES.get(source.suffix, 'text'),
                      source.read_text(encoding='utf-8').rstrip('\n'), '~~~', ''])
    for filename, graph in graphs.items():
        extended = filename == 'graph.json'
        heading = text['graph']
        if case.get('compare'):
            heading = text['extended'] if extended else text['native']
        lines.extend(['## ' + heading, '', *diagram(graph), *sites(graph, text),
                      f'[{text["export"]}]({filename})', ''])
        options = ' '.join(flags(case, Path('out/native/plugins'), extended))
        dest = '"$work/' + Path(filename).stem + '"'
        commands.extend([f'out/native/code-tree build docs/gallery/{folder.name}/src {dest} {options}',
                         f'out/native/code-tree verify {dest}', f'out/native/code-tree export {dest}'])
    lines.extend(['## ' + text['reproduce'], '', '~~~sh', *commands, '~~~', ''])
    return '\n'.join(lines)


def outputs(cli, plugins):
    """Collect all outputs before writing so a failed parser cannot leave a partial refresh."""
    result = {}
    cases = json.loads((GALLERY / 'cases.json').read_text(encoding='utf-8'))
    if set(cases) != {src.parent.name for src in GALLERY.glob('*/src')}:
        raise ValueError('gallery source folders and cases.json differ')
    for name, case in cases.items():
        folder = GALLERY / name
        graphs = {}
        if case.get('compare'):
            graphs['native.json'] = build(cli, folder / 'src', flags(case, plugins, False))
        graphs['graph.json'] = build(cli, folder / 'src', flags(case, plugins, True))
        for filename, graph in graphs.items():
            result[folder / filename] = json.dumps(graph, ensure_ascii=False, indent=2) + '\n'
        result[folder / 'README.md'] = page(folder, case, graphs, 'ru')
        result[folder / 'README.en.md'] = page(folder, case, graphs, 'en')
    return result


def main():
    """Check by default. Require an explicit flag to replace tracked reference data."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli', type=Path)
    parser.add_argument('plugins', type=Path)
    parser.add_argument('--write', action='store_true')
    args = parser.parse_args()
    generated = outputs(args.cli, args.plugins)
    changed = []
    for path, text in generated.items():
        if path.is_file() and path.read_bytes() == text.encode('utf-8'):
            continue
        changed.append(str(path.relative_to(ROOT)))
        if args.write:
            path.write_bytes(text.encode('utf-8'))
    if changed and not args.write:
        raise SystemExit('Gallery differs from CLI output:\n' + '\n'.join(changed))
    print(f'Gallery artifacts: {len(generated)}, updated: {len(changed)}')


if __name__ == '__main__':
    main()
