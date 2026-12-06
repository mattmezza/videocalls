#!/bin/sh
set -eu
tag=${1:-}
if ! printf '%s\n' "$tag" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$'; then
    printf '%s\n' 'Usage: make release name=v0.1.0' >&2
    exit 2
fi
repo=mattmezza/videocalls
if [ -n "$(git status --porcelain)" ]; then
    printf '%s\n' 'Commit the release changes first.' >&2
    exit 1
fi
if gh release view "$tag" --repo "$repo" >/dev/null 2>&1; then
    printf 'Release %s already exists.\n' "$tag"
    exit 0
fi
git verify-commit HEAD
head=$(git rev-parse HEAD)
remote=$(gh api "repos/$repo/git/ref/heads/main" --jq .object.sha)
if [ "$head" != "$remote" ]; then
    printf '%s\n' 'The intended release commit must be published on GitHub main.' >&2
    exit 1
fi
if git show-ref --verify --quiet "refs/tags/$tag"; then
    git tag -v "$tag"
    [ "$(git rev-parse "$tag^{}")" = "$head" ]
else
    git tag -s "$tag" -m "videocalls $tag"
fi
git push origin "refs/tags/$tag"
gh release create "$tag" --repo "$repo" --verify-tag --generate-notes --title "videocalls $tag"
