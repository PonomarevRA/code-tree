[Русский](README.ru.md)

# Code Tree graph gallery

Each example includes source code, a Mermaid diagram, edge locations, the full JSON export, and commands to reproduce it. Start with [two C# overloads](csharp-overloads/README.en.md) or [a Python module startup call](python-startup/README.en.md).

| Language and use case | Source example | What to look for in the graph |
|---|---|---|
| [Python](python/README.en.md) | `clean(value) or clean("draft")` | Two `calls` edges from `title` to the same imported `normalize`, at distinct columns. |
| [Python · module startup](python-startup/README.en.md) | `configure()` | Both `app.py` and `start` have a call to `configure` in `settings.py`. |
| [C# · overloads](csharp-overloads/README.en.md) | `Format("daily") + Format(42)` | `Run` calls `Format(string)` and `Format(int)` at separate call sites. |
| [C# · control flow](csharp/README.en.md) | `foreach` containing `if` | `Total → foreach → if` through `contains` edges. |
| [TypeScript](typescript/README.en.md) | `channel.send(message)` | `calls` reaches `Channel.send`. `dispatches_to` records `Email.send` as a candidate. |
| [Java](java/README.en.md) | `value = value + 1` | `increment` has both `reads_field` and `writes_field` edges to `value`. |
| [C](c/README.en.md) | `#include "prices.h"` | `main.c` includes `prices.h`, and `quote` calls `gross`. |
| [C++](cpp/README.en.md) | `Scanner{}.read()` | `run` calls `Scanner.read` on a temporary with a known type. |
| [Go · extension](go/README.en.md) | `parseName` with `go_rules` | The native call to `token` stays in the graph. The extension adds a separate edge to `Name`. |
| [Rust](rust/README.en.md) | `double(value)` | `total` calls the local function `double`. |
| [Luau and Lua](luau/README.en.md) | `require(script.Parent.Numbers)` | `total` in Luau calls `Numbers.double` in the neighboring Lua file. |
| [1C BSL](bsl/README.en.md) | `Стоимость(Цена, 2)` | The exported function `Итого` calls the local function `Стоимость`. |
| [SQL](sql/README.en.md) | `INSERT INTO totals … FROM orders` | The statement reads `orders` and writes `totals`. |
| [SQL in Python](embedded-sql/README.en.md) | `db.execute("SELECT sku FROM catalog")` | `catalog.py` contains an SQL fragment with a `SELECT` node and a `catalog` table node. |
| [Regex in Python](regex/README.en.md) | `(?P<tag>[A-Z]+)-(?P=tag)` | The `references` edge connects the backreference to the named capture. |
| [Solidity](solidity/README.en.md) | `emit Changed(count)` | `tick` reads and writes `count` and emits `Changed`. |
| [Custom language · Steps](steps/README.en.md) | `build` calls `compile` and `publish` | The plugin resolves both task calls across source files. |

## How to read the edges

`calls` shows the static call target, `dispatches_to` a possible implementation, and `contains` syntax nesting. An arrow points from source to target. A label such as `×2` groups edges in the diagram. The table and JSON retain each site separately. The diagram hides isolated `module` nodes.

Match `links[].source` and `links[].target` to `nodes[].id` in the same snapshot. The edge location points to the use site, and the node location points to the declaration. Coordinates are one-based, and columns count UTF-16 code units. An unknown target appears in the source node’s `unresolved` list.

## Verify or add an example

Run `make check-gallery` from the repository root. For a new example, add source under `docs/gallery/<name>/src`, English and Russian descriptions in [cases.json](cases.json), and one row in each gallery index. Set `flags` for extra options. If `compare` is true, the gallery keeps the native graph and the graph with the trusted `plugin` from `LANGUAGE_EXAMPLES` in `api.mk`.

~~~sh
make update-gallery
git diff -- docs/gallery
make check-gallery
~~~

[Extension tutorial](../extension-tutorial.md) · [C API contract](../language-plugins.md)
