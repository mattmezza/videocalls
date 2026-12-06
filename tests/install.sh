#!/bin/sh
set -eu
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/bin" "$root/assets" "$root/tools"
case $(uname -m) in
    x86_64) arch=amd64 ;;
    aarch64|arm64) arch=arm64 ;;
    *) exit 1 ;;
esac
asset=videocalls-linux-$arch
printf '#!/bin/sh\nprintf "videocalls 0.1.0\\n"\n' > "$root/assets/$asset"
(cd "$root/assets" && sha256sum "$asset" > checksums.txt)
cat > "$root/tools/curl" <<'MOCK'
#!/bin/sh
set -eu
while [ "$#" -gt 0 ]; do
    case "$1" in
        https://*) asset=${1##*/} ;;
        -o) shift; dest=$1 ;;
    esac
    shift
done
cp "$VC_TEST_ASSETS/$asset" "$dest"
MOCK
chmod +x "$root/tools/curl"
export VC_TEST_ASSETS="$root/assets" VIDEOCALLS_BIN_DIR="$root/bin"
PATH="$root/tools:$PATH" sh install.sh v0.1.0
[ "$("$root/bin/videocalls" version)" = "videocalls 0.1.0" ]
printf 'corrupted\n' >> "$root/assets/$asset"
if PATH="$root/tools:$PATH" sh install.sh v0.1.0; then
    printf '%s\n' 'Installer accepted a corrupt download' >&2
    exit 1
fi
[ "$("$root/bin/videocalls" version)" = "videocalls 0.1.0" ]
