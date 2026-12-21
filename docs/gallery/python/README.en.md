[All examples](../README.md) · [Русский](README.md)

# Python · two calls through an alias

The import renames `normalize` from `helpers.py` to `clean`. Both call sites are on the same line. Python evaluates the second call only if the first result is falsey. The declaration of `strip` is outside this sample.

[app.py](src/app.py)

~~~python
from helpers import normalize as clean


def title(value):
    return clean(value) or clean("draft")
~~~

[helpers.py](src/helpers.py)

~~~python
def normalize(value):
    return value.strip()
~~~

## Graph

~~~mermaid
flowchart LR
    n0["title<br/>function<br/>app.py · L4"]
    n2["normalize<br/>function<br/>helpers.py · L1"]
    n0 -->|"calls ×2"| n2
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `title` | `calls` | `normalize` | [app.py:5:12](src/app.py#L5) |
| `title` | `calls` | `normalize` | [app.py:5:28](src/app.py#L5) |

`strip` at `helpers.py:2:18` has no target in this graph (`unresolved`).

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/python/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
