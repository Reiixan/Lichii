#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import static_cpu_evidence as evidence

PID = "0100000000010000"
PREP = {"event": "compiled", "module": "main", "base": "0x8000000", "text_bytes": 4096,
        "planned": 24, "compiled": 20, "guest_instructions": 140, "native_bytes": 1000,
        "executed": 0, "prepare_us": 120}
HIT = {"event": "execution", "module": "main", "base": "0x8000000", "executed": 7,
       "jit_compiled": 3, "invalidations": 1, "cache_clears": 0}
PREFIX = "[   1.000000] Core <Info> x.cpp:1:f: StaticCPU "


def sha(data):
    return hashlib.sha256(data).hexdigest()


class StaticEvidenceTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.rows = self.title(PID)

    def write(self, row, *events, extra="", qt=True):
        pid = row["program_id"]
        log = f"private-{row['run_id']}\n"
        if qt:
            log += "Lichii Version: Lichii Development Build | nx2-abcde12345-nx2\n"
            log += f"Booting game: {pid} | private-title | 1.0\n"
        for event in events:
            log += PREFIX + json.dumps({"program_id": pid, **event}) + "\n"
        data = (log + extra).encode()
        (self.root / row["log"]).write_bytes(data)
        row["log_sha256"] = sha(data)

    def title(self, pid):
        rows = []
        for n in range(3):
            name = f"{pid}-{n}"
            row = {"game": f"private-{pid}", "run_id": name, "version": "1.0", "program_id": pid,
                   "build_sha": "abcde12345" * 4, "binary_sha256": sha(b"binary"),
                   "settings_sha256": sha(b"settings"), "workload": "private-route",
                   "log": f"private-{name}.txt", "mode": "static" if n else "baseline",
                   "boots": 1, "exit_code": 0, "cache": "cold", "scene": "private-menu",
                   "scene_verified": True, "scene_sha256": sha(name.encode())}
            if n:
                row["baseline_id"] = rows[0]["run_id"]
                self.write(row, PREP, HIT)
            else:
                self.write(row)
            rows.append(row)
        return rows

    def report(self):
        return evidence.check({"runs": self.rows}, self.root)

    def gap(self, reason):
        report = self.report()
        self.assertEqual(report["passing_games"], 0)
        self.assertIn(reason, report["games"][0]["reasons"])
        self.assertNotIn("private", json.dumps(report))

    def test_latest_main_snapshot_not_sum_or_sdk(self):
        self.write(self.rows[1], PREP, dict(PREP, module="sdk", base="0x1000"),
                   dict(HIT, module="sdk", base="0x1000", executed=19), HIT,
                   dict(HIT, executed=8, jit_compiled=6), qt=False)
        report = self.report()
        self.assertEqual(report["status"], "gap")
        self.assertEqual(report["passing_games"], 1)
        row = report["games"][0]["runs"][1]
        self.assertEqual((row["executed"], row["jit_compiled"], row["excluded_modules"]), (8, 6, 1))
        self.assertNotIn("private", json.dumps(report))

    def test_compilation_and_execution_are_separate(self):
        for records, reason in [
            ([], "no application preparation"),
            ([dict(PREP, module="sdk"), dict(HIT, module="sdk")], "no application preparation"),
            ([PREP], "no static application execution"),
            ([PREP, dict(HIT, executed=0, jit_compiled=20)], "no static application execution"),
            ([HIT, PREP], "unmatched execution"),
            ([PREP, dict(HIT, base="0x9000")], "unmatched execution"),
            ([PREP, dict(HIT, program_id="0400000000010000")], "wrong StaticCPU program"),
            ([PREP, PREP, HIT], "duplicate module or cache"),
            ([PREP, HIT, dict(PREP, module="sdk", base="0x1000")], "late preparation"),
            ([dict(PREP, executed=1), HIT], "late preparation"),
            ([dict(PREP, compiled=25), HIT], "impossible preparation counts"),
            ([PREP, dict(HIT, executed=21)], "impossible or decreasing execution counts"),
            ([PREP, HIT, dict(HIT, executed=6)], "impossible or decreasing execution counts"),
            ([PREP, HIT, dict(HIT, jit_compiled=2)], "impossible or decreasing execution counts"),
            ([PREP, dict(HIT, executed=True)], "missing or invalid executed"),
            ([PREP, dict(HIT, invalidations=-1)], "missing or invalid invalidations"),
            ([PREP, {k: v for k, v in HIT.items() if k != "jit_compiled"}],
             "missing or invalid jit_compiled"),
        ]:
            with self.subTest(records=records):
                self.write(self.rows[1], *records)
                self.gap(reason)

    def test_conflicts_and_bad_sessions(self):
        for line, reason in [
            ("StaticCPU", "malformed StaticCPU record"),
            (PREFIX + "{", "malformed StaticCPU record"),
            (PREFIX + '{"event":1,"event":2}', "malformed StaticCPU record"),
            (f"Booting game: {PID}", "wrong or repeated boot"),
            ("Loading private (0400000000010000) ...", "wrong or repeated core load"),
            (f"Loading private ({PID}) ...\n" * 2, "wrong or repeated core load"),
            ("Restarted by the game: program index 0", "failed session"),
            ("Now running: 0400000000010000", "wrong or repeated boot"),
            ("Control data for 0400000000010000:", "wrong loader program"),
            ("-- Cpu.static_cpu: false", "wrong static CPU mode"),
            (f"Now running: {PID} | dummy | 1.1", "wrong game version"),
            ("Release: label | tag | " + "e" * 40, "wrong build"),
            ("Host crash: private-details", "failed session"),
        ]:
            with self.subTest(line=line):
                self.write(self.rows[1], PREP, HIT, extra=line)
                self.gap(reason)
        self.rows = self.title(PID)
        self.write(self.rows[0], PREP)
        self.gap("StaticCPU in baseline")
        self.write(self.rows[0], extra="Lichii Version: Lichii dev | nx2-7654321", qt=False)
        self.gap("wrong build")

    def test_cli_compilation_can_precede_core_load_message(self):
        for row in self.rows:
            events = [PREP] if row["mode"] == "static" else []
            extra = f"[   1.001000] Core <Info> core.cpp:625:Load: Loading private ({PID}) ...\n"
            if events:
                extra += PREFIX + json.dumps({"program_id": PID, **HIT})
            self.write(row, *events, qt=False, extra=extra)
        self.assertEqual(self.report()["passing_games"], 1)

    def test_version_uses_commit_not_hex_branch(self):
        for label in ["20260101-abcde12345-20260101", "test-deadbeef-nightly-abcde12345",
                      "20260101-build-12345678"]:
            with self.subTest(label=label):
                self.write(self.rows[0], qt=False, extra=f"Lichii Version: Lichii Development Build | {label}")
                self.assertEqual(self.report()["passing_games"], 1)
        self.write(self.rows[0], qt=False,
                   extra="Lichii Version: Lichii Development Build | abcde12345-2026010100-abcde12345")
        self.gap("wrong build")

    def test_last_mode_before_boot_is_effective(self):
        off = "-- Cpu.static_cpu: false\n"
        on = "MC Cpu.static_cpu: true\n"
        for boundary in [f"Booting game: {PID}\n", f"Loading private ({PID}) ...\n", ""]:
            with self.subTest(boundary=boundary):
                records = "".join(PREFIX + json.dumps({"program_id": PID, **event}) + "\n"
                                  for event in (PREP, HIT))
                self.write(self.rows[1], qt=False, extra=off + on + boundary + records)
                self.assertEqual(self.report()["passing_games"], 1)
                self.write(self.rows[1], qt=False, extra=on + off + boundary + records + on)
                self.gap("wrong static CPU mode")
        self.write(self.rows[1], PREP, HIT)
        self.write(self.rows[0], qt=False, extra=on)
        self.gap("wrong static CPU mode")

    def test_incomplete_or_incomparable_runs(self):
        for key, value in [
            ("game", "alt"), ("version", "2"), ("scene", "boot"), ("scene_verified", 1),
            ("scene_sha256", None), ("settings_sha256", sha(b"changed")), ("workload", ""),
            ("build_sha", "a" * 40), ("binary_sha256", sha(b"other")), ("log_sha256", None),
            ("run_id", self.rows[0]["run_id"]), ("boots", 2), ("exit_code", False),
            ("baseline_id", "missing"), ("log", "private-not-found.txt"), ("cache", "warm"),
        ]:
            with self.subTest(key=key):
                self.rows = self.title(PID)
                self.rows[1][key] = value
                self.assertEqual(self.report()["passing_games"], 0)
        self.rows = self.title(PID)
        self.rows[2].update(log=self.rows[1]["log"], log_sha256=self.rows[1]["log_sha256"])
        self.gap("reused log")

    def test_no_checkpoint_or_instrumentation(self):
        for row in self.rows:
            row["scene"] = "boot"
        self.gap("unverified scene")
        self.rows = self.title(PID)
        self.rows.pop()
        self.gap("need two static runs including cold")
        self.rows = self.title(PID)
        (self.root / self.rows[1]["log"]).write_bytes(b"private replacement")
        self.gap("empty or changed log")
        self.rows = self.title(PID)
        self.write(self.rows[1], qt=False, extra="Guest core 0: 600 blocks compiled")
        self.gap("no application preparation")

    def test_matched_warm_repeat_cannot_replace_cold_evidence(self):
        warm = dict(self.rows[0], run_id="warm", log="warm.txt", cache="warm")
        self.write(warm, qt=False)
        self.rows.append(warm)
        self.rows[2].update(cache="warm", baseline_id="warm")
        self.assertEqual(self.report()["passing_games"], 1)
        self.rows[1].update(cache="warm", baseline_id="warm")
        self.gap("need two static runs including cold")

    def test_ports_updates_and_alternate_editions(self):
        self.rows += self.title("0400000000010001")
        self.gap("duplicate program family")
        self.rows = self.title("0100000000010800")
        self.gap("invalid application or update ID")
        self.rows = self.title(PID)
        for row in self.title("0400000000020000"):
            self.rows.append(dict(row, game=self.rows[0]["game"]))
        self.gap("duplicate game edition")

    def test_cli_gate_and_private_input(self):
        path = self.root / "private.json"
        cmd = [sys.executable, "-I", evidence.__file__, str(path)]
        for n in range(2, 13):
            self.rows += self.title(f"01{n:010X}0000")
        self.assertEqual(self.report()["status"], "gap")
        self.rows[-3:] = self.title("04000000000C0000")
        for data, expected in [(json.dumps({"runs": self.rows}), 0), ('{"runs":[]}', 1),
                               ('{"private":1,"runs":[],"runs":[]}', 2)]:
            path.write_text(data)
            proc = subprocess.run(cmd, check=False, capture_output=True, text=True)
            self.assertEqual(proc.returncode, expected, proc.stderr)
            self.assertNotIn("private", proc.stdout + proc.stderr)
            if not expected:
                self.assertEqual(json.loads(proc.stdout)["passing_games"], 12)


if __name__ == "__main__":
    unittest.main()
