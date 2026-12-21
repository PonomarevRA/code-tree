[Все примеры](../README.ru.md) · [English](README.en.md)

# Solidity · изменение состояния и событие

Метод `tick` читает и изменяет `count`, затем читает новое значение для события `Changed`. Показан встроенный разбор исходника. Внешний компилятор для этого примера не нужен.

[Meter.sol](src/Meter.sol)

~~~solidity
contract Meter {
    uint public count;
    event Changed(uint value);

    function tick() external {
        count = count + 1;
        emit Changed(count);
    }
}
~~~

## Граф

~~~mermaid
flowchart LR
    n0["Meter<br/>contract<br/>Meter.sol · L1"]
    n1["count<br/>state-variable<br/>Meter.sol · L2"]
    n2["Changed<br/>event<br/>Meter.sol · L3"]
    n3["tick<br/>function<br/>Meter.sol · L5"]
    n0 -->|"contains"| n1
    n0 -->|"contains"| n2
    n0 -->|"contains"| n3
    n3 -->|"writes"| n1
    n3 -->|"reads ×2"| n1
    n3 -->|"emits"| n2
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `Meter` | `contains` | `count` | [Meter.sol:2:17](src/Meter.sol#L2) |
| `Meter` | `contains` | `Changed` | [Meter.sol:3:11](src/Meter.sol#L3) |
| `Meter` | `contains` | `tick` | [Meter.sol:5:14](src/Meter.sol#L5) |
| `tick` | `writes` | `count` | [Meter.sol:6:9](src/Meter.sol#L6) |
| `tick` | `reads` | `count` | [Meter.sol:6:17](src/Meter.sol#L6) |
| `tick` | `emits` | `Changed` | [Meter.sol:7:14](src/Meter.sol#L7) |
| `tick` | `reads` | `count` | [Meter.sol:7:22](src/Meter.sol#L7) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/solidity/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
