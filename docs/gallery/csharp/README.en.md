[All examples](../README.md) · [Русский](README.md)

# C# · a loop with a nested condition

The `--structure=loops,branches` option keeps the nesting from `Total` to `foreach` and its condition. A `contains` edge represents syntax. The graph cannot determine the iteration count.

[Cart.cs](src/Cart.cs)

~~~csharp
public class Cart
{
    public int Total(int[] prices)
    {
        var sum = 0;
        foreach (var price in prices)
            if (price > 0) sum += price;
        return sum;
    }
}
~~~

## Graph

~~~mermaid
flowchart LR
    n0["Cart<br/>class<br/>Cart.cs · L1"]
    n1["Cart.Total(int[])<br/>method<br/>Cart.cs · L3"]
    n2["foreach<br/>structure:foreach<br/>Cart.cs · L6"]
    n3["if<br/>structure:if<br/>Cart.cs · L7"]
    n4["Cart.cs<br/>module<br/>Cart.cs · L1"]
    n0 -->|"contains"| n1
    n1 -->|"contains"| n2
    n2 -->|"contains"| n3
    n4 -->|"contains"| n0
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `Cart` | `contains` | `Cart.Total(int[])` | [Cart.cs:3:16](src/Cart.cs#L3) |
| `Cart.Total(int[])` | `contains` | `foreach` | [Cart.cs:6:9](src/Cart.cs#L6) |
| `foreach` | `contains` | `if` | [Cart.cs:7:13](src/Cart.cs#L7) |
| `Cart.cs` | `contains` | `Cart` | [Cart.cs:1:14](src/Cart.cs#L1) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/csharp/src "$work/graph" --semantic --structure=loops,branches
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
