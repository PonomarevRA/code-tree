[All examples](../README.md) · [Русский](README.md)

# C · a header include and a call

`main.c` includes `prices.h`, and `quote` calls `gross`. The export attributes the header to the shared `native-cpp` header analyzer.

[main.c](src/main.c)

~~~c
#include "prices.h"

int quote(int net) {
    return gross(net);
}
~~~

[prices.h](src/prices.h)

~~~c
static inline int gross(int net) {
    return net + net / 5;
}
~~~

## Graph

~~~mermaid
flowchart LR
    n0["quote<br/>function<br/>main.c · L3"]
    n1["main.c<br/>module<br/>main.c · L1"]
    n2["gross<br/>function<br/>prices.h · L1"]
    n3["prices.h<br/>module<br/>prices.h · L1"]
    n0 -->|"calls"| n2
    n1 -->|"includes"| n3
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `quote` | `calls` | `gross` | [main.c:4:12](src/main.c#L4) |
| `main.c` | `includes` | `prices.h` | [main.c:1:11](src/main.c#L1) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/c/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
