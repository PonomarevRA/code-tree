[All examples](../README.md) · [Русский](README.md)

# Rust · a direct call

The public function `total` calls the local function `double`. To try `callers` or `callees`, use the node ID from the current export.

[lib.rs](src/lib.rs)

~~~rust
fn double(value: i32) -> i32 {
    value * 2
}

pub fn total(value: i32) -> i32 {
    double(value)
}
~~~

## Graph

~~~mermaid
flowchart LR
    n0["double<br/>function<br/>lib.rs · L1"]
    n1["total<br/>function<br/>lib.rs · L5"]
    n1 -->|"calls"| n0
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `total` | `calls` | `double` | [lib.rs:6:5](src/lib.rs#L6) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/rust/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
