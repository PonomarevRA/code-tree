# Inputs and third-party software · Сторонние компоненты

## English

The core CLI builds from C++ source in this repository. Tree-sitter is optional. The [lockfile](local/sources.lock) identifies the runtime and grammar repositories, versions and SHA-256 digests. [The download step](local/fetch.sh) verifies each archive and collects license notices. Keep the notices with local binaries and grammar packs. The [MIT license](LICENSE) covers this project's own material.

The [compiler input manifest](reports/release/compiler-inputs.json) contains public source URLs and hashes. No compiler checkout, package cache, application dataset or real project's graph is needed for the quick start. `make analyze-compilers FETCH=1` explicitly downloads external test inputs. Their respective upstream licenses apply. The tests in `qa/solc` include generated ASTs of the adjacent miniature Solidity inputs. Gallery graphs are built from the small programs next to them. Banking and reservation fixtures contain synthetic fields.

## Русский

Базовый CLI собирается из кода C++ этого репозитория. Для опционального режима Tree-sitter [список зависимостей](local/sources.lock) фиксирует репозитории, версии и SHA-256. [Скрипт](local/fetch.sh) сверяет архивы и собирает лицензионные уведомления. При распространении локальных сборок и грамматик сохраняйте эти уведомления. Собственные материалы проекта опубликованы под [MIT](LICENSE).

[Манифест компиляторов](reports/release/compiler-inputs.json) содержит публичные адреса и контрольные суммы. Внешние файлы загружаются явно командой `make analyze-compilers FETCH=1`. Для них действуют лицензии исходных проектов. В `qa/solc` находятся AST, полученные из небольших примеров Solidity в соседних файлах. Графы галереи построены из приложенных к ним программ. В примерах банковских сообщений и бронирований используются синтетические поля.
