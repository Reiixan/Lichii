# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

"""Player-facing labels for release-binaries. Tags remain the updater's identity."""

import json
import os
import re
import subprocess
import sys
from datetime import datetime


STABLE_TITLE = re.compile(r"Lichii ([0-9]{4}\.(?:0[1-9]|1[012]))\.([1-9][0-9]*)")
LEGACY_TITLE = re.compile(r"(?:Lichii|Eglantine) .+ build [0-9]+ \([0-9a-f]{7}\)")


def stable_label(number, month, releases):
    ordinals = []
    newest = 0
    for release in releases:
        tag = release["tag_name"]
        if not re.fullmatch(r"build-[1-9][0-9]*", tag) or release["draft"]:
            continue
        newest = max(newest, int(tag.removeprefix("build-")))
        title = release["name"] or ""
        match = STABLE_TITLE.fullmatch(title)
        if tag == f"build-{number}":
            return title if match else ""
        if match:
            if match[1] == month:
                ordinals.append(int(match[2]))
        elif not LEGACY_TITLE.fullmatch(title):
            return ""
    if newest >= int(number) or sorted(ordinals) != list(range(1, len(ordinals) + 1)):
        return ""
    return f"Lichii {month}.{len(ordinals) + 1}"


def api(path, *args):
    endpoint = f"repos/{os.environ['GITHUB_REPOSITORY']}/{path}"
    return json.loads(subprocess.check_output(["gh", "api", endpoint, *args]))


def build_label():
    number = os.environ["GITHUB_RUN_NUMBER"]
    if os.environ["GITHUB_EVENT_NAME"] != "workflow_dispatch":
        return "", ""
    if os.environ["PUBLISH_RELEASE"] == "false":
        return f"Test build {number}", ""
    if os.environ["PUBLISH_RELEASE"] != "true" or os.environ["GITHUB_REF"] != "refs/heads/nx2":
        return "", ""

    run = api(f"actions/runs/{os.environ['GITHUB_RUN_ID']}")
    started = datetime.strptime(run["created_at"], "%Y-%m-%dT%H:%M:%SZ")
    if os.environ["NIGHTLY"] == "true":
        return (f"Nightly · {started.day} {started:%b %Y · %H:%M UTC}",
                f"{started:%Y-%m-%d %H:%M UTC}")

    if os.environ["NIGHTLY"] != "false":
        return "", ""
    pages = api("releases?per_page=100", "--paginate", "--slurp")
    if not pages or not all(isinstance(page, list) for page in pages):
        return "", ""
    releases = (release for page in pages for release in page)
    return stable_label(number, f"{started:%Y.%m}", releases), ""


if __name__ == "__main__":
    try:
        label, built = build_label()
    except (KeyError, TypeError, ValueError, subprocess.CalledProcessError):
        print("::warning::No reliable build metadata; keeping the original identity", file=sys.stderr)
        label, built = "", ""
    print(f"label={label}")
    print(f"built={built}")
