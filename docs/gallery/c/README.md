[Все примеры](../README.ru.md) · [English](README.en.md)

# C · подключение заголовка и вызов

На уровне файлов `main.c` подключает `prices.h`. На уровне функций `quote` вызывает `gross`. В JSON заголовок проходит через общий обработчик заголовков `native-cpp`.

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

## Граф

~~~mermaid
flowchart LR
    n0["quote<br/>function<br/>main.c · L3"]
    n1["main.c<br/>module<br/>main.c · L1"]
    n2["gross<br/>function<br/>prices.h · L1"]
    n3["prices.h<br/>module<br/>prices.h · L1"]
    n0 -->|"calls"| n2
    n1 -->|"includes"| n3
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `quote` | `calls` | `gross` | [main.c:4:12](src/main.c#L4) |
| `main.c` | `includes` | `prices.h` | [main.c:1:11](src/main.c#L1) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/c/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
