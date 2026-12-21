# Code Tree

**Build a call graph, find callers, and trace the impact of an edit.** Code Tree is a C++20 static analysis engine with a CLI and a C API. It reads a directory or a stream of files and writes a local, queryable graph. No database server, language model or compiler service is required for the native CLI.

[Русский](README.ru.md) · [Wiki in English](docs/wiki/Home.md) · [Вики на русском](docs/wiki/Home-RU.md) · [Language support](#language-support) · [Graph examples](docs/gallery/README.md) · [C API](include/code_tree.h) · [Cite](CITATION.cff) · [MIT](LICENSE)

## Which overload does this call reach?

The [C# example](examples/Calls.cs) has two methods named `Put`. The graph records the selected overload and the location of each call.

```mermaid
flowchart LR
    A["Run()"] -->|"line 7"| B["Save()"]
    B -->|"line 6"| C["Put(string)"]
    D["Put(int)"]
```

## Try it locally

Use GNU Make and a C++20 compiler on a 64-bit little-endian POSIX host. Version 0.1.0 was tested on macOS arm64. Run from a fresh checkout.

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

Expect **10 nodes, 4 edges and 1 unresolved reference** across three files. The two Python calls on the same line remain distinct. `strip` has no declaration in this example. Use a fresh output path on the next build.

## Language support

The matrix describes Code Tree **0.1.0 / CTI014**. Each row names examples of graph facts covered by the native CLI. Use `--semantic` for the additional binding and domain facts described here. The Tree-sitter column names optional packs for `code-tree-local-lite`. A dash means there is no bundled pack for that row.

| Language or format | Native facts | Tree-sitter pack | Evidence |
| --- | --- | --- | --- |
| C# | Overloads, interfaces, inheritance, dispatch candidates and xUnit facts. | `dotnet` | [test](qa/csharp_dispatch.py) |
| TypeScript, JavaScript | Imports, calls and member resolution. TypeScript adds inheritance and dispatch candidates. | `web` | [test](qa/ts.py) |
| C, C++ | Header references, calls and selected macro contexts. C++ adds hierarchy and virtual call candidates. | `systems` | [test](qa/cpp_dispatch.py) |
| Java | Methods, imports, hierarchy, selected calls and JUnit cases. | `java` | [test](qa/java.py) |
| Go | Declarations, packages, imports and receiver calls. | — | [test](qa/brace_v1.py) |
| Python | Definitions, calls, imports, and statically identified pytest cases and fixtures. | `python` | [test](qa/frameworks.py) |
| Rust, Kotlin, Swift | Declarations and selected calls. The optional structure pass covers generics, loops and lambdas. | — | [test](qa/structure.py) |
| Lua, Luau | Functions, literal module references and selected calls. | — | [test](qa/luau.py) |
| Objective-C, Objective-C++, Metal | Objective-C selectors, protocols and inheritance. Metal functions and calls. | `apple` | [test](qa/formats.py) |
| Racket, Scheme, Common Lisp, Clojure, Erlang | Definitions and selected calls. Lisp readers cover selected lexical scopes and module bindings. | — | [test](qa/lisp.py) |
| 1C BSL, OneScript, SAP ABAP | Procedures and selected call targets. BSL can link supported embedded 1C queries. | — | [test](qa/business.py) |
| SQL, 1C queries, GraphQL | Reads and writes to known SQL objects, 1C query sources, and GraphQL schema references. | — | [test](qa/domain_rounds.py) |
| XSLT, XPath, XQuery, JSONPath, regular expressions | Selected query and pattern constructs. See tests for recognized literal contexts in host languages. | — | [test](qa/query_literals.py) |
| YAML, TOML, Markdown, Helm | Keys, tables, headings, links and selected template references. | `documents` | [test](qa/formats.py) |
| Liquid, Jinja, Twig, Mustache, Handlebars | Includes, inheritance or macro calls where the template format supports them. | — | [test](qa/template_ir.py) |
| CMake, MSBuild, Gradle, tsconfig, Apache Ant | Literal source lists, targets, project references and selected dependency declarations. | — | [test](qa/projects.cpp) |
| Arduino, PlatformIO, Device Tree, ESP-IDF, STM32CubeMX | Sketches, project and board configuration, includes and selected hardware assignments. | — | [test](qa/boards.py) |
| Verilog, SystemVerilog, VHDL, KiCad, OpenSCAD, STEP, Blender | HDL modules and ports, board connectivity and selected design references. | — | [test](qa/design.py) |
| Solidity, Vyper, Move, Cairo, Tact, FunC and EVM | Bounded source facts and selected EVM ABI or bytecode facts. Solidity also accepts solc AST. | — | [test](qa/contract_matrix.py) |
| Assembly, CIL, LLVM IR, WebAssembly text | Labels, local branches or direct calls depending on the format. | — | [test](qa/template_ir.py) |
| LaTeX, BibTeX, Typst, AsciiDoc, reStructuredText, Org | Document structure, links, includes and citations where available. | — | [test](qa/tech_docs.py) |
| ANTLR, Bison/Yacc, Flex/Lex, PEG, Lark, EBNF, Rattle, AnTT | Grammar rules, symbol references, declarations or proof-module dependencies. | — | [test](qa/grammar_formats.py) |

[Browse all 94 fixture-tested analyzer routes](docs/language-support.md), including Bash, PowerShell, Ruby, PHP, Scala, Dart and the remaining formats. For unknown extensions, use `--infer` for inferred structure or register a parser. Results depend on the files and build context supplied.

## Choose a workflow

| Goal | Starting point |
|---|---|
| Find callers and estimate the consequences of a change | [Queries and impact](docs/wiki/Queries.md) |
| Update a graph without keeping a source checkout | [Streaming and archives](docs/wiki/Streaming.md) |
| Inspect syntax or plug in a language | [Analyzers and SDK](docs/wiki/Analyzers.md) |
| Reproduce a result or report a finding | [Evaluation and citation](docs/wiki/Evaluation.md) |

Try the standalone detector for SQL, GraphQL and other supported fragments.

```sh
printf '%s' 'SELECT id FROM products WHERE id = 42' | out/native/code-tree detect-language
out/native/code-tree export out/demo > out/demo.json
```

Static targets are candidates. Review unresolved references, dynamic dispatch and results inferred from syntax before making a change. Graphs may expose identifiers, paths and optional documentation. Keep snapshots out of public commits unless you have reviewed them.

## Build and verify

```sh
make test              # Python 3.10+ and a C11 compiler for the test harness
make api test-api      # shared library and ABI checks
make sdk test-sdk      # relocatable C SDK and example programs
```

The native build works offline. Only run `make local-deps` if you want to fetch the [pinned Tree-sitter sources](local/sources.lock). Then run `make local local-lite grammar-packs test-packs`. See [third-party inputs](THIRD_PARTY.md).

## Cite Code Tree

PonomarevRA (2026). *Code Tree: Incremental code graphs for multilingual static analysis* (0.1.0) [Software]. [GitHub](https://github.com/PonomarevRA/code-tree).

Use [CITATION.cff](CITATION.cff) or [BibTeX](docs/wiki/Evaluation.md#bibtex), and include the exact commit and flags in your methods. [Contributions](CONTRIBUTING.md) are welcome, especially small reproducible examples of missing or incorrect edges.
