#!/usr/bin/env bash
# Decides whether the nightly job, every 4 hours, starts a nightly build of a branch. It builds
# whenever the branch moved, or once per UTC day even if the branch is unchanged so each UTC day
# gets its own fresh nightly release. It skips when today's nightly notes already name the branch
# head (publish-nightly.sh writes them last), when a publishing nightly run of that head is queued
# or running, or when a non-cancelled publishing run of that head already ran on the current UTC
# day (a same-day failure waits for the next branch commit, the next UTC day, or a manual force,
# unless /releases/tags/nightly is missing while archived nightly-YYYY-MM-DD releases exist, in
# which case unattended scheduling recovers the missing endpoint on the next check).
# Cancelled runs and test runs that do not publish never block.
#
# usage: nightly-check.sh <branch> [force]
# Prints sha=<head> and dispatch=true|false, for $GITHUB_OUTPUT, and the reason on stderr.
set -euo pipefail

branch=$1 force=${2:-false}
repo=${GITHUB_REPOSITORY:?}
today=${NIGHTLY_TODAY:-$(date -u +%Y-%m-%d)}

if [[ ! "$today" =~ ^[0-9]{4}-[0-9]{2}-[0-9]{2}$ ]]; then
    echo "::error::'$today' is not a YYYY-MM-DD UTC date" >&2
    exit 1
fi

err_file=$(mktemp)
trap 'rm -f "$err_file"' EXIT

decision() {
    echo "dispatch=$1"
    echo "$2" | tee -a "${GITHUB_STEP_SUMMARY:-/dev/null}" >&2
    exit 0
}

head=$(gh api "repos/$repo/commits/$branch" --jq .sha)
echo "sha=$head"
if [ "$force" = true ]; then
    decision true "Manual build requested for $branch at $head."
fi

nightly_missing=false
notes=""
if notes=$(gh api "repos/$repo/releases/tags/nightly" --jq '.body // ""' 2>"$err_file"); then
    :
elif grep -qE 'HTTP 404|Not Found' "$err_file"; then
    notes=""
    nightly_missing=true
else
    cat "$err_file" >&2
    exit 1
fi

published_sha=""
if [[ "$notes" =~ (^|[^0-9A-Za-z])([0-9a-f]{40})([^0-9A-Za-z]|$) ]]; then
    published_sha=${BASH_REMATCH[2]}
fi
published_day=""
if [[ "$notes" =~ built[[:space:]]+([0-9]{4}-[0-9]{2}-[0-9]{2})[[:space:]]+[0-9]{2}:[0-9]{2}[[:space:]]+UTC ]]; then
    published_day=${BASH_REMATCH[1]}
fi

if [ "$published_sha" = "$head" ] && [ -n "$published_day" ] && ! [[ "$published_day" < "$today" ]]; then
    decision false "Skipped: the nightly for $today is already $branch at $head."
fi

export NIGHTLY_TITLE="release-binaries nightly $head"
export NIGHTLY_TODAY="$today"
runs=$(gh run list --repo "$repo" --workflow release-binaries.yml --branch "$branch" \
    --event workflow_dispatch --limit 100 --json displayTitle,status,conclusion,url,createdAt)

active=$(jq -r '
    [.[]
      | select(.displayTitle == env.NIGHTLY_TITLE)
      | select(.status != "completed")][0] // empty
    | "\(.status): \(.url)"
' <<< "$runs")
if [ -n "$active" ]; then
    decision false "Skipped: nightly for $head is already $active"
fi

if [ "$nightly_missing" = true ]; then
    has_archived=$(gh api --paginate --slurp "repos/$repo/releases?per_page=100" \
        | jq -r '[.[][] | select(.draft == false and ((.tag_name // "") | test("^nightly-[0-9]{4}-[0-9]{2}-[0-9]{2}")))] | length > 0')
    if [ "$has_archived" = true ]; then
        decision true "Recovery: nightly release is missing while archived nightly releases exist; rebuilding $branch at $head."
    fi
fi

same_day=$(jq -r '
    [.[]
      | select(.displayTitle == env.NIGHTLY_TITLE)
      | select(.status == "completed" and .conclusion != "cancelled")
      | select((.createdAt // "")[0:10] >= env.NIGHTLY_TODAY)][0] // empty
    | "\(.conclusion): \(.url)"
' <<< "$runs")
if [ -n "$same_day" ]; then
    decision false "Skipped: existing nightly for $head on $today, $same_day"
fi

if [ "$published_sha" = "$head" ]; then
    decision true "No nightly published yet for $today; refreshing $branch at $head."
fi
decision true "$branch moved to $head since the last nightly."
