#!/usr/bin/env bash
# Publishes one visible nightly pre-release per UTC day while keeping the "nightly" tag as the
# current day's endpoint for installed updaters and permanent download URLs.
# - Same UTC day: updates today's "nightly" pre-release in place (staged .next upload -> swap ->
#   drop stale assets -> move tag -> edit metadata).
# - New UTC day (or first publish): stages the new release as a private draft with all assets first
#   so a failed upload leaves the published nightly untouched, archives the previous day's release
#   under nightly-YYYY-MM-DD (keeping its assets and rewriting its download links), then moves the
#   "nightly" tag and publishes the staged draft as the new day's pre-release. If publishing the
#   draft fails after archiving, verifies the draft state and rolls the previous release back to
#   "nightly" so clients are not left with a persistent 404.
# Never marks a nightly latest and never touches build-N stable releases.
#
# usage: publish-nightly.sh <commit> <title> <notes file> <file>...
set -euo pipefail

commit=$1 title=$2 notes=$3
shift 3
repo=${GITHUB_REPOSITORY:?}
tag=nightly
staging_tag=nightly-staging
retry_delay=${NIGHTLY_RETRY_DELAY:-2}

if [[ ! "$commit" =~ ^[0-9a-f]{40}$ ]]; then
    echo "::error::'$commit' is not a full commit SHA" >&2
    exit 1
fi
if [ "$#" -lt 1 ]; then
    echo "::error::At least one release file is required" >&2
    exit 1
fi

notes_body=$(cat "$notes")
if ! grep -qF -- "$commit" <<< "$notes_body"; then
    echo "::error::The notes must name $commit: the update checker reads the nightly's commit from them" >&2
    exit 1
fi
if [[ "$notes_body" =~ built[[:space:]]+([0-9]{4}-[0-9]{2}-[0-9]{2})[[:space:]]+[0-9]{2}:[0-9]{2}[[:space:]]+UTC ]]; then
    build_day=${BASH_REMATCH[1]}
else
    echo "::error::The notes must name the UTC build timestamp (built YYYY-MM-DD HH:MM UTC)" >&2
    exit 1
fi

tmp_dir=$(mktemp -d)
staging_active=false
published=false
archived=false
archive_tag=""
prev_id=""
prev_commit=""
prev_body=""

list_releases() {
    gh api --paginate --slurp "repos/$repo/releases?per_page=100"
}

cleanup_staging_drafts() {
    local ids id
    ids=$(list_releases 2>/dev/null \
        | STAGING_TAG="$staging_tag" jq -r '.[][] | select(.draft == true and .tag_name == env.STAGING_TAG) | .id' 2>/dev/null || true)
    for id in $ids; do
        gh api --method DELETE "repos/$repo/releases/$id" > /dev/null 2>&1 || true
    done
}

cleanup() {
    rm -rf "$tmp_dir"
    if [ "$staging_active" = true ] && [ "$published" != true ]; then
        cleanup_staging_drafts
    fi
}
trap cleanup EXIT

fetch_release_by_tag() {
    local target_tag=$1 err="$tmp_dir/release.err" out
    if out=$(gh api "repos/$repo/releases/tags/$target_tag" 2>"$err"); then
        printf '%s\n' "$out"
        return 0
    fi
    if grep -qE 'HTTP 404|Not Found' "$err"; then
        return 44
    fi
    cat "$err" >&2
    return 1
}

tag_exists() {
    local target_tag=$1 err="$tmp_dir/tag-check.err"
    if gh api "repos/$repo/git/ref/tags/$target_tag" > /dev/null 2>"$err"; then
        return 0
    fi
    if grep -qE 'HTTP 404|Not Found' "$err"; then
        return 44
    fi
    cat "$err" >&2
    return 1
}

create_tag() {
    local target_tag=$1 target_sha=$2
    gh api --method POST "repos/$repo/git/refs" \
        -f "ref=refs/tags/$target_tag" -f "sha=$target_sha" > /dev/null
}

move_tag() {
    local target_tag=$1 target_sha=$2 err="$tmp_dir/tag.err"
    if gh api "repos/$repo/git/ref/tags/$target_tag" > /dev/null 2>"$err"; then
        gh api --method PATCH "repos/$repo/git/refs/tags/$target_tag" \
            -f "sha=$target_sha" -F force=true > /dev/null
    elif grep -qE 'HTTP 404|Not Found' "$err"; then
        create_tag "$target_tag" "$target_sha"
    else
        cat "$err" >&2
        return 1
    fi
}

patch_release() {
    local id=$1 payload=$2
    gh api --method PATCH "repos/$repo/releases/$id" --input - <<< "$payload" > /dev/null
}

retry() {
    local attempts=$1 attempt=1
    shift
    while true; do
        if "$@"; then
            return 0
        fi
        if [ "$attempt" -ge "$attempts" ]; then
            return 1
        fi
        attempt=$((attempt + 1))
        if [ "$retry_delay" != 0 ]; then
            sleep "$retry_delay"
        fi
    done
}

