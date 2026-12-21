# Code Tree

**Постройте граф вызовов и проверьте, какие участки кода затронет изменение.** Code Tree — ядро статического анализа на C++20 с CLI и C API. Оно читает каталог или поток файлов и сохраняет граф локально. Базовая сборка работает без сервера БД, языковой модели и службы компиляции.

[English](README.md) · [Вики](docs/wiki/Home-RU.md) · [Поддержка языков](#поддержка-языков) · [Примеры графов](docs/gallery/README.md) · [C API](include/code_tree.h) · [Цитирование](CITATION.cff) · [MIT](LICENSE)

## Какая перегрузка вызывается?

В [примере C#](examples/Calls.cs) два метода называются `Put`. Граф показывает, какую перегрузку выбрал анализатор и на какой строке произошёл вызов.

```mermaid
flowchart LR
    A["Run()"] -->|"строка 7"| B["Save()"]
    B -->|"строка 6"| C["Put(string)"]
    D["Put(int)"]
```

## Первый запуск

Понадобятся GNU Make и компилятор C++20 для 64-битной POSIX-системы с порядком байтов little-endian. Версию 0.1.0 проверили на macOS arm64. Команды выполняются в новой копии проекта.

```sh
git clone https://github.com/PonomarevRA/code-tree.git
cd code-tree
make -j4
ct=out/native/code-tree
"$ct" build examples out/demo --semantic --incremental --segmented
"$ct" verify out/demo
"$ct" callers out/demo Calls.cs:6:23
"$ct" path out/demo Calls.cs:7:23 Calls.cs:5:23
```

Ожидаемый результат на трёх файлах — **10 узлов, 4 связи и 1 неразрешённое обращение**. Два вызова Python на одной строке учитываются отдельно. Объявления `strip` среди примеров нет. Для следующей сборки укажите новый путь.

## Поддержка языков

Таблица относится к Code Tree **0.1.0 / CTI014**. В строках перечислены примеры фактов нативного CLI. Для дополнительного связывания и предметных связей используйте `--semantic`. В колонке Tree-sitter указаны необязательные наборы для `code-tree-local-lite`. Прочерк означает, что в комплекте нет набора для этой строки.

| Язык или формат | Факты нативного анализатора | Набор Tree-sitter | Проверка |
| --- | --- | --- | --- |
| C# | Перегрузки, интерфейсы, наследование, кандидаты диспетчеризации и факты xUnit. | `dotnet` | [тест](qa/csharp_dispatch.py) |
| TypeScript, JavaScript | Импорты, вызовы и разрешение членов. TypeScript также выделяет наследование и кандидатов диспетчеризации. | `web` | [тест](qa/ts.py) |
| C, C++ | Связи с заголовками, вызовы и отдельные контексты макросов. В C++ также доступны иерархии и кандидаты виртуальных вызовов. | `systems` | [тест](qa/cpp_dispatch.py) |
| Java | Методы, импорты, иерархии, выборочные вызовы и тесты JUnit. | `java` | [тест](qa/java.py) |
| Go | Объявления, пакеты, импорты и вызовы методов получателя. | — | [тест](qa/brace_v1.py) |
| Python | Объявления, вызовы, импорты, а также статически распознанные тесты и фикстуры pytest. | `python` | [тест](qa/frameworks.py) |
| Rust, Kotlin, Swift | Объявления и выборочные вызовы. Отдельный режим структуры выделяет обобщения, циклы и лямбды. | — | [тест](qa/structure.py) |
| Lua, Luau | Функции, ссылки на модули с буквальным именем и выборочные вызовы. | — | [тест](qa/luau.py) |
| Objective-C, Objective-C++, Metal | Селекторы, протоколы и наследование Objective-C. Функции и вызовы Metal. | `apple` | [тест](qa/formats.py) |
| Racket, Scheme, Common Lisp, Clojure, Erlang | Объявления и выборочные вызовы. Обработчики Lisp выделяют отдельные лексические области и связи модулей. | — | [тест](qa/lisp.py) |
| 1С BSL, OneScript, SAP ABAP | Процедуры и выборочные цели вызовов. BSL связывает поддерживаемые вложенные запросы 1С. | — | [тест](qa/business.py) |
| SQL, запросы 1С, GraphQL | Чтение и запись известных SQL-объектов, источники запросов 1С и ссылки в схеме GraphQL. | — | [тест](qa/domain_rounds.py) |
| XSLT, XPath, XQuery, JSONPath, регулярные выражения | Выборочные конструкции запросов и шаблонов. Тесты показывают, какие строковые литералы распознаются в основных языках. | — | [тест](qa/query_literals.py) |
| YAML, TOML, Markdown, Helm | Ключи, таблицы, заголовки, ссылки и выборочные связи шаблонов. | `documents` | [тест](qa/formats.py) |
| Liquid, Jinja, Twig, Mustache, Handlebars | Включения, наследование или вызовы макросов в зависимости от шаблонизатора. | — | [тест](qa/template_ir.py) |
| CMake, MSBuild, Gradle, tsconfig, Apache Ant | Статические списки файлов, цели, ссылки между проектами и выборочные объявления зависимостей. | — | [тест](qa/projects.cpp) |
| Arduino, PlatformIO, Device Tree, ESP-IDF, STM32CubeMX | Скетчи, конфигурации проектов и плат, включения и выборочные назначения оборудования. | — | [тест](qa/boards.py) |
| Verilog, SystemVerilog, VHDL, KiCad, OpenSCAD, STEP, Blender | Модули и порты HDL, соединения платы и выборочные ссылки в моделях. | — | [тест](qa/design.py) |
| Solidity, Vyper, Move, Cairo, Tact, FunC и EVM | Ограниченный набор фактов по исходникам, ABI и байткоду EVM. Для Solidity поддерживается AST solc. | — | [тест](qa/contract_matrix.py) |
| Ассемблер, CIL, LLVM IR, текстовый WebAssembly | Метки, локальные переходы или прямые вызовы в зависимости от формата. | — | [тест](qa/template_ir.py) |
| LaTeX, BibTeX, Typst, AsciiDoc, reStructuredText, Org | Структура документов, ссылки, включения и цитаты в зависимости от формата. | — | [тест](qa/tech_docs.py) |
| ANTLR, Bison/Yacc, Flex/Lex, PEG, Lark, EBNF, Rattle, AnTT | Правила грамматик, ссылки на символы, объявления или зависимости модулей доказательств. | — | [тест](qa/grammar_formats.py) |

[Все 94 маршрута анализа с тестовыми примерами](docs/language-support.md), включая Bash, PowerShell, Ruby, PHP, Scala, Dart и остальные форматы. Для неизвестных расширений используйте `--infer` или зарегистрируйте свой парсер. Результаты зависят от переданных файлов и контекста сборки.

## Сценарии работы

| Задача | Руководство |
|---|---|
| Найти вызывающий код и оценить последствия изменения | [Запросы и влияние изменений](docs/wiki/Queries-RU.md) |
| Обновлять граф без хранения копии исходников | [Поток и архивы](docs/wiki/Streaming-RU.md) |
| Подключить свой анализатор или Tree-sitter | [Анализаторы и SDK](docs/wiki/Analyzers-RU.md) |
| Повторить проверку или сослаться на проект | [Оценка и цитирование](docs/wiki/Evaluation-RU.md) |

Распознавание SQL, GraphQL и других поддерживаемых фрагментов доступно как отдельная команда.

```sh
printf '%s' 'SELECT id FROM products WHERE id = 42' | out/native/code-tree detect-language
out/native/code-tree export out/demo > out/demo.json
```

Цель вызова может быть предположением. При динамической диспетчеризации и неполном контексте проверьте результат по исходникам. В граф могут попасть имена, пути и документация. Проверяйте снимки перед публикацией.

## Сборка и проверка

```sh
make test              # тестам нужны Python 3.10+ и компилятор C11
make api test-api      # динамическая библиотека и проверка ABI
make sdk test-sdk      # переносимый SDK и примеры на C
```

Базовая сборка работает без сети. Для локального режима команда `make local-deps` загружает [закреплённые версии Tree-sitter](local/sources.lock). Затем выполните `make local local-lite grammar-packs test-packs`. Подробнее об [источниках и лицензиях](THIRD_PARTY.md).

## Как сослаться на проект

PonomarevRA (2026). *Code Tree: Incremental code graphs for multilingual static analysis* (0.1.0) [Программное обеспечение]. [GitHub](https://github.com/PonomarevRA/code-tree).

Используйте [CITATION.cff](CITATION.cff) или [BibTeX](docs/wiki/Evaluation-RU.md#bibtex). Укажите коммит и параметры анализа. Особенно полезны [небольшие воспроизводимые примеры](CONTRIBUTING.md) пропущенных и ошибочных связей.
