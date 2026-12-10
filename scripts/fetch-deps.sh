#!/bin/sh
set -eu
dir=${1:?dependency directory}
lock=${2:-scripts/dependencies.lock}
mkdir -p "$dir"
while read -r name sha source; do
    case "$name" in ''|'#') continue ;; esac
    case "$name" in
        sqlite) ext=zip ;;
        tfjs) ext=mjs ;;
        *) ext=tar.gz ;;
    esac
    archive=$dir/$name.$ext
    if [ -f "$dir/$name/.source-sha256" ] && [ "$(cat "$dir/$name/.source-sha256")" = "$sha" ]; then
        continue
    fi
    if ! printf '%s  %s\n' "$sha" "$archive" | sha256sum -cs 2>/dev/null; then
        case "$source" in
            https://*) curl --proto '=https' --tlsv1.2 --retry 3 -fsSL "$source" -o "$archive.tmp" ;;
            *) cp "$source" "$archive.tmp" ;;
        esac
        printf '%s  %s\n' "$sha" "$archive.tmp" | sha256sum -c
        mv "$archive.tmp" "$archive"
    fi
    stage=$(mktemp -d "$dir/.extract.XXXXXXXX")
    case "$name" in
        sqlite) unzip -jq "$archive" '*/sqlite3.c' '*/sqlite3.h' -d "$stage" ;;
        selfie-landscape)
            tar xzf "$archive" -C "$stage" model.json group1-shard1of1.bin
            chmod 644 "$stage/model.json" "$stage/group1-shard1of1.bin"
            ;;
        tfjs) cp "$archive" "$stage/tf.fesm.min.js" ;;
        tfjs-wasm)
            tar xzf "$archive" -C "$stage" --strip-components=2 \
                package/dist/tf-backend-wasm.es2017.min.js package/dist/tfjs-backend-wasm-simd.wasm
            ;;
        *) tar xzf "$archive" -C "$stage" --strip-components=1 ;;
    esac
    printf '%s\n' "$sha" > "$stage/.source-sha256"
    rm -rf "$dir/$name"
    mv "$stage" "$dir/$name"
done < "$lock"
