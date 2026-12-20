# Contributing · Как помочь

## Report an incorrect edge

1. Reduce the input to a small synthetic example. Include the Code Tree version, platform, analysis flags and command.
2. State the expected source declaration, call location and target declaration. For ambiguous calls, explain when the analyzer should abstain.
3. For an update bug, show the initial file, edit and difference from a fresh build. Include only the relevant redacted rows.
4. Put regression tests in `qa`. Run `make test` and, for plugin changes, `make test-languages test-sdk`. Run `make check-gallery` after changing an example.

Use only code you can share. Do not submit customer data, credentials, personal paths, proprietary source, entire snapshots, or private repository URLs. Plugins run native code. Review them before loading.

## Как сообщить об ошибке

1. Оставьте небольшой синтетический пример, версию Code Tree, платформу, флаги и команду запуска.
2. Укажите вызывающее объявление, место вызова и ожидаемую цель. Для неоднозначного случая объясните, когда связь следует пропустить.
3. Для ошибки обновления покажите исходный файл, правку и отличие от чистой сборки. Приложите только проверенные строки результата.
4. Добавьте регрессионную проверку в `qa`. Запустите `make test`, для плагинов также `make test-languages test-sdk`. Для примеров используйте `make check-gallery`.

Не присылайте данные клиентов, ключи, личные пути, закрытые исходники, целые снимки или адреса приватных репозиториев. Плагины исполняют нативный код. Проверяйте их перед подключением.
