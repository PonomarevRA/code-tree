# Code Tree

**Build a call graph, find callers, and trace the impact of an edit.** Code Tree is a C++20 static analysis engine with a CLI and a C API. It reads a directory or a stream of files and writes a local, queryable graph. No database server, language model or compiler service is required for the native CLI.

[Русский](README.ru.md) · [Wiki in English](docs/wiki/Home.md) · [Вики на русском](docs/wiki/Home-RU.md) · [Graph examples](docs/gallery/README.md) · [C API](include/code_tree.h) · [Cite](CITATION.cff) · [MIT](LICENSE)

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

## Choose a workflow

| Goal | Starting point |
|---|---|
| Find callers and estimate the consequences of a change | [Queries and impact](docs/wiki/Queries.md) |
| Update a graph without keeping a source checkout | [Streaming and archives](docs/wiki/Streaming.md) |
| Inspect syntax or plug in a language | [Analyzers and SDK](docs/wiki/Analyzers.md) |
| Reproduce a result or report a finding | [Evaluation and citation](docs/wiki/Evaluation.md) |

Native providers cover programming languages, build files, documentation, templates and hardware descriptions. The test matrix includes **94 providers**, with different levels of semantic detail. Optional Tree-sitter packs add local syntax analysis. For unknown extensions, `--infer` enables structural inference. Detection of SQL, GraphQL, regular expressions and other embedded languages is also available independently.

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
