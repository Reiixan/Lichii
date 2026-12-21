# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

import os
import unittest
from unittest.mock import patch

from build_label import build_label, stable_label


def release(number, name, draft=False):
    return {"tag_name": f"build-{number}", "name": name, "draft": draft, "prerelease": True}


class BuildLabelTest(unittest.TestCase):
    def setUp(self):
        env = patch.dict(os.environ, GITHUB_RUN_NUMBER="710", GITHUB_RUN_ID="101",
                         GITHUB_EVENT_NAME="workflow_dispatch", GITHUB_REF="refs/heads/nx2",
                         PUBLISH_RELEASE="true", NIGHTLY="false")
        env.start()
        self.addCleanup(env.stop)
        self.old = release(650, "Lichii nx2 build 650 (4c0e80c)")
        self.first = release(710, "Lichii 2026.12.1")

    @patch("build_label.api")
    def test_month_counts_only_labelled_releases_including_prereleases(self, api):
        other = [{"tag_name": "nightly"}, {"tag_name": "lichii-tester"},
                 release(711, "Lichii 2026.12.2", draft=True)]
        api.side_effect = [{"created_at": "2026-12-15T12:50:44Z"}, [other, [self.old]],
                           {"created_at": "2026-12-31T23:59:59Z"}, [other, [self.first]],
                           {"created_at": "2027-01-01T00:00:00Z"}, [[self.first]]]
        self.assertEqual(build_label(), ("Lichii 2026.12.1", ""))
        os.environ["GITHUB_RUN_NUMBER"] = "800"
        self.assertEqual(build_label(), ("Lichii 2026.12.2", ""))
        self.assertEqual(build_label(), ("Lichii 2027.01.1", ""))

    def test_repeat_and_ambiguous_history(self):
        second = release(725, "Lichii 2026.12.2")
        self.assertEqual(stable_label("710", "2027.01", [second, self.first]), self.first["name"])
        for releases in ([second], [self.first, release(711, self.first["name"])],
                         [release(710, "Lichii 2026.12.0")], [release(710, None)],
                         [release(710, "Edited title")]):
            self.assertEqual(stable_label("800", "2026.12", releases), "")
        self.assertEqual(stable_label("650", "2026.12", [self.old]), "")
        self.assertEqual(stable_label("709", "2026.12", [self.first]), "")

    @patch("build_label.api", return_value={"created_at": "2026-12-15T12:50:44Z"})
    def test_nightly_uses_run_creation_not_rolling_release(self, api):
        os.environ.update(NIGHTLY="true", GITHUB_RUN_NUMBER="709")
        self.assertEqual(build_label(), ("Nightly · 15 Dec 2026 · 12:50 UTC", "2026-12-15 12:50 UTC"))
        api.assert_called_once_with("actions/runs/101")

    @patch("build_label.api")
    def test_only_unpublished_manual_runs_are_testers(self, api):
        os.environ.update(PUBLISH_RELEASE="false", GITHUB_REF="refs/heads/test/fix")
        self.assertEqual(build_label(), ("Test build 710", ""))
        os.environ["NIGHTLY"] = "true"
        self.assertEqual(build_label(), ("Test build 710", ""))
        os.environ["PUBLISH_RELEASE"] = "true"
        self.assertEqual(build_label(), ("", ""))
        os.environ["PUBLISH_RELEASE"] = "false"
        for event in ("schedule", "push"):
            os.environ["GITHUB_EVENT_NAME"] = event
            self.assertEqual(build_label(), ("", ""))
        api.assert_not_called()


if __name__ == "__main__":
    unittest.main()
