[Все примеры](../README.ru.md) · [English](README.en.md)

# SQL · источник и получатель данных

Узел `INSERT` читает таблицу `orders` и записывает результат в `totals`. Обе стрелки направлены от запроса к таблицам. Встроенная агрегатная функция `SUM` не имеет объявления в проекте.

[report.sql](src/report.sql)

~~~sql
CREATE TABLE orders (id INTEGER, amount INTEGER);
CREATE TABLE totals (amount INTEGER);

INSERT INTO totals (amount)
SELECT SUM(amount) FROM orders;
~~~

## Граф

~~~mermaid
flowchart LR
    n0["orders<br/>table<br/>report.sql · L1"]
    n1["totals<br/>table<br/>report.sql · L2"]
    n2["INSERT<br/>query<br/>report.sql · L4"]
    n2 -->|"writes"| n1
    n2 -->|"reads"| n0
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `INSERT` | `writes` | `totals` | [report.sql:4:13](src/report.sql#L4) |
| `INSERT` | `reads` | `orders` | [report.sql:5:25](src/report.sql#L5) |

Обращение `SUM` в `report.sql:5:8` осталось без цели в этом графе (`unresolved`).

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/sql/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
