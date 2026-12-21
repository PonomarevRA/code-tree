[Все примеры](../README.ru.md) · [English](README.en.md)

# 1С · вызов функции в модуле

Внешняя точка входа `Итого` вызывает локальную функцию `Стоимость`. Обе функции определены в одном модуле. В примере сохранены кириллические имена и координаты исходника.

[Заказы.bsl](src/Заказы.bsl)

~~~bsl
Функция Стоимость(Цена, Количество)
    Возврат Цена * Количество;
КонецФункции

Функция Итого(Цена) Экспорт
    Возврат Стоимость(Цена, 2);
КонецФункции
~~~

## Граф

~~~mermaid
flowchart LR
    n0["Стоимость<br/>function<br/>Заказы.bsl · L1"]
    n1["Итого<br/>function<br/>Заказы.bsl · L5"]
    n1 -->|"calls"| n0
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `Итого` | `calls` | `Стоимость` | [Заказы.bsl:6:13](src/Заказы.bsl#L6) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/bsl/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
