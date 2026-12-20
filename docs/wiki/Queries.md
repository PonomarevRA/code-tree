# Reading a code graph

[Home](Home.md) · [Русский](Queries-RU.md)

Run the [first build](Home.md) before these commands.

```sh
ct=out/native/code-tree
"$ct" search out/guide Save
"$ct" node out/guide Calls.cs:6:23
"$ct" callers out/guide Calls.cs:6:23
"$ct" callees out/guide Calls.cs:6:23
"$ct" path out/guide Calls.cs:7:23 Calls.cs:5:23
"$ct" export out/guide > out/guide.json
```

The ID is the relative path and declaration position. Line and column start at 1. The call to `Save` occurs at 7:32 in [Calls.cs](../../examples/Calls.cs), while its declaration starts at 6:23. Use `stable` to request the separate symbol identifier. A rename or signature change can alter it.

- `metadata.providers` counts files and rejected inputs by provider.
- `nodes` contain declarations and unresolved observations. An external dependency can be absent from the analyzed set.
- `links` include source, target, site, relation and evidence. Retain multiplicity. Two calls on one line can have distinct columns.
- Inspect `relation` before interpreting a path as a call chain. The semantic graph can include reads, writes and other dependencies.

For a change review, run `impact` with a node or `--file Calls.cs`. A limited traversal or missing edge can hide affected code. Use the result to select tests and verify behavior with the project's own toolchain.
