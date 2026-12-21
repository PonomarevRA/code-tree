[Все примеры](../README.ru.md) · [English](README.en.md)

# Rust · прямой вызов

Публичная функция `total` вызывает локальную `double`. Отсюда удобно начать проверку команд `callers` и `callees`. Для запроса берите поле `id` из текущего снимка.

[lib.rs](src/lib.rs)

~~~rust
fn double(value: i32) -> i32 {
    value * 2
}

pub fn total(value: i32) -> i32 {
    double(value)
}
~~~

## Граф

~~~mermaid
flowchart LR
    n0["double<br/>function<br/>lib.rs · L1"]
    n1["total<br/>function<br/>lib.rs · L5"]
    n1 -->|"calls"| n0
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `total` | `calls` | `double` | [lib.rs:6:5](src/lib.rs#L6) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/rust/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
