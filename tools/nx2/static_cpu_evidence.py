#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check a private {"runs": [...]} manifest against single-boot StaticCPU logs.

Each row identifies game (one slug across ports/editions), program_id, version,
run_id, build_sha (full Git SHA), binary_sha256, settings_sha256 (including host
and initial state, excluding the static switch), workload, cache (cold/warm),
mode (baseline/static), log (relative path), log_sha256, boots, exit_code,
scene, scene_sha256 (local checkpoint evidence), scene_verified and optionally
boot_ms. Each static row names a baseline_id with the same cache condition.

The host must verify these facts, including the single boot for CLI logs and
visual equivalence to the named baseline. Never infer a scene from frame counts
or digest equality. Use one edition per game and at least two independent static
runs, one cold. Exit 0: 12 games across both generations with no gaps; 1: gaps;
2: invalid input. Only the numeric report is intended to leave the host.

Per run, executed counts distinct main blocks entered, not dynamic frequency.
jit_compiled counts runtime emissions (including replacements), invalidations
counts main evictions, and cache_clears covers the whole shared cache. These
are the last cumulative snapshot, not sums. native_bytes is emitted code size,
not the total cache footprint.
"""

import argparse
import hashlib
import json
import re
from collections import Counter, defaultdict
from pathlib import Path

PREP = ("text_bytes", "planned", "compiled", "guest_instructions", "native_bytes", "prepare_us")
EXEC = ("executed", "jit_compiled", "invalidations", "cache_clears")
RECORD = re.compile(r"\[\s*\d+\.\d+\] \S+ <\w+> .+:\d+:\S+: StaticCPU (.+)")
FAILURES = ("Emulation thread failed to stop", "exiting without emulation cleanup",
            "Closing Lichii: the GPU", "Host crash:", "exit watchdog", "SIGTERM:",
            "PC trial refused", "Device lost", "VK_ERROR_DEVICE_LOST",
            "Restarted by the game:", "ExecuteProgram: program index",
            "Reloading disk shader cache for ", "Failed to find program id for ROM!")


class Gap(ValueError):
    pass


def require(ok, reason):
    if not ok:
        raise Gap(reason)


def unique_object(pairs):
    obj = dict(pairs)
    require(len(obj) == len(pairs), "duplicate JSON key")
    return obj


def text(row, key):
    value = row.get(key)
    return value.strip() if isinstance(value, str) else ""


def count(row, key):
    value = row.get(key)
    require(type(value) is int and 0 <= value < 2**64, f"missing or invalid {key}")
    return value


def record_event(event, pid, modules, started):
    require(isinstance(event, dict) and text(event, "program_id").upper() == pid,
            "wrong StaticCPU program")
    name = text(event, "module")
    base = text(event, "base")
    require(name and re.fullmatch(r"0x[0-9a-fA-F]{1,16}", base), "invalid module identity")
    address = int(base, 16)
    if event.get("event") == "compiled":
        require(not started and count(event, "executed") == 0, "late preparation")
        require(name not in modules and all(m["base"] != address for m in modules.values()),
                "duplicate module or cache")
        prep = {key: count(event, key) for key in PREP}
        compiled = prep["compiled"]
        require(compiled <= prep["planned"] <= prep["text_bytes"] // 4
                and compiled <= prep["guest_instructions"] and compiled <= prep["native_bytes"],
                "impossible preparation counts")
        modules[name] = dict(prep, base=address)
        return False
    require(event.get("event") == "execution", "unknown StaticCPU event")
    require(name in modules and modules[name]["base"] == address, "unmatched execution")
    module = modules[name]
    snapshot = {key: count(event, key) for key in EXEC}
    require(snapshot["executed"] <= module["compiled"]
            and all(value >= module.get(key, 0) for key, value in snapshot.items()),
            "impossible or decreasing execution counts")
    module.update(snapshot)
    return True


def check_log(path, run, pid, result):
    digest = hashlib.sha256()
    modules = {}
    started = False
    loads = boots = versions = 0
    expected = ("true", "1") if run["mode"] == "static" else ("false", "0")
    mode_matches = True
    booted = False
    with path.open("rb") as log:
        for raw in log:
            digest.update(raw)
            line = raw.decode(errors="replace").strip()
            require(not any(marker in line for marker in FAILURES), "failed session")
            if match := re.search(r"\bLoading .* \(([a-fA-F0-9]{16})\) \.\.\.$", line):
                booted = True
                loads += 1
                require(loads == 1 and match[1].upper() == pid, "wrong or repeated core load")
            if "Booting game:" in line or "Now running:" in line:
                booted = True
                boots += int("Booting game:" in line)
                parts = re.split(r"(?:Booting game|Now running):\s*", line)[-1].split(" | ")
                require(boots <= 1 and parts[0].upper() == pid, "wrong or repeated boot")
                require(len(parts) == 1 or parts[-1] == run["version"], "wrong game version")
            if match := re.search(r"(?:for ProgramID 0x|Control data for )([a-fA-F0-9]{16})", line):
                require(match[1].upper() == pid, "wrong loader program")
            if match := re.search(r"\bstatic_cpu[:=]\s*(\S+)", line):
                mode_matches = match[1].lower() in expected
            if "Lichii Version:" in line or ("Release: " in line and " | " in line):
                versions += int("Lichii Version:" in line)
                require(versions <= 1, "repeated build header")
                label = line.rsplit(" | ", 1)[-1]
                dev = re.fullmatch(r"(.+)-([0-9a-fA-F]{7,40})-\1", label)
                if dev:
                    label = dev[2]
                elif "Release: " not in line and not re.search(r"-build-\d+$", label):
                    label = label.rsplit("-", 1)[-1]
                if re.fullmatch(r"[0-9a-fA-F]{7,40}", label):
                    require(run["build_sha"].lower().startswith(label.lower()), "wrong build")
            if re.search(r"\bStaticCPU(?:\s|$)", line):
                booted = True
                require(run["mode"] == "static", "StaticCPU in baseline")
                match = RECORD.fullmatch(line)
                require(match, "malformed StaticCPU record")
                try:
                    event = json.loads(match[1], object_pairs_hook=unique_object)
                except (ValueError, RecursionError):
                    raise Gap("malformed StaticCPU record") from None
                started = record_event(event, pid, modules, started)
            if booted:
                require(mode_matches, "wrong static CPU mode")
    require(mode_matches, "wrong static CPU mode")
    require(path.stat().st_size and digest.hexdigest() == run["log_sha256"].lower(),
            "empty or changed log")
    if run["mode"] == "static":
        require("main" in modules, "no application preparation")
        main = modules["main"]
        result.update({key: main.get(key) for key in PREP + EXEC})
        result["excluded_modules"] = len(modules) - 1
        require(main["compiled"] > 0, "no compiled application blocks")
        require(main.get("executed"), "no static application execution")


def check_run(root, run, pid, result):
    for key in ("game", "version", "run_id", "workload", "scene", "log"):
        require(text(run, key), f"missing {key}")
    for key in ("build_sha", "binary_sha256", "settings_sha256", "log_sha256", "scene_sha256"):
        size = 40 if key == "build_sha" else 64
        require(re.fullmatch(rf"[a-fA-F0-9]{{{size}}}", text(run, key))
                and int(run[key], 16) != 0,
                f"missing or invalid {key}")
    require(count(run, "boots") == 1 and count(run, "exit_code") == 0, "failed or repeated boot")
    require(run.get("mode") in ("baseline", "static"), "invalid mode")
    require(run.get("cache") in ("cold", "warm"), "unknown cache condition")
    result.update(mode=run["mode"], cache=run["cache"],
                  boot_ms=count(run, "boot_ms") if "boot_ms" in run else None)
    require(not Path(run["log"]).is_absolute(), "expected relative log path")
    path = (root / run["log"]).resolve()
    require(path.is_relative_to(root) and path.is_file(), "missing local log")
    check_log(path, run, pid, result)
    require(run.get("scene_verified") is True and run["scene"].strip().lower() != "boot",
            "unverified scene")


def check(manifest, root):
    require(isinstance(manifest, dict) and isinstance(manifest.get("runs"), list),
            "expected a runs array")
    runs = manifest["runs"]
    require(all(isinstance(row, dict) for row in runs), "invalid run")
    groups = defaultdict(list)
    for index, row in enumerate(runs):
        pid = text(row, "program_id").upper()
        groups[pid if re.fullmatch(r"0[14][0-9A-F]{14}", pid) else None].append((index, row))

    run_ids = Counter(text(r, "run_id") for r in runs)
    logs = Counter(text(r, "log_sha256").lower() for r in runs)
    builds = {(text(r, "build_sha"), text(r, "binary_sha256")) for r in runs}
    families = defaultdict(set)
    for pid, rows in groups.items():
        if pid:
            families[int(pid, 16) & 0x00FFFFFFFFFFE000].add(pid)
            for _, row in rows:
                families[text(row, "game").casefold()].add(pid)

    games = []
    for pid, rows in groups.items():
        reasons = set()
        results = []
        if not pid or int(pid, 16) & 0x1800 or not int(pid[2:12], 16):
            reasons.add("invalid application or update ID")
        elif len(families[int(pid, 16) & 0x00FFFFFFFFFFE000]) > 1:
            reasons.add("duplicate program family")
        if len(builds) != 1:
            reasons.add("matrix uses different builds")
        for key in ("game", "version", "settings_sha256", "workload", "scene"):
            if len({text(row, key) for _, row in rows}) != 1:
                reasons.add(f"mismatched {key}")
        baselines = {text(r, "run_id"): r.get("cache")
                     for _, r in rows if r.get("mode") == "baseline"}
        static = [r for _, r in rows if r.get("mode") == "static"]
        if len(static) < 2 or not any(r.get("cache") == "cold" for r in static):
            reasons.add("need two static runs including cold")
        for index, row in rows:
            result = {"index": index}
            results.append(result)
            try:
                require(len(families[text(row, "game").casefold()]) <= 1, "duplicate game edition")
                require(run_ids[text(row, "run_id")] == 1, "reused run ID")
                require(logs[text(row, "log_sha256").lower()] == 1, "reused log")
                if row.get("mode") == "static":
                    require(baselines.get(text(row, "baseline_id")) == row.get("cache"),
                            "no matching baseline")
                check_run(root, row, pid, result)
            except Gap as error:
                result["gap"] = str(error)
                reasons.add(str(error))
            except (OSError, ValueError, RuntimeError):
                result["gap"] = "unreadable log"
                reasons.add(result["gap"])
        games.append({"program_id": pid, "status": "gap" if reasons else "pass",
                      "reasons": sorted(reasons), "runs": results})

    passed = [g["program_id"] for g in games if g["status"] == "pass"]
    generations = sorted({pid[:2] for pid in passed})
    ok = len(passed) == len(games) and len(passed) >= 12 and len(generations) == 2
    return {"status": "pass" if ok else "gap", "passing_games": len(passed),
            "generations": generations, "games": games}


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("manifest", type=Path)
    args = parser.parse_args()
    try:
        manifest = json.loads(args.manifest.read_bytes(), object_pairs_hook=unique_object)
        report = check(manifest, args.manifest.resolve().parent)
    except (OSError, ValueError, RuntimeError):
        parser.error("cannot read evidence manifest or invalid JSON structure")
    print(json.dumps(report, indent=2))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
