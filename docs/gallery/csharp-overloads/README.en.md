[All examples](../README.md) · [Русский](README.md)

# C# · resolving two overloads

`Format("daily")` and `Format(42)` share a name and use different argument types. The graph records separate targets and source locations for the two calls.

[Report.cs](src/Report.cs)

~~~csharp
class Report
{
    static string Format(string mode) => mode;
    static string Format(int count) => "count";

    static string Run()
    {
        return Format("daily") + Format(42);
    }
}
~~~

## Graph

~~~mermaid
flowchart LR
    n0["Report<br/>class<br/>Report.cs · L1"]
    n1["Report.Format(string)<br/>method<br/>Report.cs · L3"]
    n2["Report.Format(int)<br/>method<br/>Report.cs · L4"]
    n3["Report.Run()<br/>method<br/>Report.cs · L6"]
    n3 -->|"calls"| n1
    n3 -->|"calls"| n2
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `Report.Run()` | `calls` | `Report.Format(string)` | [Report.cs:8:16](src/Report.cs#L8) |
| `Report.Run()` | `calls` | `Report.Format(int)` | [Report.cs:8:34](src/Report.cs#L8) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/csharp-overloads/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
