[Все примеры](../README.ru.md) · [English](README.en.md)

# Python · два вызова через псевдоним

Имя `clean` импортировано из `helpers.py` как псевдоним `normalize`. Оба места вызова находятся на одной строке. Второе сработает только при ложном значении первого результата. Метод `strip` остаётся без цели в этом наборе файлов.

[app.py](src/app.py)

~~~python
from helpers import normalize as clean


def title(value):
    return clean(value) or clean("draft")
~~~

[helpers.py](src/helpers.py)

~~~python
def normalize(value):
    return value.strip()
~~~

## Граф

~~~mermaid
flowchart LR
    n0["title<br/>function<br/>app.py · L4"]
    n2["normalize<br/>function<br/>helpers.py · L1"]
    n0 -->|"calls ×2"| n2
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `title` | `calls` | `normalize` | [app.py:5:12](src/app.py#L5) |
| `title` | `calls` | `normalize` | [app.py:5:28](src/app.py#L5) |

Обращение `strip` в `helpers.py:2:18` осталось без цели в этом графе (`unresolved`).

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/python/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
