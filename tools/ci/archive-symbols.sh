#!/usr/bin/env bash
# Adds a stable build's symbols to the unpublished "symbols" draft release, one
# symbols-<tag>-<platform>-<program ID>.zip per platform. Never publishes the draft.
#
# usage: archive-symbols.sh <build tag> <commit> <directory of downloaded symbols artifacts>
set -euo pipefail

tag=$1 commit=$2 directory=$3
repo=${GITHUB_REPOSITORY:?}
draft=symbols

tmp_dir=$(mktemp -d)
trap 'rm -rf "$tmp_dir"' EXIT

for artifact in "$directory"/symbols-*-"$commit"-*/; do
    name=$(basename "$artifact")
    name=${name#symbols-}
    (cd "$artifact" && zip -q "$tmp_dir/symbols-$tag-${name/-$commit/}.zip" ./*)
done

state=$(gh api --paginate "repos/$repo/releases?per_page=100" \
    --jq ".[] | select(.tag_name == \"$draft\") | .draft")
if [ -z "$state" ]; then
    gh release create "$draft" --repo "$repo" --draft --prerelease --latest=false \
        --title "Symbols of stable builds (keep as draft)" \
        --notes "For tools/nx2/symbolize.py. Not for players: do not publish. See docs/nx2/symbols.md."
elif [ "$state" != true ]; then
    echo "::error::The $draft release is not a draft: refusing to add files players would see" >&2
    exit 1
fi
gh release upload "$draft" "$tmp_dir"/*.zip --repo "$repo" --clobber
