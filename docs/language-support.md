# Code Tree language support / Поддержка языков

[README in English](../README.md#language-support) · [README на русском](../README.ru.md#поддержка-языков) · [Analyzer modes](wiki/Analyzers.md) · [Analyzer modes in Russian](wiki/Analyzers-RU.md)

[English graph gallery](gallery/README.md) · [Галерея графов на русском](gallery/README.ru.md) · [Python module calls](gallery/python-startup/README.en.md) · [Вызовы из Python-модуля](gallery/python-startup/README.md)

## Compatibility / Совместимость

| Layer / Уровень | Version or mode / Версия или режим |
| --- | --- |
| CLI, native analyzer / Нативный CLI | `0.1.0`, index `CTI019`; `build` and `stream` |
| Shared library / Динамическая библиотека | C ABI `1`; use a CLI and library built from the same revision / Используйте CLI и библиотеку из одной ревизии |
| Native enhanced facts / Расширенные факты | `--semantic` |
| Structural control nodes / Узлы синтаксической структуры | `--structure`; see [structure tests](../qa/structure.py) |
| Optional syntax analysis / Синтаксические деревья | [Pinned Tree-sitter grammars](../local/sources.lock), `code-tree-local` or `code-tree-local-lite` |
| Unknown file type / Неизвестный тип файла | `--infer`, grammar hints, or [registered analyzer / зарегистрированный анализатор](language-plugins.md) |
| Old snapshots / Старые снимки | [Format and rebuild guide / Форматы и порядок пересборки](first-release.md) |

## Native fixture coverage / Покрытие нативных тестов

The 99 rows below come from replaying [the language fixtures](../qa/language_v1.py) and the [MLIR](../qa/compiler_inputs/Walk.mlir) and [JIT](../qa/jit.py) examples with Code Tree 0.1.0 / CTI019. Each row shows example inputs and a selection of observed node and edge kinds. A dash means the sample produced no edge of its own. The list includes the opt-in `native-inferred` route. Derived structural nodes from `--structure` are covered separately.

В 99 строках приведены результаты повторного запуска [языковых тестов](../qa/language_v1.py) и примеров [MLIR](../qa/compiler_inputs/Walk.mlir) и [JIT](../qa/jit.py) с Code Tree 0.1.0 / CTI019. Для каждого маршрута указаны примеры входных файлов и часть полученных типов узлов и связей. Прочерк означает, что в примере маршрут не создал собственных рёбер. В список входит опциональный маршрут `native-inferred`. Производные узлы `--structure` проверяются отдельно.

| Provider / Обработчик | Example inputs / Примеры | Node kinds / Узлы | Edge kinds / Связи |
| --- | --- | --- | --- |
| `native-1cquery` | `Items.sdbl` | `external-table`, `query` | `reads` |
| `native-abap` | `report.abap` | `form`, `program` | `calls` |
| `native-agda` | `Base.agda`, `Main.agda` | `agda-definition`, `agda-data`, `agda-constructor` | `contains`, `uses`, `includes` |
| `native-ant` | `build-base.xml`, `build.xml` | `ant-target`, `ant-project`, `module` | `contains`, `uses`, `calls`, `includes` |
| `native-antlr` | `Lines.g4`, `Words.g4` | `antlr-lexer-rule`, `antlr-grammar`, `antlr-parser-rule` | `contains`, `uses`, `calls`, `includes` |
| `native-antt` | `Lib.antt`, `Lib.antt` | `antt-definition`, `module`, `antt-import` | `contains`, `uses`, `includes` |
| `native-arduino-cli` | `sketch.yaml` | `board`, `profile` | `contains` |
| `native-asciidoc` | `a.adoc` | `heading`, `anchor`, `document-page` | `contains`, `links` |
| `native-assembly` | `unit.asm`, `entry.s` | `function` | `calls` |
| `native-bibtex` | `refs.bib` | `bib-entry`, `bib-file`, `module` | `contains` |
| `native-bison` | `expr.y` | `bison-rule`, `bison-grammar`, `grammar-token` | `uses`, `contains`, `links` |
| `native-blender` | `scene.blend` | `mesh`, `object` | `uses` |
| `native-bsl` | `Module.bsl`, `Main.bsl` | `function`, `procedure` | `calls` |
| `native-c` | `app.c`, `lib.c` | `function`, `module` | `calls` |
| `native-cil` | `Example.il` | `method`, `class` | `calls` |
| `native-clojure` | `x.clj` | `function` | `calls` |
| `native-cmake` | `CMakeLists.txt` | `project` | `contains` |
| `native-cpp` | `lib.cpp` | `function` | `calls` |
| `native-csharp` | `Host.cs`, `Lib.cs` | `method`, `class`, `embedded:jsonpath-field` | `contains`, `calls` |
| `native-cubemx` | `test.ioc` | `gpio`, `signal`, `irq` | `configures`, `conflicts_with` |
| `native-dart` | `app.dart` | `function` | `calls` |
| `native-delphi` | `unit.pas` | `function` | `calls` |
| `native-devicetree` | `board.dts`, `soc.dtsi` | `device`, `device-tree`, `device-label` | `contains`, `includes` |
| `native-ebnf` | `a.ebnf` | `ebnf-rule`, `ebnf-grammar`, `module` | `contains`, `calls` |
| `native-elixir` | `unit.ex` | `method` | `calls` |
| `native-erlang` | `m.erl` | `function` | `calls` |
| `native-esp-idf` | `sdkconfig` | `setting`, `gpio` | `configures`, `conflicts_with` |
| `native-flex` | `scan.l` | `flex-definition`, `flex-grammar`, `flex-rule` | `contains`, `uses` |
| `native-gdscript` | `unit.gd` | `function` | `calls` |
| `native-go` | `lib.go` | `function` | `calls` |
| `native-gradle` | `build.gradle`, `build.gradle.kts` | `project` | `depends_on` |
| `native-graphql` | `shared.gql`, `user.graphql` | `fragment`, `operation` | `uses` |
| `native-groovy` | `App.groovy` | `method` | `calls` |
| `native-handlebars` | `mail.hbs`, `header.hbs` | `template` | `includes` |
| `native-helm` | `_helpers.tpl`, `test.yaml` | `helm-template`, `helm-helper` | `includes`, `reads` |
| `native-idris` | `Base.idr`, `Main.idr` | `idris-data`, `idris-constructor`, `idris-definition` | `contains`, `uses`, `includes` |
| `native-inferred` | `x.zzq` | `function` | `calls` |
| `native-java` | `Lib.java` | `method` | `calls` |
| `native-javascript` | `lib.js` | `function` | `calls` |
| `native-jinja` | `base.j2`, `footer.j2` | `template`, `block`, `macro` | `contains`, `includes`, `calls`, `inherits` |
| `native-jit` | `caller.jit.asm`, `lib.dasm` | `jit_method`, `basic_block`, `module` | `calls`, `contains` |
| `native-kicad` | `board.kicad_pcb` | `component`, `footprint`, `net` | `connects`, `has_pad`, `references` |
| `native-kotlin` | `Leaf.kt`, `Run.kt` | `function` | `calls` |
| `native-lark` | `a.lark` | `lark-rule`, `lark-grammar`, `module` | `contains`, `calls` |
| `native-lean` | `Base.lean`, `Main.lean` | `lean-namespace`, `lean-definition`, `lean-theorem` | `contains`, `uses`, `includes` |
| `native-liquid` | `tile.liquid`, `header.liquid` | `template` | `includes` |
| `native-lisp` | `x.lisp` | `function` | `calls` |
| `native-llvm` | `entry.ll`, `tools.ll` | `function` | `calls` |
| `native-lua` | `unit.lua` | `function` | `calls` |
| `native-markdown` | `README.md`, `intro.md` | `heading`, `markdown-page` | `contains`, `links` |
| `native-markup` | `page.html`, `style.css` | `css-class`, `element` | `uses` |
| `native-matlab` | `unit.m` | `function` | `calls` |
| `native-metal` | `render.metal` | `metal-function`, `metal-kernel` | `calls` |
| `native-mlir` | `Walk.mlir` | `module`, `function`, `basic_block` | `contains`, `calls`, `jumps_to`, `may_repeat` |
| `native-move` | `token.move` | `function`, `module` | `contains`, `calls` |
| `native-msbuild` | `a.csproj`, `b.csproj` | `project` | `depends_on` |
| `native-mustache` | `doc.mustache`, `footer.mustache` | `template` | `includes` |
| `native-objc` | `Worker.h`, `Worker.m` | `objc-file`, `objc-interface`, `objc-method` | `contains`, `uses`, `calls`, `implements` |
| `native-openscad` | `x.scad` | `scad-module`, `operation` | `instantiates` |
| `native-org` | `a.org` | `document-page`, `heading`, `module` | `contains`, `links` |
| `native-oscript` | `Main.os` | `procedure` | `calls` |
| `native-peg` | `a.peg` | `peg-rule`, `module`, `peg-grammar` | `contains`, `calls` |
| `native-perl` | `unit.pl` | `function` | `calls` |
| `native-php` | `app.php` | `function` | `calls` |
| `native-pio` | `app.pio` | `pio-label`, `pio-program` | `contains`, `jumps_to` |
| `native-platformio` | `platformio.ini` | `board`, `environment` | `contains` |
| `native-powershell` | `unit.ps1` | `function` | `calls` |
| `native-python` | `lib.py` | `function` | `calls` |
| `native-r` | `unit.R` | `function` | `calls` |
| `native-racket` | `x.rkt` | `function` | `calls` |
| `native-rattle` | `lib.rt`, `worker.rt` | `module`, `contract`, `function` | `contains`, `uses`, `calls`, `includes` |
| `native-regex` | `match.regex` | `module`, `regex`, `regex-backreference` | `contains`, `references` |
| `native-rst` | `a.rst` | `document-page`, `heading`, `module` | `contains`, `links` |
| `native-ruby` | `unit.rb` | `function` | `calls` |
| `native-rust` | `main.rs`, `util.rs` | `function` | `calls` |
| `native-scala` | `App.scala` | `method` | `calls` |
| `native-scheme` | `x.scm` | `function` | `calls` |
| `native-shell` | `lib.sh` | `function` | `calls` |
| `native-solidity` | `token.sol` | `contract`, `event`, `function` | `contains`, `emits` |
| `native-sql` | `api.sql`, `run.sql` | `procedure`, `query` | `calls` |
| `native-step` | `part.step` | `entity` | `references` |
| `native-swift` | `App.swift` | `function` | `calls` |
| `native-systemverilog` | `top.sv` | `hdl-instance`, `hdl-module` | `contains`, `instantiates` |
| `native-tex` | `paper.tex`, `part.tex` | `module`, `tex-file`, `tex-section` | `contains`, `includes`, `links`, `uses` |
| `native-toml` | `config.toml` | `toml-key`, `toml-table` | `contains` |
| `native-tsconfig` | `tsconfig.json` | `project` | `contains` |
| `native-twig` | `index.twig`, `layout.twig` | `template` | `includes`, `inherits` |
| `native-typescript` | `main.ts`, `lib.ts` | `function`, `module` | `calls` |
| `native-typst` | `a.typ` | `anchor`, `document-page`, `heading` | `contains`, `links` |
| `native-vba` | `unit.bas` | `function` | `calls` |
| `native-vbnet` | `unit.vb` | `method` | `calls` |
| `native-verilog` | `cell.v` | `hdl-module`, `hdl-port` | `contains` |
| `native-vhdl` | `cell.vhd` | `hdl-port`, `hdl-entity` | `contains` |
| `native-vyper` | `token.vy` | `function`, `module` | `calls` |
| `native-wat` | `code.wat` | `function` | `calls` |
| `native-xpath` | `data.xpath` | `xpath-step`, `module`, `xpath-attribute` | `contains` |
| `native-xquery` | `report.xq` | `module`, `xquery-function`, `xquery-module` | `calls`, `contains` |
| `native-xslt` | `convert.xsl` | `module`, `xpath-attribute`, `xslt-match` | `contains` |
| `native-yaml` | `values.yaml` | `yaml-key` | `contains`, `uses` |
