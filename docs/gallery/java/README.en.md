[All examples](../README.md) · [Русский](README.md)

# Java · reading and writing one field

The assignment uses `value` on both sides, so the method has both a write and a read edge to it. The return statement produces a second read.

[Counter.java](src/Counter.java)

~~~java
class Counter {
    private int value;

    int increment() {
        value = value + 1;
        return value;
    }
}
~~~

## Graph

~~~mermaid
flowchart LR
    n0["Counter.increment(0)<br/>method<br/>Counter.java · L4"]
    n1["Counter<br/>class<br/>Counter.java · L1"]
    n2["value<br/>field<br/>Counter.java · L2"]
    n0 -->|"writes_field"| n2
    n0 -->|"reads_field ×2"| n2
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `Counter.increment(0)` | `writes_field` | `value` | [Counter.java:5:9](src/Counter.java#L5) |
| `Counter.increment(0)` | `reads_field` | `value` | [Counter.java:5:17](src/Counter.java#L5) |
| `Counter.increment(0)` | `reads_field` | `value` | [Counter.java:6:16](src/Counter.java#L6) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/java/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
