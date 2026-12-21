#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

"""Offline tests for tools/ci/create-dmg.sh against fake hdiutil and sleep binaries."""

import json
import os
import pathlib
import shutil
import stat
import subprocess
import tempfile
import textwrap
import unittest

HERE = pathlib.Path(__file__).resolve().parent
SCRIPT = HERE / "create-dmg.sh"
WORKFLOW = HERE.parent.parent / ".github" / "workflows" / "release-binaries.yml"

FAKE_HDIUTIL = textwrap.dedent(
    r'''
    #!/usr/bin/env python3
    import json, os, pathlib, sys

    state_path = pathlib.Path(os.environ["FAKE_HDIUTIL_STATE"])
    state = json.loads(state_path.read_text(encoding="utf-8"))
    args = sys.argv[1:]
    attempt_idx = len(state["calls"])

    out_path = pathlib.Path(args[-1])
    attempt_dir = out_path.parent
    work_dir = attempt_dir.parent
    leftover_before = sorted(
        p.name for p in work_dir.iterdir()
        if p != attempt_dir and not p.name.endswith(".log")
    ) if work_dir.is_dir() else []

    state["calls"].append({
        "args": args,
        "leftover_before": leftover_before,
    })

    plan = state["plan"]
    step = plan[attempt_idx] if attempt_idx < len(plan) else plan[-1]

    if step.get("write_bytes") is not None:
        out_path.write_bytes(step["write_bytes"].encode("utf-8"))
    for extra_suffix, extra_content in step.get("extra_files", {}).items():
        pathlib.Path(str(out_path) + extra_suffix).write_text(extra_content, encoding="utf-8")

    stdout_text = step.get("stdout", "")
    stderr_text = step.get("stderr", "")
    if stdout_text:
        sys.stdout.write(stdout_text)
    if stderr_text:
        sys.stderr.write(stderr_text)

    state_path.write_text(json.dumps(state), encoding="utf-8")
    sys.exit(step.get("exit_code", 0))
    '''
).lstrip()

FAKE_SLEEP = textwrap.dedent(
    r'''
    #!/usr/bin/env python3
    import json, os, pathlib, sys

    state_path = pathlib.Path(os.environ["FAKE_HDIUTIL_STATE"])
    state = json.loads(state_path.read_text(encoding="utf-8"))
    state["sleeps"].append(sys.argv[1:])
    state_path.write_text(json.dumps(state), encoding="utf-8")
    '''
).lstrip()


