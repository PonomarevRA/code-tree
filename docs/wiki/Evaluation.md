# Evaluation and citation

[Home](Home.md) · [Русский](Evaluation-RU.md)

Start with a reproducible comparison. Run `make test` for the local suite, `make check-gallery` for graph examples and `make map-core` for self-analysis. To check compiler code, inspect the [input manifest](../../reports/release/compiler-inputs.json). Run `make analyze-compilers FETCH=1` to download the external inputs and check their hashes. Later runs can use `make analyze-compilers` offline. If an upstream file has changed, supply the pinned copy instead of silently updating its checksum.

- Record the project commits, input hashes, build flags, machine, toolchain and analyzer revision. Compare identical files.
- Count the calling declaration, call site, target and multiplicity. Report changes of caller separately from missing targets. Compare incremental output to a fresh build after the same edit.
- Track provider errors and unresolved sites. More edges alone cannot establish higher precision. Review labeled positive and negative examples.
- Report peak memory, elapsed time and bytes on disk separately. Keep warm, cold and incremental runs distinct.

## BibTeX

```bibtex
@software{ponomarevra_code_tree_2026,
  author  = {{PonomarevRA}},
  title   = {{Code Tree}: Incremental code graphs for multilingual static analysis},
  year    = {2026},
  version = {0.1.0},
  url     = {https://github.com/PonomarevRA/code-tree}
}
```

[Machine-readable citation](../../CITATION.cff) · [Report a reproducible issue](../../CONTRIBUTING.md)
