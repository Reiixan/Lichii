#!/usr/bin/env bash
# Creates a UDZO macOS disk image via hdiutil, retrying with exponential backoff only on the
# confirmed transient "hdiutil: create failed - Resource busy" runner error. Deterministic errors
# fail immediately with hdiutil's original exit status; stale or partial DMG files are never left
# behind on failure.
#
# usage: create-dmg.sh <volname> <srcfolder> <output.dmg>
# env:
#   DMG_CREATE_MAX_ATTEMPTS  positive integer total attempts (default: 5)
#   DMG_CREATE_RETRY_DELAY   non-negative integer initial backoff in seconds, doubled each retry (default: 5)
set -euo pipefail

if [ "$#" -ne 3 ]; then
    echo "usage: $0 <volname> <srcfolder> <output.dmg>" >&2
    exit 2
fi

volname=$1
srcfolder=$2
output=$3

max_attempts=${DMG_CREATE_MAX_ATTEMPTS:-5}
delay=${DMG_CREATE_RETRY_DELAY:-5}

if [[ -z "$volname" ]]; then
    echo "::error::Volume name must not be empty" >&2
    exit 2
fi
if [ ! -d "$srcfolder" ]; then
    echo "::error::Source folder '$srcfolder' does not exist or is not a directory" >&2
    exit 2
fi
if [[ -z "$output" || "$output" != *.dmg || "$(basename "$output")" == ".dmg" ]]; then
    echo "::error::Output path '$output' must name a .dmg file" >&2
    exit 2
fi
if [ -d "$output" ] && [ ! -L "$output" ]; then
    echo "::error::Output path '$output' is an existing directory" >&2
    exit 2
fi
if [[ ! "$max_attempts" =~ ^[1-9][0-9]{0,2}$ ]] || [ "$max_attempts" -gt 100 ]; then
    echo "::error::DMG_CREATE_MAX_ATTEMPTS must be an integer between 1 and 100, got '$max_attempts'" >&2
    exit 2
fi
if [[ ! "$delay" =~ ^(0|[1-9][0-9]{0,3})$ ]] || [ "$delay" -gt 3600 ]; then
    echo "::error::DMG_CREATE_RETRY_DELAY must be an integer between 0 and 3600, got '$delay'" >&2
    exit 2
fi

output_dir=$(dirname "$output")
if [ ! -d "$output_dir" ]; then
    echo "::error::Output directory '$output_dir' does not exist" >&2
    exit 2
fi

# Clear any pre-existing stale output before the first attempt so a failure never leaves it behind.
rm -f -- "$output"

work_dir=$(mktemp -d "${output_dir%/}/.create-dmg.XXXXXX")
cleanup() {
    rm -rf "$work_dir"
}
trap cleanup EXIT

attempt=1
while true; do
    attempt_dir="$work_dir/attempt-${attempt}"
    attempt_dmg="$attempt_dir/image.dmg"
    attempt_log="$work_dir/attempt-${attempt}.log"
    mkdir -p "$attempt_dir"
    rm -f -- "$attempt_log"

    rc=0
    hdiutil create -volname "$volname" -srcfolder "$srcfolder" -ov -format UDZO \
        "$attempt_dmg" >"$attempt_log" 2>&1 || rc=$?

    if [ "$rc" -eq 0 ]; then
        if [ -s "$attempt_log" ]; then
            cat "$attempt_log"
        fi
        if [ ! -f "$attempt_dmg" ] || [ ! -s "$attempt_dmg" ]; then
            echo "::error::hdiutil create succeeded but did not produce a non-empty DMG at '$attempt_dmg'" >&2
            rm -rf "$attempt_dir"
            exit 1
        fi
        mv -f -- "$attempt_dmg" "$output"
        exit 0
    fi

    if [ -s "$attempt_log" ]; then
        cat "$attempt_log" >&2
    fi
    is_busy=false
    if grep -Eq '^hdiutil: create failed - Resource busy[[:space:]]*$' "$attempt_log"; then
        is_busy=true
    fi
    rm -rf "$attempt_dir"
    rm -f -- "$attempt_log"

    if [ "$is_busy" != true ]; then
        exit "$rc"
    fi

    if [ "$attempt" -ge "$max_attempts" ]; then
        echo "::error::hdiutil create failed with 'Resource busy' after $max_attempts attempts (exit $rc)" >&2
        exit "$rc"
    fi

    echo "::warning::hdiutil create failed with 'Resource busy' (attempt $attempt/$max_attempts, exit $rc); retrying in ${delay}s" >&2
    if [ "$delay" -gt 0 ]; then
        sleep "$delay"
    fi
    if [ "$delay" -gt 1800 ]; then
        delay=3600
    else
        delay=$((delay * 2))
    fi
    attempt=$((attempt + 1))
done
