#!/bin/sh
set -eu

image=${1:?container repository}
tag=${2:?release tag}
artifacts=${3:?image archive directory}

for arch in amd64 arm64; do
    docker image load --input "$artifacts/videocalls-image-$arch.tar"
    local_image=videocalls-build:$arch
    if [ "$(docker image inspect --format '{{.Os}}/{{.Architecture}}' "$local_image")" != "linux/$arch" ]; then
        printf 'Expected a linux/%s archive.\n' "$arch" >&2
        exit 1
    fi
    docker image tag "$local_image" "$image:$tag-$arch"
done

for arch in amd64 arm64; do
    docker image push "$image:$tag-$arch"
done

docker manifest create "$image:$tag" "$image:$tag-amd64" "$image:$tag-arm64"
docker manifest push --purge "$image:$tag"
docker manifest inspect "$image:$tag" | jq -e \
    '[.manifests[].platform | .os + "/" + .architecture] | sort == ["linux/amd64", "linux/arm64"]'
