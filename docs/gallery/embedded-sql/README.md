[Все примеры](../README.ru.md) · [English](README.en.md)

# SQL внутри Python · запрос в строке

Статическая строка `SELECT` становится вложенным SQL-фрагментом. Граф показывает таблицу `catalog` и связывает запрос с кодом Python. В примере анализатор читает только текст.

[catalog.py](src/catalog.py)

~~~python
def load_catalog(db):
    return db.execute("SELECT sku FROM catalog")
~~~

## Граф

~~~mermaid
flowchart LR
    n0["load_catalog<br/>function<br/>catalog.py · L1"]
    n1["sql<br/>embedded:sql<br/>catalog.py · L2"]
    n2["SELECT<br/>embedded:sql:statement<br/>catalog.py · L2"]
    n3["catalog<br/>embedded:sql:table<br/>catalog.py · L2"]
    n4["catalog.py<br/>module<br/>catalog.py · L1"]
    n1 -->|"contains"| n2
    n1 -->|"contains"| n3
    n4 -->|"contains"| n1
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `sql` | `contains` | `SELECT` | [catalog.py:2:24](src/catalog.py#L2) |
| `sql` | `contains` | `catalog` | [catalog.py:2:40](src/catalog.py#L2) |
| `catalog.py` | `contains` | `sql` | [catalog.py:2:23](src/catalog.py#L2) |

Обращение `execute` в `catalog.py:2:15` осталось без цели в этом графе (`unresolved`).

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/embedded-sql/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
