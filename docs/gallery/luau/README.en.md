[All examples](../README.md) · [Русский](README.md)

# Luau and Lua · a Roblox module dependency

The literal path `script.Parent.Numbers` points to a neighboring module. From `total` in the Luau file, the graph reaches `Numbers.double` in the Lua file. A calculated module path needs additional evidence.

[Numbers.lua](src/Numbers.lua)

~~~lua
local Numbers = {}

function Numbers.double(n)
    return n * 2
end

return Numbers
~~~

[Start.luau](src/Start.luau)

~~~lua
local Numbers = require(script.Parent.Numbers)

local function total(n: number): number
    return Numbers.double(n)
end

return total
~~~

## Graph

~~~mermaid
flowchart LR
    n0["double()<br/>method<br/>Numbers.lua · L3"]
    n2["total<br/>function<br/>Start.luau · L3"]
    n2 -->|"calls"| n0
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `total` | `calls` | `double()` | [Start.luau:4:20](src/Start.luau#L4) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/luau/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
