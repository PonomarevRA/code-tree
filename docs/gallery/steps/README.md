[Все примеры](../README.ru.md) · [English](README.en.md)

# Свой язык · задачи в двух файлах

Обработчик [steps.c](../../../sdk/steps.c) объявляет задачи и передаёт ядру имена вызываемых задач. Цели находятся в другом файле. Хотя включён `--infer`, суффиксом управляет `user-steps`. [Инструкция по созданию расширения](../../extension-tutorial.md).

[jobs.steps](src/jobs.steps)

~~~text
task compile
task publish
~~~

[main.steps](src/main.steps)

~~~text
task build
  call compile
  call publish
~~~

## Граф

~~~mermaid
flowchart LR
    n0["compile<br/>task<br/>jobs.steps · L1"]
    n1["publish<br/>task<br/>jobs.steps · L2"]
    n3["build<br/>task<br/>main.steps · L1"]
    n3 -->|"calls"| n0
    n3 -->|"calls"| n1
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `build` | `calls` | `compile` | [main.steps:2:8](src/main.steps#L2) |
| `build` | `calls` | `publish` | [main.steps:3:8](src/main.steps#L3) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all language-examples
work=$(mktemp -d)
out/native/code-tree build docs/gallery/steps/src "$work/graph" --semantic --infer --plugin out/native/plugins/steps.so
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
