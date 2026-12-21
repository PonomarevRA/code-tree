# Analyzers and SDK

[Graph examples](../gallery/README.md) include source, exact edges and reusable commands.

[Home](Home.md) · [Русский](Analyzers-RU.md)

See the [language compatibility matrix](../language-support.md) for native graph facts and optional Tree-sitter packs. Choose the smallest analysis mode that answers your question.

| Need | Entry point |
|---|---|
| Native declarations and calls | `build` or `stream` |
| Types, projects and embedded languages | `--semantic` |
| Branches, loops, lambdas or generics | `--structure` or `--structure=loops,lambdas` |
| Unknown extension | `--infer` or a registered parser |
| Local syntax trees | `make local-deps` followed by `make local` |

## Add a language

Use [steps.c](../../sdk/steps.c) as a minimal parser. The following example loads a trusted module for one build.

```sh
make all language-examples
out/native/code-tree build docs/gallery/steps/src out/steps --semantic --infer --plugin out/native/plugins/steps.so
out/native/code-tree export out/steps
```

1. Implement a `ct_language` descriptor with a stable ID, suffix and parser revision. Use `parse` for a new file type. Use `augment` to add facts to a supported type, as in [go_rules.c](../../sdk/go_rules.c).
2. Report zero-based byte offsets into decoded UTF-8. Emit declarations and references in source order. Return `CT_OK` even when the file deliberately produces no nodes. The inference engine must leave your registered suffix alone.
3. Bump the plugin revision when its rules change and rebuild the index. For updates, supply the same plugins used in the initial build.
4. Test comments, empty input, non-ASCII data, duplicate names, updates and an unrelated language. Compare the incremental graph to a fresh one. Use [the Steps tests](../../qa/steps.py) as a starting point.

## Embed Code Tree

Run `make sdk` and start with [the C example](../../sdk/select_blocks.c). Use `ct_ingest_ex` for streamed changes, `ct_open` for a directory snapshot, `ct_exact` for names and `ct_get_site` for edges. Release the handle with `ct_close`. Node numbers are local to the snapshot. See the [header](../../include/code_tree.h) for lifetimes and [Python](../../qa/c_api.py) and [.NET](../../qa/dotnet/Program.cs) for bindings.
