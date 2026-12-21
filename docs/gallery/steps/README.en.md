[All examples](../README.md) · [Русский](README.md)

# Steps · a custom language across two files

The [Steps analyzer](../../../sdk/steps.c) declares tasks and passes their reference names to the engine. Targets are in a second file. The registered `user-steps` provider owns the extension even when `--infer` is enabled. [Extension tutorial](../../extension-tutorial.md).

[jobs.steps](src/jobs.steps)

~~~text
task compile
task publish
~~~

[main.steps](src/main.steps)

~~~text
task build
  call compile
  call publish
~~~

## Graph

~~~mermaid
flowchart LR
    n0["compile<br/>task<br/>jobs.steps · L1"]
    n1["publish<br/>task<br/>jobs.steps · L2"]
    n3["build<br/>task<br/>main.steps · L1"]
    n3 -->|"calls"| n0
    n3 -->|"calls"| n1
~~~

| Source | Relation | Target | Source location |
|---|---|---|---|
| `build` | `calls` | `compile` | [main.steps:2:8](src/main.steps#L2) |
| `build` | `calls` | `publish` | [main.steps:3:8](src/main.steps#L3) |

[Full JSON export](graph.json)

## Reproduce from the Code Tree root

~~~sh
make all language-examples
work=$(mktemp -d)
out/native/code-tree build docs/gallery/steps/src "$work/graph" --semantic --infer --plugin out/native/plugins/steps.so
out/native/code-tree verify "$work/graph"
out/native/code-tree export "$work/graph"
~~~
