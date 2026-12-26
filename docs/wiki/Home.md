# Code Tree · English

[Русский](Home-RU.md) · [Source](../../README.md) · [Examples](../gallery/README.md)

Start with a concrete question. Which code calls `Save`, and what would a change affect? The example creates a graph from one C# file and two Python files. Run all commands from the repository root, using new destinations.

```sh
make -j4
out/native/code-tree build examples out/guide --semantic --incremental --segmented
out/native/code-tree verify out/guide
out/native/code-tree impact out/guide --node Calls.cs:6:23 --budget 100
```

The result contains `Save` at depth 0 and its caller `Run` at depth 1. Check `status` before treating a traversal as complete.

| Next question | Guide |
|---|---|
| How do I read an edge or check an overload? | [Graph queries](Queries.md) |
| How do I send one edit and reclaim archive space? | [Streaming](Streaming.md) |
| How do I support my own language? | [Analyzers and C API](Analyzers.md) |
| What should I measure and cite? | [Evaluation](Evaluation.md) |

Version 0.1.0 uses CTG1 revision 7, CTI019 and CTARC002. Rebuild snapshots from source when upgrading from an earlier index. Keep any old reader you need for historical exports separate.
