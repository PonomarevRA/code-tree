[Все примеры](../README.ru.md) · [English](README.en.md)

# Go · расширение встроенного анализа

Штатный анализатор находит вызов `token`. Расширение [go_rules.c](../../../sdk/go_rules.c) добавляет узел `Name` по соглашению об именах методов. `user-go-rules:parses` служит подсказкой для навигации. Исходный вызов сохраняется.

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

## Встроенный анализ

~~~mermaid
flowchart LR
    n0["Parser.parseName(0)<br/>method<br/>parser.go · L5"]
    n1["token<br/>function<br/>parser.go · L9"]
    n0 -->|"calls"| n1
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `Parser.parseName(0)` | `calls` | `token` | [parser.go:6:12](src/parser.go#L6) |

[Полный экспорт JSON](native.json)

## С расширением

~~~mermaid
flowchart LR
    n0["Parser.parseName(0)<br/>method<br/>parser.go · L5"]
    n1["token<br/>function<br/>parser.go · L9"]
    n2["Name<br/>extension:production<br/>parser.go · L5"]
    n0 -->|"calls"| n1
    n0 -->|"user-go-rules:parses"| n2
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `Parser.parseName(0)` | `calls` | `token` | [parser.go:6:12](src/parser.go#L6) |
| `Parser.parseName(0)` | `user-go-rules:parses` | `Name` | [parser.go:5:17](src/parser.go#L5) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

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
