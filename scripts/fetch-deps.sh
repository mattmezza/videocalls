#!/bin/sh
set -eu
dir=${1:?dependency directory}
mkdir -p "$dir"
while read -r name sha url; do
    case "$name" in ''|'#') continue ;; esac
    if [ "$name" = sqlite ]; then ext=zip; else ext=tar.gz; fi
    archive=$dir/$name.$ext
    if [ -f "$dir/$name/.source-sha256" ] && [ "$(cat "$dir/$name/.source-sha256")" = "$sha" ]; then
        continue
    fi
    if ! printf '%s  %s\n' "$sha" "$archive" | sha256sum -cs 2>/dev/null; then
        curl --proto '=https' --tlsv1.2 --retry 3 -fsSL "$url" -o "$archive.tmp"
        printf '%s  %s\n' "$sha" "$archive.tmp" | sha256sum -c
        mv "$archive.tmp" "$archive"
    fi
    stage=$(mktemp -d "$dir/.extract.XXXXXXXX")
    if [ "$ext" = zip ]; then
        unzip -jq "$archive" '*/sqlite3.c' '*/sqlite3.h' -d "$stage"
    else
        tar xzf "$archive" -C "$stage" --strip-components=1
    fi
    printf '%s\n' "$sha" > "$stage/.source-sha256"
    rm -rf "$dir/$name"
    mv "$stage" "$dir/$name"
done < scripts/dependencies.lock
