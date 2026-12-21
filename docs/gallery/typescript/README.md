[Все примеры](../README.ru.md) · [English](README.en.md)

# TypeScript · интерфейс и возможная реализация

В строке 10 написан один вызов. `calls` ведёт к методу интерфейса `Channel`, а `dispatches_to` показывает возможную цель `Email.send`. Какой объект получит функция во время исполнения, по этому фрагменту определить нельзя.

[notify.ts](src/notify.ts)

~~~typescript
interface Channel {
    send(): void;
}

class Email implements Channel {
    send(): void {}
}

function notify(channel: Channel): void {
    channel.send();
}
~~~

## Граф

~~~mermaid
flowchart LR
    n0["Email.send(0)<br/>method<br/>notify.ts · L6"]
    n1["notify<br/>function<br/>notify.ts · L9"]
    n2["Channel<br/>interface<br/>notify.ts · L1"]
    n3["Channel.send(0)<br/>method<br/>notify.ts · L2"]
    n4["Email<br/>class<br/>notify.ts · L5"]
    n1 -->|"calls"| n3
    n1 -->|"dispatches_to"| n0
    n4 -->|"implements"| n2
~~~

| Откуда | Связь | Куда | Место в исходнике |
|---|---|---|---|
| `notify` | `calls` | `Channel.send(0)` | [notify.ts:10:13](src/notify.ts#L10) |
| `notify` | `dispatches_to` | `Email.send(0)` | [notify.ts:10:13](src/notify.ts#L10) |
| `Email` | `implements` | `Channel` | [notify.ts:5:24](src/notify.ts#L5) |

[Полный экспорт JSON](graph.json)

## Повторить из корня Code Tree

~~~sh
make all
work=$(mktemp -d)
out/native/code-tree build docs/gallery/typescript/src "$work/graph" --semantic
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
