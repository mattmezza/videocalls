#!/bin/sh
# Install a Linux release using the checksums published alongside it.
set -eu

case "$(uname -s):$(uname -m)" in
    Linux:x86_64) arch=amd64 ;;
    Linux:aarch64|Linux:arm64) arch=arm64 ;;
    *) printf '%s\n' 'This installer supports Linux x86-64 and arm64.' >&2; exit 1 ;;
esac
version=${1:-${VIDEOCALLS_VERSION:-latest}}
release_base=https://github.com/mattmezza/videocalls/releases
case "$version" in
    latest) src=$release_base/latest/download ;;
    *)
        if ! printf '%s\n' "$version" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$'; then
            printf '%s\n' 'Expected a version such as v0.1.0.' >&2
            exit 2
        fi
        src=$release_base/download/$version
        ;;
esac

bin_dir=${VIDEOCALLS_BIN_DIR:-"$HOME/.local/bin"}
mkdir -p "$bin_dir"
stage=$(mktemp -d "$bin_dir/.videocalls.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
trap 'exit 1' HUP INT TERM
asset=videocalls-linux-$arch
curl --proto '=https' --tlsv1.2 --retry 2 -fsSL "$src/checksums.txt" -o "$stage/checksums"
curl --proto '=https' --tlsv1.2 --retry 2 -fsSL "$src/$asset" -o "$stage/$asset"
awk -v asset="$asset" '
    $2 == asset && length($1) == 64 && $1 !~ /[^a-f0-9]/ { print $1 "  " asset; count++ }
    END { if (count != 1) exit 1 }
' "$stage/checksums" > "$stage/verify"
(cd "$stage" && sha256sum -c verify)
chmod 755 "$stage/$asset"
installed=$("$stage/$asset" version)
case "$installed" in
    'videocalls '*) ;;
    *) printf '%s\n' 'Downloaded asset failed its version check.' >&2; exit 1 ;;
esac
if [ "$version" != latest ] && [ "$installed" != "videocalls ${version#v}" ]; then
    printf '%s\n' 'Downloaded asset reported the wrong version.' >&2
    exit 1
fi
mv -f "$stage/$asset" "$bin_dir/videocalls"
printf 'Installed %s at %s/videocalls\n' "$installed" "$bin_dir"
