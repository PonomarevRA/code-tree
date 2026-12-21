[All examples](../README.md) · [Русский](README.md)

# Python · a call during module initialization

After the import, `configure()` runs during module initialization. In `--semantic` mode, the graph connects `app.py` to `configure` and records the separate call inside `start`. Both edges point to the declaration in `settings.py`.

[app.py](src/app.py)

~~~python
from settings import configure

configure()


def start():
    return configure()
~~~

[settings.py](src/settings.py)

~~~python
def configure():
    return {"mode": "daily"}
~~~

## Graph

~~~mermaid
flowchart LR
    n0["start<br/>function<br/>app.py · L6"]
    n1["app.py<br/>module<br/>app.py · L1"]
    n2["configure<br/>function<br/>settings.py · L1"]
    n0 -->|"calls"| n2
    n1 -->|"calls"| n2
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `start` | `calls` | `configure` | [app.py:7:12](src/app.py#L7) |
| `app.py` | `calls` | `configure` | [app.py:3:1](src/app.py#L3) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/python-startup/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
