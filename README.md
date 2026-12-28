# Code Tree

[Download 0.1.4](https://github.com/PonomarevRA/code-tree/releases/tag/v0.1.4) · CTI021 · C ABI 1. Rebuild older indexes from source before updating them. See [migration details](docs/first-release.md).

**Code Tree builds a local call and dependency graph from source code.** Use the C++20 CLI or C API to find callers, follow a path, and see which symbols a change can reach. The native build reads a directory or a stream of files without a model, database server, or project build.

[Русский](README.ru.md) · [Quickstart](#try-it-locally) · [Choose a mode](#choose-a-mode) · [Language support](#language-support) · [Graph examples](docs/gallery/README.md) · [Atlas and MCP](#code-atlas-and-mcp) · [C API](include/code_tree.h) · [Cite](CITATION.cff) · [MIT](LICENSE)

Use `code-tree input-summary SNAPSHOT` to check skipped inputs. For bounded `search` and `path` responses, set `--max-bytes` and `--max-sites` and pass the returned `nextCursor` back with `--cursor`.

## Which overload does this call reach?

The [C# example](examples/Calls.cs) has two methods named `Put`. The graph records the selected overload and the location of each call.

```mermaid
flowchart LR
    A["Run()"] -->|"line 7"| B["Save()"]
    B -->|"line 6"| C["Put(string)"]
    D["Put(int)"]
```

## Try it locally

Use GNU Make and a C++20 compiler on a 64-bit little-endian POSIX host. The 0.1.0 release was tested on macOS arm64. Run from a fresh checkout.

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

The example has **10 nodes, 4 edges and 1 unresolved site**. The caller query shows that `Save()` calls `Put(string)` on line 6. The path query shows `Run() → Save() → Put(string)`. The two Python calls on the same line have separate locations. The unresolved site is `strip`, whose declaration is outside the example.

## Choose a mode

| Input and goal | Starting point |
| --- | --- |
| Source checkout and a reusable local graph | `build` creates a snapshot. Use `--semantic` for additional binding facts and `--incremental` if you will apply changes. |
| Files supplied by another tool | [`stream` and `update`](docs/wiki/Streaming.md) accept framed text and changes. An archive can package the graph and index in one file. |
| Syntax trees for a local editing session | [Optional Tree-sitter packs](docs/wiki/Analyzers.md) augment syntax facts. The same workflow documents the syntax-tree cache and grammar ABI. |
| Embed the engine in an application | Use the [C API](include/code_tree.h) and [SDK examples](docs/wiki/Analyzers.md). |

### Trace a C# value

Start at the null check in the [HTTP example](qa/trace_http/) and follow the value back through a service call and LINQ to the request field.

```sh
out/native/code-tree build qa/trace_http out/trace-demo --incremental --semantic --segmented
out/native/code-tree trace out/trace-demo --source qa/trace_http --at Controller.cs:6:17
```

Look for `Items[].Num` in `projection`. A `partial` result identifies gaps in the chain. See the [C API](include/code_tree.h) and [trace guide in Russian](docs/trace.md).

## Language support

The examples in the matrix were recorded with Code Tree **0.1.0 / CTI019**. Each row names examples of graph facts covered by the native CLI. Use `--semantic` for the additional binding and domain facts described here. The Tree-sitter column names optional packs for `code-tree-local-lite`. A dash means there is no bundled pack for that row.

| Language or format | Native facts | Tree-sitter pack | Example | Evidence |
| --- | --- | --- | --- | --- |
| C# | Overloads, interfaces, inheritance, dispatch candidates and xUnit facts. Use `trace` to follow fields, constructors, LINQ, `await` and guard checks. | `dotnet` | [Two overloads](docs/gallery/csharp-overloads/README.en.md) | [test](qa/csharp_dispatch.py) · [trace](qa/trace.py) |
| TypeScript, JavaScript | Imports, calls and member resolution. TypeScript adds inheritance and dispatch candidates. | `web` | [Interface dispatch](docs/gallery/typescript/README.en.md) | [test](qa/ts.py) |
| C, C++ | Header references, calls and selected macro contexts. C++ adds hierarchy and virtual call candidates. | `systems` | [Header include](docs/gallery/c/README.en.md) · [Temporary receiver](docs/gallery/cpp/README.en.md) | [test](qa/cpp_dispatch.py) |
| Java | Methods, imports, hierarchy, selected calls and JUnit cases. | `java` | [Field read and write](docs/gallery/java/README.en.md) | [test](qa/java.py) |
| Go | Declarations, packages, imports and receiver calls. | — | [Graph with a Go extension](docs/gallery/go/README.en.md) | [test](qa/brace_v1.py) |
| Python | Definitions, imports, function calls and calls from module initialization in semantic mode. Pytest cases and fixtures. | `python` | [Import alias](docs/gallery/python/README.en.md) · [Module call](docs/gallery/python-startup/README.en.md) | [test](qa/frameworks.py) |
| Rust, Kotlin, Swift | Declarations and selected calls. The optional structure pass covers generics, loops and lambdas. | — | [Rust direct call](docs/gallery/rust/README.en.md) | [test](qa/structure.py) |
| Lua, Luau | Functions, literal module references and selected calls. | — | [Roblox module call](docs/gallery/luau/README.en.md) | [test](qa/luau.py) |
| Objective-C, Objective-C++, Metal | Objective-C selectors, protocols and inheritance. Metal functions and calls. | `apple` | [Objective-C and Metal fixtures](qa/formats.py) | [test](qa/formats.py) |
| Racket, Scheme, Common Lisp, Clojure, Erlang | Definitions and selected calls. Lisp readers cover selected lexical scopes and module bindings. | — | [Lisp module and scope fixtures](qa/lisp.py) | [test](qa/lisp.py) |
| 1C BSL, OneScript, SAP ABAP | Procedures and selected call targets. BSL can link supported embedded 1C queries. | — | [BSL function call](docs/gallery/bsl/README.en.md) | [test](qa/business.py) |
| SQL, 1C queries, GraphQL | Reads and writes to known SQL objects, 1C query sources, and GraphQL schema references. | — | [Table read and write](docs/gallery/sql/README.en.md) · [SQL string](docs/gallery/embedded-sql/README.en.md) | [test](qa/domain_rounds.py) |
| XSLT, XPath, XQuery, JSONPath, regular expressions | Selected query and pattern constructs. See tests for recognized literal contexts in host languages. | — | [Regex backreference](docs/gallery/regex/README.en.md) | [test](qa/query_literals.py) |
| YAML, TOML, Markdown, Helm | Keys, tables, headings, links and selected template references. | `documents` | [Configuration and document fixtures](qa/formats.py) | [test](qa/formats.py) |
| Liquid, Jinja, Twig, Mustache, Handlebars | Includes, inheritance or macro calls where the template format supports them. | — | [Template and include fixtures](qa/template_ir.py) | [test](qa/template_ir.py) |
| CMake, MSBuild, Gradle, tsconfig, Apache Ant | Literal source lists, targets, project references and selected dependency declarations. | — | [Build target fixtures](qa/projects.cpp) | [test](qa/projects.cpp) |
| Arduino, PlatformIO, Device Tree, ESP-IDF, STM32CubeMX | Sketches, project and board configuration, includes and selected hardware assignments. | — | [Board and GPIO fixtures](qa/boards.py) | [test](qa/boards.py) |
| Verilog, SystemVerilog, VHDL, KiCad, OpenSCAD, STEP, Blender | HDL modules and ports, board connectivity and selected design references. | — | [HDL, KiCad and CAD fixtures](qa/design.py) | [test](qa/design.py) |
| Solidity, Vyper, Move, Cairo, Tact, FunC and EVM | Bounded source facts and selected EVM ABI or bytecode facts. Solidity also accepts solc AST. | — | [Solidity state and event](docs/gallery/solidity/README.en.md) | [test](qa/contract_matrix.py) |
| Lean, Agda, Idris | Declarations, imports and references in proofs. | — | [Lean imports](qa/lean_imports.py) | [test](qa/proof_languages.py) |
| MLIR, CoreCLR JIT | Blocks, direct calls and branches in textual listings. | — | [MLIR sample](qa/compiler_inputs/Walk.mlir) | [MLIR](qa/mlir.py) · [JIT](qa/jit.py) |
| Assembly, CIL, LLVM IR, WebAssembly text | Labels, local branches or direct calls depending on the format. | — | [IR calls and branch fixtures](qa/template_ir.py) | [test](qa/template_ir.py) · [LLVM IR](qa/llvm_ir.py) · [ASM](qa/assembly.py) |
| LaTeX, BibTeX, Typst, AsciiDoc, reStructuredText, Org | Document structure, links, includes and citations where available. | — | [Document and citation fixtures](qa/tech_docs.py) | [test](qa/tech_docs.py) |
| ANTLR, Bison/Yacc, Flex/Lex, PEG, Lark, EBNF, Rattle, AnTT | Grammar rules, symbol references, declarations or proof-module dependencies. | — | [Grammar references](qa/grammar_formats.py) | [test](qa/grammar_formats.py) |

[Browse all 99 fixture-tested analyzer routes](docs/language-support.md), including Bash, PowerShell, Ruby, PHP, Scala, Dart and the remaining formats. For unknown extensions, use `--infer` for inferred structure or register a parser. Results depend on the files and build context supplied.

## What the graph can tell you

[Query examples](docs/wiki/Queries.md) show how to use graph edges. [Evaluation](docs/wiki/Evaluation.md) explains how to reproduce and cite a result.

Try the standalone detector for SQL, GraphQL and other supported fragments.

```sh
printf '%s' 'SELECT id FROM products WHERE id = 42' | out/native/code-tree detect-language
"$ct" export "$demo/snapshot" > "$demo/graph.json"
```

Use `stats` to check unresolved sites and provider error counts. `verify` checks snapshot integrity. Actual targets at runtime can differ when dispatch is dynamic or source and build inputs are incomplete. [Report a graph issue](CONTRIBUTING.md#report-a-graph-issue) with a small synthetic input and the expected source, call site and target. A graph can include source paths, identifiers and optional documentation.

For Python module calls, build with `--semantic`. Rebuild a semantic Python snapshot created before module call facts before using it as the base of an update. Existing graphs remain queryable.

## Code Atlas and MCP

[Code Atlas](https://github.com/PonomarevRA/code-atlas) integrates Code Tree as the default graph provider in its macOS and Linux standalone builds. Atlas reads the native graph via the C API and uses streamed, incremental indexing to update maps. Its desktop and browser interfaces display the published graph.

Connect an agent through [Atlas MCP setup](https://github.com/PonomarevRA/code-atlas/blob/main/docs/install.en.md#4-connect-a-local-agent-through-mcp). Atlas supplies `list_projects`, `search_nodes`, `describe_node` and `get_neighbors` for published maps, and `ensure_checkout_map` for temporary checkout analysis on a host connection. Follow the [Python call walkthrough](https://github.com/PonomarevRA/code-atlas/blob/main/README.en.md#example--follow-a-python-call-through-mcp) to query a real Code Tree edge from an MCP client.

## Build and verify

```sh
make test              # Python 3.10+ and a C11 compiler for the test harness
make api test-api      # shared library and ABI checks
make sdk test-sdk      # relocatable C SDK and example programs
```

The native build works offline. Only run `make local-deps` if you want to fetch the [pinned Tree-sitter sources](local/sources.lock). Then run `make local local-lite grammar-packs test-packs`. See [third-party inputs](THIRD_PARTY.md).

## Cite Code Tree

PonomarevRA (2026). *Code Tree: Incremental code graphs for multilingual static analysis* (0.1.4) [Software]. [GitHub](https://github.com/PonomarevRA/code-tree).

Use [CITATION.cff](CITATION.cff) or [BibTeX](docs/wiki/Evaluation.md#bibtex), and include the exact commit and flags in your methods. [Contributions](CONTRIBUTING.md) are welcome, especially small reproducible examples of missing or incorrect edges.
