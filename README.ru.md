# Code Tree

**Постройте граф вызовов и проверьте, какие участки кода затронет изменение.** Code Tree — ядро статического анализа на C++20 с CLI и C API. Оно читает каталог или поток файлов и сохраняет граф локально. Базовая сборка работает без сервера БД, языковой модели и службы компиляции.

[English](README.md) · [Вики](docs/wiki/Home-RU.md) · [Примеры графов](docs/gallery/README.md) · [C API](include/code_tree.h) · [Цитирование](CITATION.cff) · [MIT](LICENSE)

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

## Сценарии работы

| Задача | Руководство |
|---|---|
| Найти вызывающий код и оценить последствия изменения | [Запросы и влияние изменений](docs/wiki/Queries-RU.md) |
| Обновлять граф без хранения копии исходников | [Поток и архивы](docs/wiki/Streaming-RU.md) |
| Подключить свой анализатор или Tree-sitter | [Анализаторы и SDK](docs/wiki/Analyzers-RU.md) |
| Повторить проверку или сослаться на проект | [Оценка и цитирование](docs/wiki/Evaluation-RU.md) |

В тестовой матрице **94 обработчика** исходников, конфигураций, документов, шаблонов и описаний оборудования. Глубина анализа зависит от формата. Есть подключаемые грамматики Tree-sitter, вывод структуры для неизвестных расширений через `--infer` и распознавание вложенных языков в строках.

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
