[Все примеры](../README.ru.md) · [English](README.en.md)

# Java · чтение и запись поля

В присваивании поле `value` встречается слева и справа. Поэтому от метода к полю идут связи и записи, и чтения. Второе чтение возникает в `return`.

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

## Граф

~~~mermaid
flowchart LR
    n0["Counter.increment(0)<br/>method<br/>Counter.java · L4"]
    n1["Counter<br/>class<br/>Counter.java · L1"]
    n2["value<br/>field<br/>Counter.java · L2"]
    n0 -->|"writes_field"| n2
    n0 -->|"reads_field ×2"| n2
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `Counter.increment(0)` | `writes_field` | `value` | [Counter.java:5:9](src/Counter.java#L5) |
| `Counter.increment(0)` | `reads_field` | `value` | [Counter.java:5:17](src/Counter.java#L5) |
| `Counter.increment(0)` | `reads_field` | `value` | [Counter.java:6:16](src/Counter.java#L6) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/java/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
