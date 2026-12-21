[Все примеры](../README.ru.md) · [English](README.en.md)

# Python и регулярные выражения · обратная ссылка

В строке шаблона есть группа `tag` и ссылка на неё. Связь `references` указывает от ссылки к захватывающей группе. В этом экспорте регулярное выражение привязано к модулю. Вызов внешнего `search` остаётся без локальной цели.

[route.py](src/route.py)

~~~python
import re


def find_tag(text):
    return re.search(r"(?P<tag>[A-Z]+)-(?P=tag)", text)
~~~

## Граф

~~~mermaid
flowchart LR
    n0["find_tag<br/>function<br/>route.py · L4"]
    n1["Regex<br/>embedded:regex<br/>route.py · L5"]
    n2["tag<br/>embedded:regex-capture<br/>route.py · L5"]
    n3["bracket<br/>embedded:regex-character-class<br/>route.py · L5"]
    n4["+<br/>embedded:regex-quantifier<br/>route.py · L5"]
    n5["tag<br/>embedded:regex-backreference<br/>route.py · L5"]
    n6["route.py<br/>module<br/>route.py · L1"]
    n1 -->|"contains"| n2
    n1 -->|"contains"| n5
    n2 -->|"contains"| n3
    n2 -->|"contains"| n4
    n5 -->|"references"| n2
    n6 -->|"contains"| n1
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `Regex` | `contains` | `tag (capture)` | [route.py:5:24](src/route.py#L5) |
| `Regex` | `contains` | `tag (backreference)` | [route.py:5:40](src/route.py#L5) |
| `tag (capture)` | `contains` | `bracket (character-class)` | [route.py:5:32](src/route.py#L5) |
| `tag (capture)` | `contains` | `+ (quantifier)` | [route.py:5:37](src/route.py#L5) |
| `tag (backreference)` | `references` | `tag (capture)` | [route.py:5:40](src/route.py#L5) |
| `route.py` | `contains` | `Regex` | [route.py:5:22](src/route.py#L5) |

Обращение `search` в `route.py:5:15` осталось без цели в этом графе (`unresolved`).

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/regex/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
