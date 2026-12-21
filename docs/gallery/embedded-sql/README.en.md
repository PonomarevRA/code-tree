[All examples](../README.md) · [Русский](README.md)

# SQL in Python · a query in a string

The static `SELECT` string becomes an embedded SQL fragment. The graph shows the `catalog` table and links the query to its Python host. The analyzer reads the source text without executing the query.

[catalog.py](src/catalog.py)

~~~python
def load_catalog(db):
    return db.execute("SELECT sku FROM catalog")
~~~

## Graph

~~~mermaid
flowchart LR
    n0["load_catalog<br/>function<br/>catalog.py · L1"]
    n1["sql<br/>embedded:sql<br/>catalog.py · L2"]
    n2["SELECT<br/>embedded:sql:statement<br/>catalog.py · L2"]
    n3["catalog<br/>embedded:sql:table<br/>catalog.py · L2"]
    n4["catalog.py<br/>module<br/>catalog.py · L1"]
    n1 -->|"contains"| n2
    n1 -->|"contains"| n3
    n4 -->|"contains"| n1
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `sql` | `contains` | `SELECT` | [catalog.py:2:24](src/catalog.py#L2) |
| `sql` | `contains` | `catalog` | [catalog.py:2:40](src/catalog.py#L2) |
| `catalog.py` | `contains` | `sql` | [catalog.py:2:23](src/catalog.py#L2) |

`execute` at `catalog.py:2:15` has no target in this graph (`unresolved`).

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/embedded-sql/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
