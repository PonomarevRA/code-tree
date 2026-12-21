[All examples](../README.md) · [Русский](README.md)

# SQL · source and destination tables

The `INSERT` node reads the `orders` table and writes to `totals`. Both edges point from the statement to a table. The built-in aggregate `SUM` has no declaration in the supplied files.

[report.sql](src/report.sql)

~~~sql
CREATE TABLE orders (id INTEGER, amount INTEGER);
CREATE TABLE totals (amount INTEGER);

INSERT INTO totals (amount)
SELECT SUM(amount) FROM orders;
~~~

## Graph

~~~mermaid
flowchart LR
    n0["orders<br/>table<br/>report.sql · L1"]
    n1["totals<br/>table<br/>report.sql · L2"]
    n2["INSERT<br/>query<br/>report.sql · L4"]
    n2 -->|"writes"| n1
    n2 -->|"reads"| n0
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `INSERT` | `writes` | `totals` | [report.sql:4:13](src/report.sql#L4) |
| `INSERT` | `reads` | `orders` | [report.sql:5:25](src/report.sql#L5) |

`SUM` at `report.sql:5:8` has no target in this graph (`unresolved`).

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/sql/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
