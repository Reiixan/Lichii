#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

import hashlib
from pathlib import Path
import re
import sys
import tempfile
import unittest

if sys.platform == "linux":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import pc_sandbox as sandbox


@unittest.skipUnless(sys.platform == "linux", "Linux sandbox")
class SandboxTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()
        self.run = self.base / "run"
        sandbox.prepare_fresh(self.run, 715)
        sandbox.check_fresh(self.run, 715)

    def test_missing_portable_profile(self):
        (self.run / "user").rename(self.base / "missing")
        with self.assertRaises(sandbox.Hold):
            sandbox.check_fresh(self.run, 715)

    def test_redirected_config_and_overrides(self):
        ini = self.run / "user/config/qt-config.ini"
        original = ini.read_bytes()
        for key in ["save_directory", "nand_directory", "sdmc_directory", "load_directory",
                    "dump_directory", "tas_directory", "screenshot_path"]:
            changed = re.sub(key.encode() + rb"=[^\n]+", key.encode() + b"=/protected", original)
            self.assertNotEqual(original, changed)
            ini.write_bytes(changed)
            with self.assertRaises(sandbox.Hold):
                sandbox.check_fresh(self.run, 715)
        ini.write_bytes(original)
        for name in ["user/config/custom/game.ini", "config/lichii/nx2_switches.txt",
                     "driver/warm", "user/cache/shader/warm"]:
            path = self.run / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"EDEN_NX2_DEBUG_DIR=/protected")
            with self.assertRaises(sandbox.Hold):
                sandbox.check_fresh(self.run, 715)
            path.unlink()
            if name.endswith((".ini", ".txt")):
                path.parent.rmdir()
            sandbox.check_fresh(self.run, 715)

    def test_global_setting_default_flags(self):
        ini = sandbox.qt_config(715).decode().splitlines()
        for key in ["firstStart", "last_seen_release", "check_for_updates", "enable_gamemode",
                    "gui_hide_backend_warning", "gui_force_x11", "airplane_mode", "nextendo_enabled",
                    "enable_discord_presence", "vertex_input_dynamic_state", "use_disk_shader_cache",
                    "use_vulkan_driver_pipeline_cache"]:
            self.assertIn(f"{key}\\default=false", ini)
        self.assertIn("last_seen_release=715", ini)
        with self.assertRaises(sandbox.Hold):
            sandbox.check_fresh(self.run, 650)

    def test_reject_symlink_to_writable_root(self):
        (self.run / "driver").rmdir()
        (self.run / "driver").symlink_to(self.base)
        with self.assertRaises(sandbox.Hold):
            sandbox.check_fresh(self.run, 715)

    def test_extra_and_modified_switches(self):
        package = self.base / "package"
        path = package / "usr/bin/nx2_switches.txt"
        path.parent.mkdir(parents=True)
        fixture = b"EDEN_NX2_SPLIT=2\nEDEN_NX2_FENCE_BATCH=1\n"
        digest = hashlib.sha256(fixture).hexdigest()
        path.write_bytes(fixture)
        sandbox.check_switches(package, digest)
        extra = package / "nx2_switches.txt"
        extra.write_bytes(fixture)
        with self.assertRaises(sandbox.Hold):
            sandbox.check_switches(package, digest)
        extra.unlink()
        path.write_bytes(fixture + b"EDEN_NX2_DEBUG_DIR=/protected\n")
        for expected in [digest, hashlib.sha256(path.read_bytes()).hexdigest()]:
            with self.assertRaises(sandbox.Hold):
                sandbox.check_switches(package, expected)

    def test_stock_six_path_log_cannot_prove_effective_state(self):
        logged = {"CacheDir", "ConfigDir", "LoadDir", "NANDDir", "SaveDir", "SDMCDir"}
        expected = sandbox.EXPECTED
        redirected = {**expected, "ScreenshotsDir": "/protected"}
        stock = {key: expected[key] for key in logged}
        self.assertEqual(stock, {key: redirected[key] for key in logged})
        for paths in [stock, redirected]:
            with self.assertRaisesRegex(sandbox.Hold, "effective paths"):
                sandbox.check_effective_paths(paths)

    def test_inventory_includes_every_eden_path(self):
        header = Path(__file__).resolve().parents[2] / "src/common/fs/path_util.h"
        enum = header.read_text().split("enum class EdenPath {")[1].split("};")[0]
        self.assertEqual(set(re.findall(r"^\s*(\w+),", enum, re.M)), set(sandbox.PATHS))


if __name__ == "__main__":
    unittest.main()