rollback_archive() {
    echo "::warning::Publishing new $tag release failed after archiving $prev_day; restoring $tag to release $prev_id" >&2
    local restore_payload current_ref_sha ref_ok=false
    restore_payload=$(jq -n \
        --arg tag "$tag" \
        --arg body "$prev_body" \
        '{tag_name: $tag, body: $body, prerelease: true, make_latest: "false"}')

    current_ref_sha=$(gh api "repos/$repo/git/ref/tags/$tag" --jq '.object.sha' 2>/dev/null || true)
    if [ "$current_ref_sha" = "$prev_commit" ]; then
        ref_ok=true
    elif retry 3 move_tag "$tag" "$prev_commit"; then
        ref_ok=true
    fi

    if [ "$ref_ok" = true ] && retry 3 patch_release "$prev_id" "$restore_payload"; then
        gh api --method DELETE "repos/$repo/git/refs/tags/$archive_tag" > /dev/null 2>&1 || true
    fi
}

extract_release_day() {
    local json=$1 body day
    body=$(jq -r '.body // ""' <<< "$json")
    if [[ "$body" =~ built[[:space:]]+([0-9]{4}-[0-9]{2}-[0-9]{2})[[:space:]]+[0-9]{2}:[0-9]{2}[[:space:]]+UTC ]]; then
        printf '%s\n' "${BASH_REMATCH[1]}"
        return 0
    fi
    day=$(jq -r '
        ([.assets[]? | select((.name // "") | endswith(".next") | not) | .updated_at // empty] | sort | last)
        // .updated_at // .created_at // .published_at // empty
    ' <<< "$json")
    if [[ "$day" =~ ^([0-9]{4}-[0-9]{2}-[0-9]{2}) ]]; then
        printf '%s\n' "${BASH_REMATCH[1]}"
        return 0
    fi
    echo "::error::Cannot determine UTC build day of existing $tag release" >&2
    return 1
}

extract_release_commit() {
    local json=$1 body target tag_sha
    body=$(jq -r '.body // ""' <<< "$json")
    if [[ "$body" =~ (^|[^0-9A-Za-z])([0-9a-f]{40})([^0-9A-Za-z]|$) ]]; then
        printf '%s\n' "${BASH_REMATCH[2]}"
        return 0
    fi
    if tag_sha=$(gh api "repos/$repo/git/ref/tags/$tag" --jq '.object.sha' 2>/dev/null); then
        if [[ "$tag_sha" =~ ^[0-9a-f]{40}$ ]]; then
            printf '%s\n' "$tag_sha"
            return 0
        fi
    fi
    target=$(jq -r '.target_commitish // ""' <<< "$json")
    if [[ "$target" =~ ^[0-9a-f]{40}$ ]]; then
        printf '%s\n' "$target"
        return 0
    fi
    echo "::error::Cannot determine commit SHA of existing $tag release" >&2
    return 1
}

existing_json=""
rc=0
existing_json=$(fetch_release_by_tag "$tag") || rc=$?
if [ "$rc" -ne 0 ] && [ "$rc" -ne 44 ]; then
    exit "$rc"
fi

# Clean up any staging draft left behind by an earlier interrupted rollover.
cleanup_staging_drafts

if [ -n "$existing_json" ]; then
    prev_id=$(jq -r '.id' <<< "$existing_json")
    prev_day=$(extract_release_day "$existing_json")

    if [[ "$build_day" < "$prev_day" ]]; then
        echo "::error::Current $tag release is already for $prev_day, newer than $build_day. Start a new nightly run instead of retrying an older day." >&2
        exit 1
    fi

    if [ "$prev_day" = "$build_day" ]; then
        # Same UTC day: update today's single nightly release in place.
        # Upload under staged names first so a failed upload leaves every published file intact.
        assets() {
            gh api "repos/$repo/releases/tags/$tag" --jq '.assets[] | "\(.id) \(.name)"'
        }
        staged=.next
        while read -r asset_id name; do
            if [ -n "$asset_id" ] && [[ "$name" == *"$staged" ]]; then
                gh api --method DELETE "repos/$repo/releases/assets/$asset_id" > /dev/null
            fi
        done < <(assets)

        stage="$tmp_dir/stage"
        mkdir -p "$stage"
        for file in "$@"; do
            ln -s "$(realpath "$file")" "$stage/$(basename "$file")$staged"
        done
        gh release upload "$tag" "$stage"/* --repo "$repo"

        # Swap each staged file in for the current one, and drop files the build no longer makes.
        current=$(assets)
        keep=$(for file in "$@"; do basename "$file"; done)
        while read -r asset_id name; do
            [ -z "$asset_id" ] && continue
            if [[ "$name" == *"$staged" ]]; then
                target_name=${name%"$staged"}
                old_id=$(awk -v target="$target_name" '$2 == target {print $1}' <<< "$current")
                if [ -n "$old_id" ]; then
                    gh api --method DELETE "repos/$repo/releases/assets/$old_id" > /dev/null
                fi
                gh api --method PATCH "repos/$repo/releases/assets/$asset_id" \
                    -f "name=$target_name" > /dev/null
            elif ! grep -qxF -- "$name" <<< "$keep"; then
                gh api --method DELETE "repos/$repo/releases/assets/$asset_id" > /dev/null
            fi
        done <<< "$current"

        move_tag "$tag" "$commit"
        edit_payload=$(jq -n \
            --arg name "$title" \
            --rawfile body "$notes" \
            '{name: $name, body: $body, prerelease: true, make_latest: "false"}')
        patch_release "$prev_id" "$edit_payload"
        echo "Updated the $tag pre-release for $build_day with $commit"
        exit 0
    fi
else
    # When nightly is missing (e.g. recovery after a hard kill), refuse an older-day retry than
    # the newest archived daily release.
    newest_archived_day=$(list_releases \
        | jq -r '[.[][] | select(.draft == false) | .tag_name // "" | capture("^nightly-(?<day>[0-9]{4}-[0-9]{2}-[0-9]{2})(?:-[0-9]+)?$").day] | sort | last // empty')
    if [ -n "$newest_archived_day" ] && [[ "$build_day" < "$newest_archived_day" ]]; then
        echo "::error::Archived nightly $newest_archived_day is newer than $build_day. Start a new nightly run instead of retrying an older day." >&2
        exit 1
    fi
fi

# New UTC day rollover or first publish: upload all assets into a private draft first so the
# current published nightly stays intact until every upload has succeeded.
staging_active=true
gh release create "$staging_tag" "$@" --repo "$repo" \
    --draft --prerelease --latest=false \
    --target "$commit" --title "$title" --notes-file "$notes" > /dev/null

draft_id=$(list_releases \
    | STAGING_TAG="$staging_tag" jq -r '[.[][] | select(.draft == true and .tag_name == env.STAGING_TAG)] | sort_by(.id) | last | .id // empty')
if [ -z "$draft_id" ]; then
    echo "::error::Created staging draft release but could not locate its id" >&2
    exit 1
fi

if [ -n "$existing_json" ]; then
    prev_commit=$(extract_release_commit "$existing_json")
    prev_body=$(jq -r '.body // ""' <<< "$existing_json")

    # Drop any leftover .next staged files from an earlier interrupted same-day update before freezing.
    canonical_assets=$(jq -r '.assets[]? | select((.name // "") | endswith(".next") | not) | .name' <<< "$existing_json")
    while read -r asset_id name; do
        if [ -n "$asset_id" ] && [[ "$name" == *.next ]]; then
            base_name=${name%.next}
            if ! grep -qxF -- "$base_name" <<< "$canonical_assets"; then
                echo "::warning::Archived $prev_day nightly was missing canonical $base_name while cleaning leftover $name" >&2
            fi
            gh api --method DELETE "repos/$repo/releases/assets/$asset_id" > /dev/null
        fi
    done < <(jq -r '.assets[]? | "\(.id) \(.name)"' <<< "$existing_json")

    archive_tag="nightly-$prev_day"
    suffix=2
    while true; do
        rc=0
        fetch_release_by_tag "$archive_tag" > /dev/null || rc=$?
        if [ "$rc" -eq 0 ]; then
            archive_tag="nightly-$prev_day-$suffix"
            suffix=$((suffix + 1))
            continue
        elif [ "$rc" -ne 44 ]; then
            exit "$rc"
        fi

        rc=0
        tag_exists "$archive_tag" || rc=$?
        if [ "$rc" -eq 0 ]; then
            archive_tag="nightly-$prev_day-$suffix"
            suffix=$((suffix + 1))
            continue
        elif [ "$rc" -ne 44 ]; then
            exit "$rc"
        fi
        break
    done

    create_tag "$archive_tag" "$prev_commit"
    archived_payload=$(jq -n \
        --arg tag "$archive_tag" \
        --arg body "$prev_body" \
        '{
            tag_name: $tag,
            body: ($body | gsub("/releases/download/nightly/"; "/releases/download/" + $tag + "/")),
            prerelease: true,
            make_latest: "false"
        }')
    patch_release "$prev_id" "$archived_payload"
    archived=true
fi

publish_payload=$(jq -n \
    --arg tag "$tag" \
    --arg target "$commit" \
    --arg name "$title" \
    --rawfile body "$notes" \
    '{
        tag_name: $tag,
        target_commitish: $target,
        name: $name,
        body: $body,
        draft: false,
        prerelease: true,
        make_latest: "false"
    }')

if ! retry 3 move_tag "$tag" "$commit" || ! retry 3 patch_release "$draft_id" "$publish_payload"; then
    draft_state=$(gh api "repos/$repo/releases/$draft_id" --jq '.draft' 2>/dev/null || echo unknown)
    if [ "$draft_state" = false ]; then
        echo "::warning::Publish of $tag reported an error but release $draft_id is already published" >&2
        retry 3 move_tag "$tag" "$commit" || true
        published=true
    else
        if [ "$archived" = true ]; then
            rollback_archive
        fi
        exit 1
    fi
fi
published=true

if [ -n "$archive_tag" ]; then
    echo "Archived $prev_day nightly as $archive_tag and published new $tag pre-release for $build_day at $commit"
else
    echo "Published new $tag pre-release for $build_day at $commit"
fi
