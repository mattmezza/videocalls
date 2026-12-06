#!/bin/sh
set -eu
version=${1:?release version}
arch=${2:?Linux architecture}
tag=videocalls-build:$arch
docker build --build-arg VERSION="$version" -t "$tag" .
container=$(docker create "$tag" version)
trap 'docker rm -v "$container" >/dev/null' EXIT
mkdir -p dist
asset=dist/videocalls-linux-$arch
docker cp "$container:/usr/local/bin/videocalls" "$asset"
chmod 755 "$asset"
case "$arch" in
    amd64) readelf -h "$asset" | grep -q 'X86-64' ;;
    arm64) readelf -h "$asset" | grep -q 'AArch64' ;;
    *) exit 2 ;;
esac
if readelf -l "$asset" | grep -q INTERP || readelf -d "$asset" | grep -q '(NEEDED)'; then
    printf '%s\n' 'The binary depends on a dynamic loader or runtime library.' >&2
    exit 1
fi
[ "$("./$asset" version)" = "videocalls $version" ]
docker start -a "$container"
