#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Create or check a private smoke-test manifest against inventory_games.py output."""

import argparse
import json
import os
from pathlib import Path
import re


PROGRESS = ("boot", "correct_frame", "menu", "playable")
CHECKS = (*PROGRESS, "clean_exit", "second_start")


def template(inventory):
    rows = []
    for game in inventory:
        if game["errors"]:
            raise ValueError("resolve inventory errors before recording coverage")
        for archive in game["packages"]:
            contents = [{key: item[key] for key in ("title_id", "kind", "version")}
                        for item in archive["packages"]]
            if not contents:
                raise ValueError("empty package table")
            reason = ("not tested" if any(item["kind"] == 0 for item in contents)
                      else "no base in package; launchability unverified")
            rows.append({"source": "nup", "contents": contents, "blocked": reason})
        for program in game["programs"]:
            rows.append({"source": "npdm", "contents": [{"title_id": program["title_id"]}],
                         "blocked": "extracted layout and update unverified"})
    if not rows:
        raise ValueError("no title candidates")
    for index, row in enumerate(rows):
        row.update(index=index, edition=None, checks=dict.fromkeys(CHECKS), evidence=[])
    return rows


def check(inventory, rows):
    for expected, row in zip(template(inventory), rows, strict=True):
        if (not isinstance(row, dict) or row.keys() != expected.keys()
                or any(row[key] != expected[key] for key in ("index", "contents", "source"))):
            raise ValueError("coverage does not match inventory")
        checks = row["checks"]
        if (not isinstance(checks, dict) or checks.keys() != set(CHECKS)
                or any(v is not None and type(v) is not bool for v in checks.values())):
            raise ValueError("expected true, false or null for each check")
        if row["edition"] not in (None, "switch1", "switch2"):
            raise ValueError("unknown edition")
        evidence = row["evidence"]
        if (not isinstance(evidence, list)
                or any(not isinstance(ref, str) or not re.fullmatch(r"[\w-]+", ref)
                       for ref in evidence)
                or len(evidence) != len(set(evidence))):
            raise ValueError("expected distinct local session IDs")
        if any(v is not None for v in checks.values()) and not evidence:
            raise ValueError("missing session evidence")
        if checks["boot"] and not row["edition"]:
            raise ValueError("boot requires a verified edition")
        if any(checks[name] and not checks[prev] for prev, name in zip(PROGRESS, PROGRESS[1:])):
            raise ValueError("missing earlier visual checkpoint")
        if checks["second_start"] and not (checks["boot"] and checks["clean_exit"]
                                          and len(evidence) >= 2):
            raise ValueError("second start requires a clean exit and two sessions")
        if not isinstance(row["blocked"], str) or bool(row["blocked"].strip()) == all(checks.values()):
            raise ValueError("provide a reason only for incomplete smoke records")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inventory", type=Path)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--create", type=Path)
    action.add_argument("--check", type=Path)
    args = parser.parse_args()
    inventory = json.loads(args.inventory.read_bytes())
    if args.create:
        rows = template(inventory)
        os.umask(0o077)
        with args.create.open("x") as output:
            json.dump(rows, output, indent=2)
    else:
        check(inventory, json.loads(args.check.read_bytes()))


if __name__ == "__main__":
    main()
