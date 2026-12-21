#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import pc_coverage as coverage


def inventory():
    base = {"title_id": "0400000000000000", "kind": 0, "version": 0}
    update = {"title_id": "0400000000000800", "kind": 1, "version": 65536}
    dlc = {"title_id": "0100000000001001", "kind": 2, "version": 0}
    return [{
        "directory": "/private/library",
        "packages": [
            {"path": "base.nup", "packages": [base, update, dlc]},
            {"path": "patch.nup", "packages": [update]},
        ],
        "programs": [{"path": "main.npdm", "title_id": base["title_id"]}],
        "errors": [],
    }]


class CoverageTest(unittest.TestCase):
    def test_candidates_are_not_evidence_of_a_boot_or_edition(self):
        rows = coverage.template(inventory())
        self.assertEqual(len(rows), 3)
        self.assertNotIn("private", str(rows))
        self.assertNotIn(".nup", str(rows))
        self.assertIsNone(rows[0]["edition"])
        self.assertEqual(len(rows[0]["contents"]), 3)
        self.assertIsNone(rows[0]["checks"]["boot"])
        self.assertIn("base", rows[1]["blocked"])
        self.assertEqual(rows[2]["source"], "npdm")
        coverage.check(inventory(), rows)

    def test_reject_incomplete_or_mislabeled_coverage(self):
        for change in (
            lambda rows: rows.pop(),
            lambda rows: rows.append(rows[0]),
            lambda rows: rows[0]["contents"][0].update(version=5),
            lambda rows: rows[1].update(blocked=""),
            lambda rows: rows[0]["checks"].update(playable=True),
            lambda rows: rows[0]["checks"].update(boot=1),
            lambda rows: rows[1]["checks"].update(boot=True),
        ):
            rows = coverage.template(inventory())
            change(rows)
            with self.assertRaises(ValueError):
                coverage.check(inventory(), rows)

    def test_partial_evidence_keeps_unverified_checks_unknown(self):
        rows = coverage.template(inventory())
        rows[0].update(edition="switch2", evidence=["synthetic-session-1"],
                       blocked="No verified picture")
        rows[0]["checks"].update(boot=True, clean_exit=True)
        coverage.check(inventory(), rows)
        rows[0]["checks"].update(second_start=True)
        with self.assertRaises(ValueError):
            coverage.check(inventory(), rows)
        rows[0]["evidence"].append("synthetic-session-2")
        rows[0]["checks"].update(correct_frame=True, menu=True, playable=True)
        with self.assertRaises(ValueError):
            coverage.check(inventory(), rows)
        rows[0]["blocked"] = ""
        coverage.check(inventory(), rows)

    def test_inventory_errors_cannot_disappear(self):
        data = inventory()
        data[0]["errors"].append({"error": "truncated"})
        with self.assertRaises(ValueError):
            coverage.template(data)


if __name__ == "__main__":
    unittest.main()
