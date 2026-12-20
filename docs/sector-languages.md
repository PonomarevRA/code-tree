# Банковский код и обмен бронированиями

Четыре независимых модуля на C11 выбираются по расширению файла. Подключайте только нужные библиотеки из доверенного источника. Каждый модуль исполняется в процессе Code Tree и получает полный текст своего файла.

## Запуск

Команды выполняются из корня репозитория. Примеры содержат только синтетические данные.

```sh
make -j4 all language-examples
mkdir -p out/sector-sample
printf 'PROGRAM MAIN\nCALL POST.TXN(A,B)\n' > out/sector-sample/main.jbc
printf 'SUBROUTINE POST.TXN(X,Y)\nRETURN\n' > out/sector-sample/post.jbc
printf ':20:TEST\n:59:TEST\n' > out/sector-sample/test.mt103
printf 'SSR CTCE ZZ HK1/TEST\nOSI YY TEST\n' > out/sector-sample/test.pnr
printf "%s\n" "UIH+RESREQ:D:00A:UN+A'TVL+TEST'UIT+A+3'" > out/sector-sample/test.padis
out/native/code-tree build out/sector-sample out/sector-result --semantic --incremental \
  --plugin out/native/plugins/jbc.so --plugin out/native/plugins/mt103.so \
  --plugin out/native/plugins/pnr.so --plugin out/native/plugins/padis.so
out/native/code-tree export out/sector-result
python3 -B qa/sector_languages.py out/native/code-tree out/native/plugins
```

Эти файлы иллюстрируют распознаваемые конструкции. Они не предназначены для передачи во внешние системы. Обновления требуют того же набора модулей и ревизий. Для чтения снимка библиотеки не нужны.

## Что извлекается

### jBASE BASIC в банковских проектах

