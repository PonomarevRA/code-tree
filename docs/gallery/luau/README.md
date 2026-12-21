[Все примеры](../README.ru.md) · [English](README.en.md)

# Luau и Lua · переход между модулями Roblox

Статический путь `script.Parent.Numbers` указывает на соседний модуль. Из функции `total` в файле Luau можно перейти к `Numbers.double` в файле Lua. Вычисляемый путь к модулю потребовал бы дополнительных данных.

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

## Граф

~~~mermaid
flowchart LR
    n0["double()<br/>method<br/>Numbers.lua · L3"]
    n2["total<br/>function<br/>Start.luau · L3"]
    n2 -->|"calls"| n0
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `total` | `calls` | `double()` | [Start.luau:4:20](src/Start.luau#L4) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/luau/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
