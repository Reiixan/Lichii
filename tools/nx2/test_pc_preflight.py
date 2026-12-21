#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

if sys.platform == "linux":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import pc_preflight as pc
    import pc_profile


@unittest.skipUnless(sys.platform == "linux", "Linux preflight")
class PreflightTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()
        self.workspace = self.base / "workspace"
        self.workspace.mkdir(mode=0o700)
        self.roots = [self.base / name for name in ["data", "config", "cache"]]
        data, config, cache = self.roots
        (data / "keys").mkdir(parents=True)
        (data / "keys/test.keys").write_bytes(b"dummy")
        (data / pc.FIRMWARE).mkdir(parents=True)
        (data / pc.FIRMWARE / "firmware").write_bytes(b"fixture")
        (data / "nand/user").mkdir()
        (data / "nand/user/save").write_bytes(b"never staged")
        config.mkdir()
        self.ini = config / "qt-config.ini"
        self.ini.write_text(f"[Data%20Storage]\nnand_directory={data / 'nand'}\n")
        cache.mkdir()
        self.package = self.workspace / "package"
        binary = self.package / "usr/bin"
        binary.mkdir(parents=True)
        shutil.copyfile(pc.HERE.parents[1] / "dist" / pc.SWITCHES, binary / pc.SWITCHES)
        self.revision = "1" * 40
        self.executable = binary / "lichii"
        self.executable.write_bytes(self.revision.encode() + b"LICHII_PC_TRIAL\0Lichii build-715 ")
        self.executable.chmod(0o700)
        for target, attr, value in [
                (pc, "default_roots", lambda: self.roots), (pc, "device_args", lambda: []),
                (pc, "dependencies", lambda path: {}), (pc, "check_idle", lambda: None),
                (pc, "check_workspace", pc_profile.private_directory),
                (pc_profile, "RESERVE", 0), (pc, "GIB", 1024)]:
            override = patch.object(target, attr, value)
            override.start()
            self.addCleanup(override.stop)

    def test_dry_package_stages_only_firmware(self):
        pc.plan(self.workspace, self.revision, 100 * pc.GIB)
        run = self.workspace / "trial"
        args = pc.prepare(self.workspace, self.roots, run)
        self.assertIn("preflight", args)
        self.assertNotIn("/game/title.nup", args)
        self.assertTrue((run / "user" / pc.FIRMWARE / "firmware").is_file())
        self.assertFalse((run / "user/nand/user").exists())
        self.assertFalse(any((run / "user/keys").iterdir()))
        self.assertTrue(all(str(p) not in args for p in self.roots))
        keys_index = args.index("/trial/user/keys")
        self.assertEqual(args[keys_index - 2], "--ro-bind")
        self.assertEqual(args[keys_index - 1], str(self.workspace / "backup/0/keys"))

    def test_profile_tracks_package_release(self):
        self.executable.write_bytes(self.executable.read_bytes().replace(b"build-715", b"build-812"))
        pc.plan(self.workspace, self.revision, 100 * pc.GIB)
        plan = self.workspace / "plan.json"
        record = json.loads(plan.read_bytes())
        self.assertEqual(record["build"]["release"], 812)
        run = self.workspace / "trial"
        pc.prepare(self.workspace, self.roots, run)
        ini = (run / "user/config/qt-config.ini").read_text().splitlines()
        self.assertIn("last_seen_release=812", ini)
        record["build"]["release"] = 715
        plan.write_text(json.dumps(record))
        with self.assertRaisesRegex(pc.Hold, "package"):
            pc.prepare(self.workspace, self.roots, self.workspace / "mismatch")

    def test_ambiguous_or_invalid_release_is_not_a_package(self):
        original = self.executable.read_bytes()
        for tag in (b"0", b"01", b"4294967296", b"715x", b"715 Lichii build-812"):
            with self.subTest(tag=tag):
                self.executable.write_bytes(original.replace(b"715", tag))
                with self.assertRaises(pc.Hold):
                    pc.package_record(self.package, self.revision)

    def test_external_per_title_root_blocks_backup(self):
        config = self.roots[1] / "custom"
        config.mkdir()
        (config / "game.ini").write_text(f"[Data%20Storage]\nsave_directory={self.base}\n")
        with self.assertRaisesRegex(pc.Hold, "external"):
            pc.plan(self.workspace, self.revision, 100 * pc.GIB)
        self.assertFalse((self.workspace / "backup").exists())

    def test_changed_package_or_manifest_blocks_preparation(self):
        pc.plan(self.workspace, self.revision, 100 * pc.GIB)
        run = self.workspace / "trial"
        with self.executable.open("ab") as exe:
            exe.write(b"changed")
        with self.assertRaisesRegex(pc.Hold, "package"):
            pc.prepare(self.workspace, self.roots, run)
        (self.workspace / "backup/manifest.json").write_bytes(b"{}")
        with self.assertRaisesRegex(pc.Hold, "manifest"):
            pc.prepare(self.workspace, self.roots, run)
        self.assertFalse(run.exists())

    def test_stock_and_wrong_sha_refused(self):
        with self.assertRaisesRegex(pc.Hold, "guarded"):
            pc.package_record(self.package, "2" * 40)
        self.executable.write_bytes(self.revision.encode() + b"LICHII_PC_TRIAL\0")
        with self.assertRaisesRegex(pc.Hold, "guarded"):
            pc.package_record(self.package, self.revision)
        self.executable.write_bytes(self.revision.encode())
        with self.assertRaisesRegex(pc.Hold, "guarded"):
            pc.package_record(self.package, self.revision)

    def test_no_noninteractive_start(self):
        with open(os.devnull) as devnull, patch.object(sys, "stdin", devnull):
            with self.assertRaisesRegex(pc.Hold, "interactive"):
                pc.owner_preflight(self.workspace)

    def test_interrupt_never_signals_wrapper(self):
        child = Mock()
        child.wait.side_effect = [KeyboardInterrupt, 0]
        with self.assertRaisesRegex(pc.Hold, "interrupted"):
            pc.await_owner(child)
        self.assertEqual(child.wait.call_count, 2)
        child.kill.assert_not_called()
        child.terminate.assert_not_called()
        child.send_signal.assert_not_called()

    def _run_owner_preflight(self, on_spawn=None):
        def fake_popen(args, env=None):
            run_id = args[-2]
            binary_hash = args[-1]
            run_dir = self.workspace / run_id / "preflight"
            pc_profile.write_record(run_dir / "exit.json", {
                "run": run_id, "status": 0, "log": "0" * 64,
                "identity": {"pid": 123, "start_ticks": 1, "binary": binary_hash},
            })
            if on_spawn is not None:
                on_spawn()
            child = Mock()
            child.wait.return_value = 0
            return child

        with (patch.object(pc, "interactive", return_value=True),
              patch("builtins.input", return_value="start"),
              patch.object(pc.subprocess, "Popen", side_effect=fake_popen)):
            pc.owner_preflight(self.workspace)

    def test_owner_preflight_accepts_unchanged_inputs_and_clears_pending(self):
        pc.plan(self.workspace, self.revision, 100 * pc.GIB)
        self._run_owner_preflight()
        self.assertFalse((self.workspace / "pending").exists())

    def test_owner_preflight_rejects_mid_run_package_dependency_and_plan_drift(self):
        deps = {"/usr/lib/libvulkan.so.1": "a" * 64}
        tool_override = {"changed": False}
        real_digest = pc.digest

        def fake_digest(path):
            if tool_override["changed"] and Path(path) == pc.HERE / "pc_preflight.py":
                return "f" * 64
            return real_digest(path)

        cases = [
            ("package", lambda: self.executable.write_bytes(self.executable.read_bytes() + b"x"), "package"),
            ("dependency", lambda: deps.__setitem__("/usr/lib/libvulkan.so.1", "b" * 64), "package"),
            ("supervision", lambda: tool_override.__setitem__("changed", True), "package"),
            ("plan", lambda: (self.workspace / "plan.json").write_text(
                (self.workspace / "plan.json").read_text() + " "), "plan"),
            ("manifest", lambda: (self.workspace / "backup/manifest.json").write_bytes(
                (self.workspace / "backup/manifest.json").read_bytes() + b" "), "manifest"),
        ]
        for name, mutate, pattern in cases:
            with self.subTest(drift=name):
                self.setUp()
                deps["/usr/lib/libvulkan.so.1"] = "a" * 64
                tool_override["changed"] = False
                with (patch.object(pc, "dependencies", side_effect=lambda path: dict(deps)),
                      patch.object(pc, "digest", side_effect=fake_digest)):
                    pc.plan(self.workspace, self.revision, 100 * pc.GIB)
                    with self.assertRaisesRegex(pc.Hold, pattern):
                        self._run_owner_preflight(on_spawn=mutate)
                self.assertTrue((self.workspace / "pending").exists())


if __name__ == "__main__":
    unittest.main()
