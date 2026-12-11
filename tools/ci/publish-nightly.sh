#!/usr/bin/env bash
# Publishes the rolling "nightly" pre-release of a commit: its files, then its tag, then its notes.
# A client that reads the new commit from the notes finds the new files, and the release keeps its
# id and download URLs (releases/download/nightly/<file>). Files the build no longer makes are
# deleted. The release is a pre-release and never marked latest, so it never touches the build-N
# releases or GitHub's "latest".
#
# usage: publish-nightly.sh <commit> <title> <notes file> <file>...
set -euo pipefail

commit=$1 title=$2 notes=$3
shift 3
repo=${GITHUB_REPOSITORY:?}
tag=nightly

if [[ ! "$commit" =~ ^[0-9a-f]{40}$ ]]; then
    echo "::error::'$commit' is not a full commit SHA"
    exit 1
fi
if ! grep -qF "$commit" "$notes"; then
    echo "::error::The notes must name $commit: the update checker reads the nightly's commit from them"
    exit 1
fi

move_tag() {
    if gh api "repos/$repo/git/ref/tags/$tag" > /dev/null 2>&1; then
        gh api --method PATCH "repos/$repo/git/refs/tags/$tag" -f "sha=$commit" -F force=true > /dev/null
    else
        gh api --method POST "repos/$repo/git/refs" -f "ref=refs/tags/$tag" -f "sha=$commit" > /dev/null
    fi
}

if ! gh release view "$tag" --repo "$repo" --json tagName > /dev/null 2>&1; then
    move_tag
    gh release create "$tag" "$@" --repo "$repo" --verify-tag --prerelease --latest=false \
        --title "$title" --notes-file "$notes"
    echo "Created the $tag pre-release at $commit"
    exit 0
fi

# Upload under staged names first, so a failed upload leaves every current file in place. Staged
# files an interrupted run left behind are deleted.
assets() {
    gh release view "$tag" --repo "$repo" --json assets --jq '.assets[] | "\(.apiUrl) \(.name)"'
}
staged=.next
assets | while read -r url name; do
    if [[ "$name" == *"$staged" ]]; then
        gh release delete-asset "$tag" "$name" --repo "$repo" --yes
    fi
done
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
for file in "$@"; do
    ln -s "$(realpath "$file")" "$stage/$(basename "$file")$staged"
done
gh release upload "$tag" "$stage"/* --repo "$repo"

# Then swap each staged file in for the current one, and drop the files the build no longer makes.
current=$(assets)
names=$(cut -d' ' -f2- <<< "$current")
keep=$(for file in "$@"; do basename "$file"; done)
while read -r url name; do
    if [[ "$name" == *"$staged" ]]; then
        if grep -qxF -- "${name%"$staged"}" <<< "$names"; then
            gh release delete-asset "$tag" "${name%"$staged"}" --repo "$repo" --yes
        fi
        gh api --method PATCH "repos/$repo/releases/assets/${url##*/}" -f "name=${name%"$staged"}" \
            > /dev/null
    elif [ -n "$name" ] && ! grep -qxF -- "$name" <<< "$keep"; then
        gh release delete-asset "$tag" "$name" --repo "$repo" --yes
    fi
done <<< "$current"
move_tag
gh release edit "$tag" --repo "$repo" --prerelease --latest=false --title "$title" \
    --notes-file "$notes"
echo "Replaced the $tag pre-release with $commit"
