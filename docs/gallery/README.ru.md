[English](README.md)

# Галерея графов Code Tree

В каждом примере есть исходник, диаграмма Mermaid, координаты связей, полный JSON и команды для повторения. Начните с [двух перегрузок C#](csharp-overloads/README.md) или [вызова при загрузке Python-модуля](python-startup/README.md).

| Язык и сценарий | Фрагмент исходника | Что искать в графе |
|---|---|---|
| [Python](python/README.md) | `clean(value) or clean("draft")` | Два ребра `calls` от `title` к импортированной `normalize` с разными столбцами. |
| [Python · загрузка модуля](python-startup/README.md) | `configure()` | И `app.py`, и `start` вызывают `configure` из `settings.py`. |
| [C# · перегрузки](csharp-overloads/README.md) | `Format("daily") + Format(42)` | `Run` вызывает `Format(string)` и `Format(int)` в разных позициях. |
| [C# · структура управления](csharp/README.md) | `foreach` containing `if` | Цепочка `Total → foreach → if` из рёбер `contains`. |
| [TypeScript](typescript/README.md) | `channel.send(message)` | `calls` ведёт к `Channel.send`, `dispatches_to` отмечает `Email.send` как кандидата. |
| [Java](java/README.md) | `value = value + 1` | У `increment` есть рёбра `reads_field` и `writes_field` к `value`. |
| [C](c/README.md) | `#include "prices.h"` | `main.c` подключает `prices.h`, а `quote` вызывает `gross`. |
| [C++](cpp/README.md) | `Scanner{}.read()` | `run` вызывает `Scanner.read` на временном объекте известного типа. |
| [Go · расширение](go/README.md) | `parseName` with `go_rules` | Штатный вызов `token` остаётся в графе. Расширение добавляет отдельное ребро к `Name`. |
| [Rust](rust/README.md) | `double(value)` | `total` вызывает локальную функцию `double`. |
| [Luau и Lua](luau/README.md) | `require(script.Parent.Numbers)` | `total` из Luau вызывает `Numbers.double` в соседнем Lua-файле. |
| [1С, BSL](bsl/README.md) | `Стоимость(Цена, 2)` | Экспортная функция `Итого` вызывает локальную `Стоимость`. |
| [SQL](sql/README.md) | `INSERT INTO totals … FROM orders` | Запрос читает `orders` и записывает результат в `totals`. |
| [SQL внутри Python](embedded-sql/README.md) | `db.execute("SELECT sku FROM catalog")` | `catalog.py` содержит SQL-фрагмент с узлом `SELECT` и узлом таблицы `catalog`. |
| [Regex внутри Python](regex/README.md) | `(?P<tag>[A-Z]+)-(?P=tag)` | Ребро `references` связывает обратную ссылку с именованной группой. |
| [Solidity](solidity/README.md) | `emit Changed(count)` | `tick` читает и изменяет `count` и публикует событие `Changed`. |
| [Свой язык · Steps](steps/README.md) | `build` calls `compile` and `publish` | Расширение связывает оба вызова задач с объявлениями в другом файле. |

## Как читать связи

`calls` показывает цель статического вызова, `dispatches_to` — возможную реализацию, а `contains` — вложенность. Стрелка идёт от источника к цели. Метка `×2` объединяет рёбра на схеме. В таблице и JSON у каждого ребра остаётся своя координата. Схема скрывает изолированные узлы `module`.

В `links[]` сопоставьте `source` и `target` с `nodes[].id` того же снимка. У ребра `line` и `column` указывают место обращения, у узла — место объявления. Нумерация начинается с единицы, столбец измеряется в единицах UTF-16. Неизвестная цель записывается в `unresolved` исходной вершины.

## Проверка и пополнение

Запустите `make check-gallery` из корня проекта. Для нового примера добавьте каталог `docs/gallery/<имя>/src`, описания EN и RU в [cases.json](cases.json) и строку в обе таблицы. Задайте `flags` для дополнительных параметров. При `compare: true` сохраняются встроенный граф и граф с доверенным расширением `plugin` из `LANGUAGE_EXAMPLES` в `api.mk`.

~~~sh
make update-gallery
git diff -- docs/gallery
make check-gallery
~~~

[Сценарии расширений](../extension-tutorial.md) · [Контракт C API](../language-plugins.md)
