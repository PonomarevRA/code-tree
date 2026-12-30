# Code Tree

[Скачать 0.1.5](https://github.com/PonomarevRA/code-tree/releases/tag/v0.1.5) · CTI021 · C ABI 1. Перед обновлением старых индексов пересоберите их из исходников. [Переход на новую версию](docs/first-release.md).

**Code Tree строит локальный граф вызовов и зависимостей по исходному коду.** Через CLI на C++20 и C API можно найти вызывающий код, проследить путь и увидеть, какие символы затрагивает изменение. Нативный анализ читает каталог или поток файлов без модели, сервера базы данных и запуска сборки проекта.

[English](README.md) · [Первый запуск](#первый-запуск) · [Режимы](#выбор-режима) · [Поддержка языков](#поддержка-языков) · [Примеры графов](docs/gallery/README.ru.md) · [Atlas и MCP](#code-atlas-и-mcp) · [C API](include/code_tree.h) · [Цитирование](CITATION.cff) · [MIT](LICENSE)

Для проверки пропусков вызовите `code-tree input-summary SNAPSHOT`. В `search` и `path` задайте `--max-bytes` и `--max-sites`, затем передайте полученный `nextCursor` в `--cursor`.

## Какая перегрузка вызывается?

В [примере C#](examples/Calls.cs) два метода называются `Put`. Граф показывает, какую перегрузку выбрал анализатор и на какой строке произошёл вызов.

```mermaid
flowchart LR
    A["Run()"] -->|"строка 7"| B["Save()"]
    B -->|"строка 6"| C["Put(string)"]
    D["Put(int)"]
```

## Первый запуск

Нужны GNU Make и компилятор C++20 на 64-битной POSIX-системе с little-endian. Релиз 0.1.0 проверялся на macOS arm64. Выполните команды из свежей копии репозитория.

```sh
git clone https://github.com/PonomarevRA/code-tree.git
cd code-tree
make -j4
ct=out/native/code-tree
demo="$(mktemp -d "${TMPDIR:-/tmp}/code-tree-demo.XXXXXX")"
"$ct" build examples "$demo/snapshot" --semantic --incremental --segmented
"$ct" verify "$demo/snapshot"
"$ct" callers "$demo/snapshot" Calls.cs:5:23
"$ct" path "$demo/snapshot" Calls.cs:7:23 Calls.cs:5:23
```

В примере **10 узлов, 4 ребра и 1 неразрешённая ссылка**. Команда `callers` показывает вызов `Put(string)` из `Save()` на строке 6. Команда `path` показывает путь `Run() → Save() → Put(string)`. У двух вызовов Python на одной строке разные координаты. Неразрешённая ссылка ведёт к `strip`, объявление которой находится за пределами примера.

## Выбор режима

| Что у вас есть и что нужно сделать | С чего начать |
| --- | --- |
| Исходники на диске и повторное использование графа | `build` создаёт снимок. `--semantic` добавляет семантические связи, а `--incremental` готовит снимок к обновлениям. |
| Файлы поступают из другого инструмента | [`stream` и `update`](docs/wiki/Streaming-RU.md) принимают файлы и изменения в потоке. Архив может хранить граф и индекс в одном файле. |
| Нужны синтаксические деревья в локальной сессии | [Подключаемые наборы Tree-sitter](docs/wiki/Analyzers-RU.md) добавляют синтаксические факты. Там же описаны кэш деревьев и ABI грамматик. |
| Нужно встроить ядро в приложение | Используйте [C API](include/code_tree.h) и [примеры SDK](docs/wiki/Analyzers-RU.md). |

### Как проследить значение в C#

В [примере HTTP](qa/trace_http/) выберите проверку на `null` в контроллере. Проследите путь к полю входного запроса через вызов сервиса и LINQ.

```sh
out/native/code-tree build qa/trace_http out/trace-demo --incremental --semantic --segmented
out/native/code-tree trace out/trace-demo --source qa/trace_http --at Controller.cs:6:17
```

Ищите `Items[].Num` в поле `projection`. Статус `partial` отмечает пробелы в цепочке. [Как читать результат и использовать C API](docs/trace.md).

## Поддержка языков

Примеры для таблицы проверялись на Code Tree **0.1.0 / CTI019**. В строках перечислены примеры фактов нативного CLI. Для дополнительного связывания и предметных связей используйте `--semantic`. В колонке Tree-sitter указаны необязательные наборы для `code-tree-local-lite`. Прочерк означает, что в комплекте нет набора для этой строки.

| Язык или формат | Факты нативного анализатора | Набор Tree-sitter | Пример | Проверка |
| --- | --- | --- | --- | --- |
| C# | Перегрузки, интерфейсы, наследование, кандидаты диспетчеризации и факты xUnit. Метод `trace` связывает поля, конструкторы, LINQ, `await` и проверки. | `dotnet` | [Две перегрузки](docs/gallery/csharp-overloads/README.md) | [тест](qa/csharp_dispatch.py) · [trace](qa/trace.py) |
| TypeScript, JavaScript | Импорты, вызовы и разрешение членов. TypeScript также выделяет наследование и кандидатов диспетчеризации. | `web` | [Вызов через интерфейс](docs/gallery/typescript/README.md) | [тест](qa/ts.py) |
| C, C++ | Связи с заголовками, вызовы и отдельные контексты макросов. В C++ также доступны иерархии и кандидаты виртуальных вызовов. | `systems` | [Подключение заголовка](docs/gallery/c/README.md) · [Временный объект](docs/gallery/cpp/README.md) | [тест](qa/cpp_dispatch.py) |
| Java | Методы, импорты, иерархии, выборочные вызовы и тесты JUnit. | `java` | [Чтение и запись поля](docs/gallery/java/README.md) | [тест](qa/java.py) |
| Go | Объявления, пакеты, импорты и вызовы методов получателя. | — | [Граф с расширением Go](docs/gallery/go/README.md) | [тест](qa/brace_v1.py) |
| Python | Объявления, импорты, вызовы из функций и тела модуля в семантическом режиме. Тесты и фикстуры pytest. | `python` | [Псевдоним импорта](docs/gallery/python/README.md) · [Вызов из модуля](docs/gallery/python-startup/README.md) | [тест](qa/frameworks.py) |
| Rust, Kotlin, Swift | Объявления и выборочные вызовы. Отдельный режим структуры выделяет обобщения, циклы и лямбды. | — | [Прямой вызов Rust](docs/gallery/rust/README.md) | [тест](qa/structure.py) |
| Lua, Luau | Функции, ссылки на модули с буквальным именем и выборочные вызовы. | — | [Вызов модуля Roblox](docs/gallery/luau/README.md) | [тест](qa/luau.py) |
| Objective-C, Objective-C++, Metal | Селекторы, протоколы и наследование Objective-C. Функции и вызовы Metal. | `apple` | [Примеры Objective-C и Metal](qa/formats.py) | [тест](qa/formats.py) |
| Racket, Scheme, Common Lisp, Clojure, Erlang | Объявления и выборочные вызовы. Обработчики Lisp выделяют отдельные лексические области и связи модулей. | — | [Модули и области видимости Lisp](qa/lisp.py) | [тест](qa/lisp.py) |
| 1С BSL, OneScript, SAP ABAP | Процедуры и выборочные цели вызовов. BSL связывает поддерживаемые вложенные запросы 1С. | — | [Вызов функции BSL](docs/gallery/bsl/README.md) | [тест](qa/business.py) |
| SQL, запросы 1С, GraphQL | Чтение и запись известных SQL-объектов, источники запросов 1С и ссылки в схеме GraphQL. | — | [Чтение и запись таблиц](docs/gallery/sql/README.md) · [SQL в строке](docs/gallery/embedded-sql/README.md) | [тест](qa/domain_rounds.py) |
| XSLT, XPath, XQuery, JSONPath, регулярные выражения | Выборочные конструкции запросов и шаблонов. Тесты показывают, какие строковые литералы распознаются в основных языках. | — | [Обратная ссылка Regex](docs/gallery/regex/README.md) | [тест](qa/query_literals.py) |
| YAML, TOML, Markdown, Helm | Ключи, таблицы, заголовки, ссылки и выборочные связи шаблонов. | `documents` | [Примеры конфигураций и документов](qa/formats.py) | [тест](qa/formats.py) |
| Liquid, Jinja, Twig, Mustache, Handlebars | Включения, наследование или вызовы макросов в зависимости от шаблонизатора. | — | [Примеры шаблонов и включений](qa/template_ir.py) | [тест](qa/template_ir.py) |
| CMake, MSBuild, Gradle, tsconfig, Apache Ant | Статические списки файлов, цели, ссылки между проектами и выборочные объявления зависимостей. | — | [Примеры целей сборки](qa/projects.cpp) | [тест](qa/projects.cpp) |
| Arduino, PlatformIO, Device Tree, ESP-IDF, STM32CubeMX | Скетчи, конфигурации проектов и плат, включения и выборочные назначения оборудования. | — | [Платы и назначения GPIO](qa/boards.py) | [тест](qa/boards.py) |
| Verilog, SystemVerilog, VHDL, KiCad, OpenSCAD, STEP, Blender | Модули и порты HDL, соединения платы и выборочные ссылки в моделях. | — | [Примеры HDL, KiCad и CAD](qa/design.py) | [тест](qa/design.py) |
| Solidity, Vyper, Move, Cairo, Tact, FunC и EVM | Ограниченный набор фактов по исходникам, ABI и байткоду EVM. Для Solidity поддерживается AST solc. | — | [Состояние и событие Solidity](docs/gallery/solidity/README.md) | [тест](qa/contract_matrix.py) |
| Lean, Agda, Idris | Объявления, импорты и ссылки в доказательствах. | — | [Сценарии Lean](qa/lean_imports.py) | [тест](qa/proof_languages.py) |
| MLIR, CoreCLR JIT | Блоки, прямые вызовы и переходы в текстовом представлении. | — | [Пример MLIR](qa/compiler_inputs/Walk.mlir) | [MLIR](qa/mlir.py) · [JIT](qa/jit.py) |
| Ассемблер, CIL, LLVM IR, текстовый WebAssembly | Метки, локальные переходы или прямые вызовы в зависимости от формата. | — | [Вызовы и переходы в IR](qa/template_ir.py) | [тест](qa/template_ir.py) · [LLVM IR](qa/llvm_ir.py) · [ASM](qa/assembly.py) |
| LaTeX, BibTeX, Typst, AsciiDoc, reStructuredText, Org | Структура документов, ссылки, включения и цитаты в зависимости от формата. | — | [Документы и цитаты](qa/tech_docs.py) | [тест](qa/tech_docs.py) |
| ANTLR, Bison/Yacc, Flex/Lex, PEG, Lark, EBNF, Rattle, AnTT | Правила грамматик, ссылки на символы, объявления или зависимости модулей доказательств. | — | [Ссылки в грамматиках](qa/grammar_formats.py) | [тест](qa/grammar_formats.py) |

[Все 99 маршрутов анализа с тестовыми примерами](docs/language-support.md), включая Bash, PowerShell, Ruby, PHP, Scala, Dart и остальные форматы. Для неизвестных расширений используйте `--infer` или зарегистрируйте свой парсер. Результаты зависят от переданных файлов и контекста сборки.

## Что показывает граф

[Примеры запросов](docs/wiki/Queries-RU.md) показывают, как использовать связи графа. [Методика оценки](docs/wiki/Evaluation-RU.md) объясняет, как воспроизвести результат и сослаться на него.

Распознавание SQL, GraphQL и других поддерживаемых фрагментов доступно как отдельная команда.

```sh
printf '%s' 'SELECT id FROM products WHERE id = 42' | out/native/code-tree detect-language
"$ct" export "$demo/snapshot" > "$demo/graph.json"
```

В `stats` видны неразрешённые ссылки и ошибки обработчиков. `verify` проверяет целостность снимка. При неполных исходниках, неполном контексте сборки и динамической диспетчеризации фактическая цель может отличаться. Для [сообщения об ошибке графа](CONTRIBUTING.md#как-сообщить-об-ошибке-графа) приложите синтетический пример с ожидаемым источником, координатой вызова и целью. Граф может содержать пути, идентификаторы и опциональные комментарии.

Для вызовов из тела Python-модуля используйте `--semantic`. Перед обновлением семантического снимка Python, собранного до добавления таких связей, пересоберите его из исходников. Старый граф по-прежнему доступен для запросов.

## Code Atlas и MCP

[Code Atlas](https://github.com/PonomarevRA/code-atlas) использует Code Tree по умолчанию в standalone-сборках для macOS и Linux. Atlas читает нативный граф через C API и обновляет карты с помощью потоковой передачи исходников и инкрементальной индексации. Опубликованные карты доступны в настольном приложении и браузере.

Подключите агента по [инструкции Atlas MCP](https://github.com/PonomarevRA/code-atlas/blob/main/docs/install.ru.md). Через Atlas доступны `list_projects`, `search_nodes`, `describe_node` и `get_neighbors` для опубликованных карт и `ensure_checkout_map` для временного анализа рабочей копии при подключении без привязки к проекту. [Пример с Python](https://github.com/PonomarevRA/code-atlas#пример--найти-вызов-python-через-mcp) показывает, как проверить связь Code Tree через MCP-клиент.

## Сборка и проверка

```sh
make test              # тестам нужны Python 3.10+ и компилятор C11
make api test-api      # динамическая библиотека и проверка ABI
make sdk test-sdk      # переносимый SDK и примеры на C
```

Базовая сборка работает без сети. Для локального режима команда `make local-deps` загружает [закреплённые версии Tree-sitter](local/sources.lock). Затем выполните `make local local-lite grammar-packs test-packs`. Подробнее об [источниках и лицензиях](THIRD_PARTY.md).

## Как сослаться на проект

PonomarevRA (2026). *Code Tree: Incremental code graphs for multilingual static analysis* (0.1.5) [Программное обеспечение]. [GitHub](https://github.com/PonomarevRA/code-tree).

Используйте [CITATION.cff](CITATION.cff) или [BibTeX](docs/wiki/Evaluation-RU.md#bibtex). Укажите коммит и параметры анализа. Особенно полезны [небольшие воспроизводимые примеры](CONTRIBUTING.md) пропущенных и ошибочных связей.
