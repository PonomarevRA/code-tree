[Все примеры](../README.ru.md) · [English](README.en.md)

# Python · вызов при загрузке модуля

После импорта строка `configure()` исполняется при загрузке модуля. С `--semantic` граф связывает `app.py` с `configure` и отдельно сохраняет вызов из `start`. Оба ребра указывают на объявление в `settings.py`.

[app.py](src/app.py)

~~~python
from settings import configure

configure()


def start():
    return configure()
~~~

[settings.py](src/settings.py)

~~~python
def configure():
    return {"mode": "daily"}
~~~

## Граф

~~~mermaid
flowchart LR
    n0["start<br/>function<br/>app.py · L6"]
    n1["app.py<br/>module<br/>app.py · L1"]
    n2["configure<br/>function<br/>settings.py · L1"]
    n0 -->|"calls"| n2
    n1 -->|"calls"| n2
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `start` | `calls` | `configure` | [app.py:7:12](src/app.py#L7) |
| `app.py` | `calls` | `configure` | [app.py:3:1](src/app.py#L3) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/python-startup/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