def write_executable(path: pathlib.Path, content: str) -> None:
    path.write_text(content, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


class CreateDmgTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = pathlib.Path(self.tmp.name)
        self.bin_dir = self.root / "bin"
        self.bin_dir.mkdir()
        write_executable(self.bin_dir / "hdiutil", FAKE_HDIUTIL)
        write_executable(self.bin_dir / "sleep", FAKE_SLEEP)

        self.src_dir = self.root / "src"
        self.src_dir.mkdir()
        (self.src_dir / "lichii.app").mkdir()
        self.out_dir = self.root / "out"
        self.out_dir.mkdir()
        self.state_path = self.root / "state.json"

    def run_script(
        self,
        args,
        plan=None,
        extra_env=None,
        include_hdiutil=True,
        cwd=None,
    ):
        state = {"calls": [], "sleeps": [], "plan": plan or []}
        self.state_path.write_text(json.dumps(state), encoding="utf-8")

        env = os.environ.copy()
        if include_hdiutil:
            env["PATH"] = f"{self.bin_dir}:{env.get('PATH', '')}"
        else:
            # Isolate PATH so macOS hosts with /usr/bin/hdiutil cannot invoke the real binary.
            isolated = self.root / "bin-no-hdiutil"
            isolated.mkdir(exist_ok=True)
            write_executable(isolated / "sleep", FAKE_SLEEP)
            for cmd in ("env", "bash", "basename", "dirname", "rm", "mktemp", "mkdir", "cat", "grep", "mv", "python3"):
                resolved = shutil.which(cmd)
                self.assertIsNotNone(resolved, f"Required utility {cmd!r} not found on PATH")
                link = isolated / cmd
                if not link.exists():
                    link.symlink_to(resolved)
            env["PATH"] = str(isolated)
        env["FAKE_HDIUTIL_STATE"] = str(self.state_path)
        env.pop("DMG_CREATE_MAX_ATTEMPTS", None)
        env.pop("DMG_CREATE_RETRY_DELAY", None)
        if extra_env:
            env.update(extra_env)

        proc = subprocess.run(
            [str(SCRIPT), *args],
            env=env,
            cwd=cwd,
            capture_output=True,
            text=True,
        )
        return proc, json.loads(self.state_path.read_text(encoding="utf-8"))

    def assert_no_temp_dirs(self, directory: pathlib.Path) -> None:
        leftovers = [p.name for p in directory.iterdir() if p.name.startswith(".create-dmg.")]
        self.assertEqual(leftovers, [], f"Leftover temp dirs in {directory}: {leftovers}")

    def test_succeeds_on_first_attempt_with_expected_hdiutil_args(self) -> None:
        out_dmg = self.out_dir / "lichii-abc-macos-arm64.dmg"
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[{"exit_code": 0, "write_bytes": "DMG-OK", "stdout": "created: ok\n"}],
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(out_dmg.read_text(encoding="utf-8"), "DMG-OK")
        self.assertIn("created: ok", proc.stdout)
        self.assertEqual(len(state["calls"]), 1)
        self.assertEqual(state["sleeps"], [])
        call_args = state["calls"][0]["args"]
        self.assertEqual(
            call_args[:-1],
            ["create", "-volname", "Lichii", "-srcfolder", str(self.src_dir), "-ov", "-format", "UDZO"],
        )
        self.assertTrue(call_args[-1].endswith(".dmg"))
        self.assert_no_temp_dirs(self.out_dir)

    def test_retries_resource_busy_with_exponential_backoff_and_succeeds(self) -> None:
        out_dmg = self.out_dir / "lichii-abc-macos-arm64.dmg"
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[
                {
                    "exit_code": 1,
                    "write_bytes": "partial-1",
                    "extra_files": {".tmp": "leftover-1", ".sparseimage": "leftover-2"},
                    "stderr": "hdiutil: create: returning 49168\nhdiutil: create failed - Resource busy\n",
                },
                {
                    "exit_code": 16,
                    "write_bytes": "partial-2",
                    "stderr": "hdiutil: create failed - Resource busy\r",
                },
                {
                    "exit_code": 0,
                    "write_bytes": "FINAL-VALID-DMG",
                    "stdout": "created: final\n",
                },
            ],
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(out_dmg.read_text(encoding="utf-8"), "FINAL-VALID-DMG")
        self.assertEqual(len(state["calls"]), 3)
        self.assertEqual(state["calls"][1]["leftover_before"], [])
        self.assertEqual(state["calls"][2]["leftover_before"], [])
        self.assertEqual(state["sleeps"], [["5"], ["10"]])
        self.assertIn("::warning::", proc.stderr)
        self.assert_no_temp_dirs(self.out_dir)

    def test_exhausted_resource_busy_preserves_exit_status_and_cleans_stale_and_partial(self) -> None:
        out_dmg = self.out_dir / "lichii-abc-macos-arm64.dmg"
        out_dmg.write_text("STALE-DMG", encoding="utf-8")
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[
                {"exit_code": 1, "write_bytes": "partial-1", "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 1, "write_bytes": "partial-2", "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 1, "write_bytes": "partial-3", "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 1, "write_bytes": "partial-4", "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 16, "write_bytes": "partial-5", "stderr": "hdiutil: create failed - Resource busy\n"},
            ],
        )
        self.assertEqual(proc.returncode, 16)
        self.assertEqual(len(state["calls"]), 5)
        self.assertEqual(state["sleeps"], [["5"], ["10"], ["20"], ["40"]])
        self.assertFalse(out_dmg.exists())
        self.assertIn("after 5 attempts (exit 16)", proc.stderr)
        self.assert_no_temp_dirs(self.out_dir)

    def test_deterministic_error_fails_immediately_with_original_exit_code(self) -> None:
        out_dmg = self.out_dir / "lichii-abc-macos-arm64.dmg"
        out_dmg.write_text("STALE-DMG", encoding="utf-8")
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[
                {
                    "exit_code": 13,
                    "write_bytes": "partial",
                    "stderr": "hdiutil: create failed - Permission denied\n",
                },
            ],
        )
        self.assertEqual(proc.returncode, 13)
        self.assertEqual(len(state["calls"]), 1)
        self.assertEqual(state["sleeps"], [])
        self.assertFalse(out_dmg.exists())
        self.assertIn("Permission denied", proc.stderr)
        self.assert_no_temp_dirs(self.out_dir)

    def test_deterministic_error_with_resource_busy_in_path_does_not_retry(self) -> None:
        out_dmg = self.out_dir / "lichii-abc-macos-arm64.dmg"
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[
                {
                    "exit_code": 2,
                    "stderr": (
                        "hdiutil: create: /tmp/Resource busy/lichii.app: No such file or directory\n"
                        "hdiutil: create failed - No such file or directory\n"
                    ),
                },
            ],
        )
        self.assertEqual(proc.returncode, 2)
        self.assertEqual(len(state["calls"]), 1)
        self.assertEqual(state["sleeps"], [])
        self.assertFalse(out_dmg.exists())
        self.assert_no_temp_dirs(self.out_dir)

    def test_resource_busy_then_deterministic_error_stops_immediately(self) -> None:
        out_dmg = self.out_dir / "lichii-abc-macos-arm64.dmg"
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[
                {"exit_code": 1, "write_bytes": "partial", "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 28, "write_bytes": "partial", "stderr": "hdiutil: create failed - No space left on device\n"},
            ],
        )
        self.assertEqual(proc.returncode, 28)
        self.assertEqual(len(state["calls"]), 2)
        self.assertEqual(state["sleeps"], [["5"]])
        self.assertFalse(out_dmg.exists())
        self.assert_no_temp_dirs(self.out_dir)

    def test_zero_exit_with_missing_or_empty_dmg_fails_without_retry(self) -> None:
        for write_bytes in (None, ""):
            with self.subTest(write_bytes=write_bytes):
                out_dmg = self.out_dir / "empty-check.dmg"
                out_dmg.write_text("STALE-DMG", encoding="utf-8")
                proc, state = self.run_script(
                    ["Lichii", str(self.src_dir), str(out_dmg)],
                    plan=[{"exit_code": 0, "write_bytes": write_bytes}],
                )
                self.assertEqual(proc.returncode, 1)
                self.assertEqual(len(state["calls"]), 1)
                self.assertEqual(state["sleeps"], [])
                self.assertFalse(out_dmg.exists())
                self.assert_no_temp_dirs(self.out_dir)

    def test_replaces_stale_file_and_symlink_and_rejects_directory_output(self) -> None:
        # Stale regular file is replaced on success.
        out_dmg = self.out_dir / "stale-file.dmg"
        out_dmg.write_text("OLD", encoding="utf-8")
        proc, _ = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[{"exit_code": 0, "write_bytes": "NEW"}],
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(out_dmg.read_text(encoding="utf-8"), "NEW")

        # Stale symlink is unlinked without touching its target.
        target = self.root / "keep-me.txt"
        target.write_text("KEEP", encoding="utf-8")
        link_dmg = self.out_dir / "stale-link.dmg"
        link_dmg.symlink_to(target)
        proc, _ = self.run_script(
            ["Lichii", str(self.src_dir), str(link_dmg)],
            plan=[{"exit_code": 0, "write_bytes": "FRESH"}],
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertFalse(link_dmg.is_symlink())
        self.assertEqual(link_dmg.read_text(encoding="utf-8"), "FRESH")
        self.assertEqual(target.read_text(encoding="utf-8"), "KEEP")

        # Existing directory at output path is refused without deleting it.
        dir_dmg = self.out_dir / "dir.dmg"
        dir_dmg.mkdir()
        sentinel = dir_dmg / "sentinel"
        sentinel.write_text("SAFE", encoding="utf-8")
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(dir_dmg)],
            plan=[{"exit_code": 0, "write_bytes": "NEVER"}],
        )
        self.assertEqual(proc.returncode, 2)
        self.assertEqual(state["calls"], [])
        self.assertTrue(sentinel.exists())

    def test_validates_arguments_and_env_overrides(self) -> None:
        out_dmg = self.out_dir / "valid.dmg"
        bad_cases = [
            (["Lichii", str(self.src_dir)], None),
            (["", str(self.src_dir), str(out_dmg)], None),
            (["Lichii", str(self.root / "missing-src"), str(out_dmg)], None),
            (["Lichii", str(self.src_dir), str(self.out_dir / "no-ext.iso")], None),
            (["Lichii", str(self.src_dir), str(self.out_dir / ".dmg")], None),
            (["Lichii", str(self.src_dir), str(self.root / "missing-dir" / "a.dmg")], None),
            (["Lichii", str(self.src_dir), str(out_dmg)], {"DMG_CREATE_MAX_ATTEMPTS": "0"}),
            (["Lichii", str(self.src_dir), str(out_dmg)], {"DMG_CREATE_MAX_ATTEMPTS": "101"}),
            (["Lichii", str(self.src_dir), str(out_dmg)], {"DMG_CREATE_MAX_ATTEMPTS": "99999999999999999999999"}),
            (["Lichii", str(self.src_dir), str(out_dmg)], {"DMG_CREATE_MAX_ATTEMPTS": "abc"}),
            (["Lichii", str(self.src_dir), str(out_dmg)], {"DMG_CREATE_RETRY_DELAY": "-1"}),
            (["Lichii", str(self.src_dir), str(out_dmg)], {"DMG_CREATE_RETRY_DELAY": "3601"}),
            (["Lichii", str(self.src_dir), str(out_dmg)], {"DMG_CREATE_RETRY_DELAY": "99999999999999999999999"}),
            (["Lichii", str(self.src_dir), str(out_dmg)], {"DMG_CREATE_RETRY_DELAY": "abc"}),
        ]
        for args, env in bad_cases:
            with self.subTest(args=args, env=env):
                proc, state = self.run_script(args, extra_env=env)
                self.assertEqual(proc.returncode, 2)
                self.assertEqual(state["calls"], [])
                self.assertEqual(state["sleeps"], [])

        # Zero retry delay still retries without invoking sleep.
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[
                {"exit_code": 1, "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 0, "write_bytes": "OK-ZERO-DELAY"},
            ],
            extra_env={"DMG_CREATE_MAX_ATTEMPTS": "2", "DMG_CREATE_RETRY_DELAY": "0"},
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(state["calls"]), 2)
        self.assertEqual(state["sleeps"], [])
        self.assertEqual(out_dmg.read_text(encoding="utf-8"), "OK-ZERO-DELAY")

        # Exponential backoff caps at 3600s without integer overflow.
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[
                {"exit_code": 1, "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 1, "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 0, "write_bytes": "OK-CAPPED"},
            ],
            extra_env={"DMG_CREATE_MAX_ATTEMPTS": "3", "DMG_CREATE_RETRY_DELAY": "2000"},
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(state["sleeps"], [["2000"], ["3600"]])
        self.assertEqual(out_dmg.read_text(encoding="utf-8"), "OK-CAPPED")

        # Single attempt disables retries and preserves exit code.
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            plan=[{"exit_code": 16, "stderr": "hdiutil: create failed - Resource busy\n"}],
            extra_env={"DMG_CREATE_MAX_ATTEMPTS": "1", "DMG_CREATE_RETRY_DELAY": "5"},
        )
        self.assertEqual(proc.returncode, 16)
        self.assertEqual(len(state["calls"]), 1)
        self.assertEqual(state["sleeps"], [])
        self.assertFalse(out_dmg.exists())

    def test_missing_hdiutil_fails_immediately_with_127(self) -> None:
        out_dmg = self.out_dir / "missing-hdiutil.dmg"
        out_dmg.write_text("STALE", encoding="utf-8")
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), str(out_dmg)],
            include_hdiutil=False,
        )
        self.assertEqual(proc.returncode, 127)
        self.assertEqual(state["sleeps"], [])
        self.assertFalse(out_dmg.exists())
        self.assert_no_temp_dirs(self.out_dir)

    def test_relative_output_path_in_cwd_matches_workflow_invocation(self) -> None:
        rel_name = "lichii-deadbeef-macos-arm64.dmg"
        proc, state = self.run_script(
            ["Lichii", str(self.src_dir), rel_name],
            plan=[
                {"exit_code": 1, "write_bytes": "partial", "stderr": "hdiutil: create failed - Resource busy\n"},
                {"exit_code": 0, "write_bytes": "REL-OK"},
            ],
            cwd=str(self.out_dir),
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual((self.out_dir / rel_name).read_text(encoding="utf-8"), "REL-OK")
        self.assertEqual(len(state["calls"]), 2)
        self.assertEqual(state["sleeps"], [["5"]])
        self.assert_no_temp_dirs(self.out_dir)

    def test_workflow_uses_create_dmg_helper_and_preserves_exit_status(self) -> None:
        wf = WORKFLOW.read_text(encoding="utf-8")
        self.assertIn('tools/ci/create-dmg.sh "Lichii" "$dmgdir"', wf)
        self.assertNotIn("hdiutil create", wf)
        self.assertIn('exit "$dmg_status"', wf)


if __name__ == "__main__":
    unittest.main()