В учебной программе [Temenos для T24](https://www.temenos.com/wp-content/uploads/2019/11/tlc-online-learning-packs-brochure-2019-nov-07.pdf#page=4) есть jBASE. Для проектов с таким кодом модуль `jbc.so` читает `.jbc` и строит связи `calls` между именованными программами и подпрограммами. Синтаксис опирается на документацию jBASE по [SUBROUTINE](https://static.zumasys.com/jbase/r99/knowledgebase/manuals/3.0/30manpages/man/jbc2_SUBROUTINE.htm) и [CALL](https://static.zumasys.com/jbase/r99/knowledgebase/manuals/3.0/30manpages/man/jbc2_CALL.htm).

- Поддерживаются `PROGRAM`, `SUBROUTINE`, `SUB`, статические `CALL` с именами в кавычках и без них, в том числе после `THEN`, `ELSE` и `;`.
- Аргументы считаются по запятым верхнего уровня. Вложенные вызовы, строки и селекторы вида `REC<1,2>` обрабатываются отдельно. Поиск цели использует точное написание имени и число аргументов, без проверки типа объявления и каталога среды исполнения.
- Модуль работает в пределах физической строки, распознаёт имена с начальной латинской буквой, пропускает динамический `CALL @name` и вызовы без известного владельца. Подстановки, локальные переходы и команды конкретного банковского продукта он не вычисляет.

### Платёжные сообщения MT 103

Модуль `mt103.so` читает одно текстовое сообщение `.mt103`. Он принимает строки полей отдельно или блок 4 FIN, допускает заголовки и вложенный блок 5. Если блок 2 присутствует, проверяется тип 103. Поддерживаемые метки в начале строки, например `20`, `32A` и `59`, получают собственные вершины и отношения `user-mt103:has-field`. Повторные поля различаются по позиции. Модуль не проверяет обязательность, очередность и значения полей. Ориентиры для разбора — [пример SWIFT](https://www.swift.com/sites/default/files/documents/swift_iso20022_new_adoption_overview_2020_slides_en01.pdf#page=9) и [таблицы полей Oracle FLEXCUBE](https://docs.oracle.com/cd/E88855_01/html/MS/MS12_SWIFT_Messages.htm).

### Сведения о бронировании между перевозчиками

Модуль `pnr.so` распознаёт в `.pnr` строки `SSR <код услуги> <получатель> …` и `OSI <получатель> …`. Роль этих элементов при передаче брони другому перевозчику описана в [ICAO FAL/12-WP/74, § 2.5](https://www.icao.int/meetings/fal12/documents/fal12wp074_en.pdf#page=3). Примеры записи с пробелами приведены у [Qatar Airways](https://www.qatarairways.com/tradeportal/en-qa/bookingnticketing.html) и [Travelport](https://eportal.travelport.com/sites/GSWS/SiteCollectionDocuments/SGC/Portal/Documents/QRef/Galileo/Amadeus_Galileo.pdf#page=5).

- `user-pnr:addresses` связывает строку с категорией получателя. `YY` даёт `all`, отдельный двухсимвольный код даёт `specific`. Сам код перевозчика отсутствует в графе.
- `user-pnr:requests` связывает SSR с одним из известных кодов `CTCE`, `CTCM`, `CTCR`, `DOCS`, `DOCO`, `DOCA`, `OTHS`, `TKNE`. Для других четырёхбуквенных кодов сохраняется только адресация.
- Слитные команды терминалов, сегменты перелёта, статусы и свободный текст после адресата не анализируются. Профиль покрывает два элемента брони и не реализует весь стандарт [IATA AIRIMP](https://www.iata.org/en/publications/manuals/airline-industry-reservations-interline-message-procedures-airimp/).

### Сообщения EDIFACT о бронированиях

Модуль `padis.so` принимает в `.padis` несколько сообщений и связывает каждое с известными сегментами через `user-padis:has-segment`. Поддерживаются два разных сценария.

- Интерактивный [запрос бронирования RESREQ](https://service.unece.org/trade/untdid/d00a/timd/resreq_c.htm) и [ответ RESRSP](https://service.unece.org/trade/untdid/d22a/timd/resrsp_c.htm) между клиентом или агентом и поставщиком услуг. Границы определяются по [UIH](https://service.unece.org/trade/untdid/d99b/tisd/tisduih.htm) и [UIT](https://service.unece.org/trade/untdid/d03b/tisd/tisduit.htm).
- Передача данных перевозчиком государственным органам по [IATA PNRGOV EDIFACT 21.1](https://www.iata.org/contentassets/18a5fdb2dc144d619a8c10dc1472ae80/pnrgov-edifact-implementation-guide_21_1.pdf#page=17). Границы определяются по `UNH` и `UNT`.

Учитываются начальная [UNA](https://service.unece.org/trade/untdid/mig/TBG5-Service-Segments-210.pdf#page=7), экранирование разделителей, совпадение ссылки заголовка и окончания, число сегментов с учётом границ. Для UIT число необязательно. Неизвестные трёхбуквенные сегменты входят в счётчик, но пропускаются при построении графа. Порядок и обязательность групп, версия схемы и внешний конверт не валидируются. Несовпадающие границы сообщения прерывают публикацию снимка.

## Контракт и обращение с данными

Библиотека экспортирует `ct_get_language_v2` с полем `size = sizeof(ct_language) | CT_LANGUAGE_V2 | CT_LANGUAGE_NO_DOCS`. Модуль v2 использует `parse`. После двух `declare_node` ему доступна операция `link(context, source, target, offset, relation)` для локальных ID из того же файла. Передавайте смещения UTF-8 в неубывающем порядке отдельно для объявлений, вызовов и локальных связей. Метка отношения получает префикс `user-<id>:`. Старые модули с `ct_get_language_v1` продолжают работать без нового поля. Прежний загрузчик не находит точку входа v1 у новых модулей. При прямом вызове C API старое ядро отклоняет помеченный размер дескриптора.

С установленными обработчиками файлы не участвуют в универсальном выводе правил. Флаг `CT_LANGUAGE_NO_DOCS` отключает извлечение комментариев даже при `--docs`. Это важно для многострочных значений, которые могут начинаться с `///`. Контрольный тест ищет маркер в экспорте, служебных файлах и декодированных записях фактов, в том числе после двух поколений архива.

Исходный текст доступен процессу при чтении. В снимке остаются пути файлов, отпечатки содержимого, координаты, метки структуры и имена процедур jBC. Для PNR сам вид услуги тоже может быть чувствительным. Используйте обезличенные фикстуры и нейтральные пути. Не передавайте исходные сообщения универсальному разбору без соответствующего модуля. Эти анализаторы не гарантируют обезличивание и не определяют допустимость передачи сообщений.
