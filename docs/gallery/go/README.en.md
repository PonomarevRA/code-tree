[All examples](../README.md) · [Русский](README.md)

# Go · extending the native analysis

The native analyzer finds the call to `token`. The [Go extension](../../../sdk/go_rules.c) adds a `Name` node based on a naming convention. The `user-go-rules:parses` edge records an extra navigation hint, and the native call remains in the graph.

[parser.go](src/parser.go)

~~~go
package parser

type Parser struct{}

func (p Parser) parseName() string {
    return token()
}

func token() string {
    return "name"
}
~~~

## Native analysis

~~~mermaid
flowchart LR
    n0["Parser.parseName(0)<br/>method<br/>parser.go · L5"]
    n1["token<br/>function<br/>parser.go · L9"]
    n0 -->|"calls"| n1
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `Parser.parseName(0)` | `calls` | `token` | [parser.go:6:12](src/parser.go#L6) |

[Full JSON export](native.json)

## With the extension

~~~mermaid
flowchart LR
    n0["Parser.parseName(0)<br/>method<br/>parser.go · L5"]
    n1["token<br/>function<br/>parser.go · L9"]
    n2["Name<br/>extension:production<br/>parser.go · L5"]
    n0 -->|"calls"| n1
    n0 -->|"user-go-rules:parses"| n2
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `Parser.parseName(0)` | `calls` | `token` | [parser.go:6:12](src/parser.go#L6) |
| `Parser.parseName(0)` | `user-go-rules:parses` | `Name` | [parser.go:5:17](src/parser.go#L5) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all language-examples
work=$(mktemp -d)
out/native/code-tree build docs/gallery/go/src "$work/native" --semantic
out/native/code-tree verify "$work/native"
out/native/code-tree export "$work/native"
out/native/code-tree build docs/gallery/go/src "$work/graph" --semantic --plugin out/native/plugins/go_rules.so
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
