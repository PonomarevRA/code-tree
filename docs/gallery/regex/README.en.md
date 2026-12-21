[All examples](../README.md) · [Русский](README.md)

# Regex in Python · a backreference

The pattern declares a named group `tag` and refers to it later. The `references` edge points from the backreference to the capture. The pattern belongs to the module in this export, and the external `search` call has no local target.

[route.py](src/route.py)

~~~python
import re


def find_tag(text):
    return re.search(r"(?P<tag>[A-Z]+)-(?P=tag)", text)
~~~

## Graph

~~~mermaid
flowchart LR
    n0["find_tag<br/>function<br/>route.py · L4"]
    n1["Regex<br/>embedded:regex<br/>route.py · L5"]
    n2["tag<br/>embedded:regex-capture<br/>route.py · L5"]
    n3["bracket<br/>embedded:regex-character-class<br/>route.py · L5"]
    n4["+<br/>embedded:regex-quantifier<br/>route.py · L5"]
    n5["tag<br/>embedded:regex-backreference<br/>route.py · L5"]
    n6["route.py<br/>module<br/>route.py · L1"]
    n1 -->|"contains"| n2
    n1 -->|"contains"| n5
    n2 -->|"contains"| n3
    n2 -->|"contains"| n4
    n5 -->|"references"| n2
    n6 -->|"contains"| n1
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `Regex` | `contains` | `tag (capture)` | [route.py:5:24](src/route.py#L5) |
| `Regex` | `contains` | `tag (backreference)` | [route.py:5:40](src/route.py#L5) |
| `tag (capture)` | `contains` | `bracket (character-class)` | [route.py:5:32](src/route.py#L5) |
| `tag (capture)` | `contains` | `+ (quantifier)` | [route.py:5:37](src/route.py#L5) |
| `tag (backreference)` | `references` | `tag (capture)` | [route.py:5:40](src/route.py#L5) |
| `route.py` | `contains` | `Regex` | [route.py:5:22](src/route.py#L5) |

`search` at `route.py:5:15` has no target in this graph (`unresolved`).

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/regex/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
