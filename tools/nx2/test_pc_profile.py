#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

if sys.platform == "linux":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import pc_profile as profile


@unittest.skipUnless(sys.platform == "linux", "Linux profile preflight")
class ProfileTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()
        self.backup = self.base / "backup"
        user = self.base / "user"
        external = self.base / "external"
        self.roots = [user, external]
        user.mkdir()
        external.mkdir()
        (user / "empty").mkdir()
        (user / "qt-config.ini").write_bytes(b"[UI]")
        self.save = external / "save"
        self.save.write_bytes(b"original")
        space = patch.object(profile, "RESERVE", 0)
        space.start()
        self.addCleanup(space.stop)

    def backup_profiles(self):
        profile.back_up(self.roots, self.backup, 0)

    def test_rehearsal_and_multiple_roots(self):
        profile.rehearse(self.base)
        self.backup_profiles()
        manifest = json.loads((self.backup / "manifest.json").read_bytes())
        self.assertEqual(manifest["trees"][0]["empty"]["type"], "directory")
        self.assertEqual(manifest["trees"][1]["save"]["size"], 8)
        self.assertEqual(self.backup.stat().st_mode & 0o777, 0o700)
        self.assertFalse(self.save.samefile(self.backup / "1/save"))
        with self.assertRaises(FileExistsError):
            self.backup_profiles()
        with self.assertRaises(profile.Hold):
            profile.verify(self.roots[::-1], self.backup)

    def test_refuse_links_and_special_files(self):
        alias = self.roots[0] / "alias"
        for target in [self.save, self.roots[1], self.base / "missing"]:
            alias.symlink_to(target)
            with self.assertRaises(profile.Hold):
                self.backup_profiles()
            alias.unlink()
        os.link(self.save, alias)
        with self.assertRaises(profile.Hold):
            self.backup_profiles()
        alias.unlink()
        os.mkfifo(alias)
        with self.assertRaises(profile.Hold):
            self.backup_profiles()
        self.assertFalse(self.backup.exists())

    def test_refuse_overlap_and_non_private_destination(self):
        with self.assertRaises(profile.Hold):
            profile.back_up([self.base], self.backup, 0)
        with self.assertRaises(profile.Hold):
            profile.back_up(self.roots * 2, self.backup, 0)
        self.base.chmod(0o755)
        with self.assertRaises(profile.Hold):
            self.backup_profiles()

    def test_reserve_includes_other_allocations(self):
        with self.assertRaises(profile.Hold):
            profile.back_up(self.roots, self.backup, 1 << 60)
        self.assertFalse(self.backup.exists())

    def test_changed_backup_and_missing_directory(self):
        self.backup_profiles()
        (self.backup / "1/save").write_bytes(b"replaced")
        with self.assertRaisesRegex(profile.Hold, "backup"):
            profile.verify(self.roots, self.backup)
        self.assertEqual(self.save.read_bytes(), b"original")
        (self.roots[0] / "empty").rmdir()
        with self.assertRaisesRegex(profile.Hold, "protected"):
            profile.verify(self.roots, self.backup)

    def test_exclusive_then_clean_restart(self):
        self.backup_profiles()
        for _ in range(2):
            with profile.protected_run(self.base, self.roots):
                with self.assertRaises(BlockingIOError):
                    with profile.protected_run(self.base, self.roots):
                        self.fail("second guard entered")
        self.assertFalse((self.base / "pending").exists())

    def test_interruption_holds_next_run(self):
        self.backup_profiles()
        with self.assertRaises(KeyboardInterrupt):
            with profile.protected_run(self.base, self.roots):
                raise KeyboardInterrupt
        with self.assertRaisesRegex(profile.Hold, "incomplete"):
            with profile.protected_run(self.base, self.roots):
                self.fail("interrupted run was reused")

    def test_abort_rechecks_immediately_and_again_on_restart(self):
        self.backup_profiles()
        with self.assertRaisesRegex(profile.Hold, "protected"):
            with profile.protected_run(self.base, self.roots):
                self.save.write_bytes(b"replaced")
                raise KeyboardInterrupt
        with self.assertRaisesRegex(profile.Hold, "protected"):
            with profile.protected_run(self.base, self.roots):
                self.fail("changed profile was reused")
        self.assertEqual(self.save.read_bytes(), b"replaced")
        self.assertEqual((self.backup / "1/save").read_bytes(), b"original")


if __name__ == "__main__":
    unittest.main()
