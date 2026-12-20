# Send an edit without a source directory

[Home](Home.md) · [Русский](Streaming-RU.md)

The stream carries complete contents for each changed file. Indexes retain analysis facts. They can contain paths, symbol names, literals and optional comments. Treat both exports and archives as potentially sensitive.

```sh
ct=out/native/code-tree
printf 'CTSTREAM1\nPUT 7 25\ndemo.pydef twice(x): return x+x\nEND\n' |
  "$ct" stream out/v1 --incremental --segmented
printf 'CTSTREAM1\nPUT 7 25\ndemo.pydef twice(x): return x*2\nEND\n' |
  "$ct" update out/v1 out/v2
"$ct" changed-files out/v1 out/v2
"$ct" verify out/v2
```

Why does `demo.pydef` appear without a space? `PUT 7 25` consumes exactly seven bytes of path and 25 bytes of source, including the newline. Count bytes after encoding. An empty body creates an empty file. `DEL 7 0` plus the path deletes it. Finish with `END` and a newline, then close the stream. See the [frame writer](../../qa/stream.py).

## Keep a single archive

```sh
"$ct" pack out/v2 out/history.cta
"$ct" archive-verify out/history.cta
"$ct" ANALYZE out/history.cta
```

`archive-update` accepts the same changes on stdin and publishes a new generation. Unchanged chunks may be reused. An archive can retain old data. `VACUUM` is explicit, automatic maintenance is opt-in. Keep backups until the new snapshot passes verification.
