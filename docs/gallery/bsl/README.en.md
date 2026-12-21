[All examples](../README.md) · [Русский](README.md)

# 1C BSL · a call within a module

The exported entry point `Итого` calls the local function `Стоимость`. Both are defined in the same module. The export retains the Cyrillic names and source coordinates.

[Заказы.bsl](src/Заказы.bsl)

~~~bsl
Функция Стоимость(Цена, Количество)
    Возврат Цена * Количество;
КонецФункции

Функция Итого(Цена) Экспорт
    Возврат Стоимость(Цена, 2);
КонецФункции
~~~

## Graph

~~~mermaid
flowchart LR
    n0["Стоимость<br/>function<br/>Заказы.bsl · L1"]
    n1["Итого<br/>function<br/>Заказы.bsl · L5"]
    n1 -->|"calls"| n0
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `Итого` | `calls` | `Стоимость` | [Заказы.bsl:6:13](src/Заказы.bsl#L6) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/bsl/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
