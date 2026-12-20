#!/bin/sh
# Explicit, pinned download step. Regular builds never invoke this script.
set -eu
root=out/tree-sitter
mkdir -p "$root"
while read -r name repo tag sha; do
    dir="$root/$name-$sha"
    if test -f "$dir/.ready"; then continue; fi
    case "$repo" in */*) ;; *) repo="tree-sitter/$repo" ;; esac
    case "$tag" in v*) ref="refs/tags/$tag" ;; *) ref="$tag" ;; esac
    archive="$root/$name.tar.gz"
    if ! test -f "$archive"; then
        curl -fLsS --retry 3 --retry-all-errors --max-time 120 -o "$archive.part" \
            "https://codeload.github.com/$repo/tar.gz/$ref"
        mv "$archive.part" "$archive"
    fi
    printf '%s  %s\n' "$sha" "$archive" | shasum -a 256 -c -
    temp=$(mktemp -d "$root/.extract.XXXXXXXX")
    tar -xzf "$archive" --strip-components=1 -C "$temp"
    touch "$temp/.ready"
    mv "$temp" "$dir"
done < local/sources.lock

# Ship the exact upstream notices beside a standalone binary.
while read -r name repo tag sha; do
    printf '\n%s %s\n' "$repo" "$tag"
    cat "$root/$name-$sha/LICENSE"
done < local/sources.lock > "$root/NOTICES.txt"
