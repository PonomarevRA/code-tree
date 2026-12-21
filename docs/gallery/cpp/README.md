[Все примеры](../README.ru.md) · [English](README.en.md)

# C++ · метод временного объекта

У временного объекта `Scanner{}` известен тип. Вызов из `run` связан с `Scanner.read`. Для произвольной фабрики с неизвестным возвращаемым типом такой вывод не гарантирован.

[scan.cpp](src/scan.cpp)

~~~cpp
struct Scanner {
    int read() { return 1; }
};

int run() {
    return Scanner{}.read();
}
~~~

## Граф

~~~mermaid
flowchart LR
    n0["Scanner<br/>struct<br/>scan.cpp · L1"]
    n1["Scanner.read(0)<br/>method<br/>scan.cpp · L2"]
    n2["run<br/>function<br/>scan.cpp · L5"]
    n2 -->|"calls"| n1
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `run` | `calls` | `Scanner.read(0)` | [scan.cpp:6:22](src/scan.cpp#L6) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/cpp/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
