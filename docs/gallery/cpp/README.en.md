[All examples](../README.md) · [Русский](README.md)

# C++ · a call on a temporary object

The temporary `Scanner{}` has a known type, so the call in `run` reaches `Scanner.read`. A factory with an unknown return type can leave its call unresolved.

[scan.cpp](src/scan.cpp)

~~~cpp
struct Scanner {
    int read() { return 1; }
};

int run() {
    return Scanner{}.read();
}
~~~

## Graph

~~~mermaid
flowchart LR
    n0["Scanner<br/>struct<br/>scan.cpp · L1"]
    n1["Scanner.read(0)<br/>method<br/>scan.cpp · L2"]
    n2["run<br/>function<br/>scan.cpp · L5"]
    n2 -->|"calls"| n1
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `run` | `calls` | `Scanner.read(0)` | [scan.cpp:6:22](src/scan.cpp#L6) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/cpp/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
