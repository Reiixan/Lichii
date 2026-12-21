"""Runs nightly-check.sh, publish-nightly.sh and prune-caches.sh against a fake gh that models
GitHub's tags, releases (published and draft), assets, runs and caches in a JSON file. --jq
filters go through the system jq."""

import json
import os
import pathlib
import subprocess
import sys
import tempfile
import textwrap
import unittest

HERE = pathlib.Path(__file__).resolve().parent
OLD = "1" * 40
NEW = "2" * 40
THIRD = "3" * 40

FAKE_GH = textwrap.dedent(
    r'''
    #!/usr/bin/env python3
    import json, os, subprocess, sys

    path = os.environ["FAKE_GH_STATE"]
    state = json.load(open(path))
    args = sys.argv[1:]
    state["log"].append(args)

    def option(name, default=None):
        return args[args.index(name) + 1] if name in args else default

    def fields():
        values = {}
        for flag in ("-f", "-F"):
            for i, arg in enumerate(args):
                if arg == flag:
                    key, value = args[i + 1].split("=", 1)
                    values[key] = value
        return values

    def json_input():
        if "--input" in args and option("--input") == "-":
            return json.loads(sys.stdin.read())
        return None

    def out(value):
        text = json.dumps(value)
        jq = option("--jq")
        if jq:
            text = subprocess.run(["jq", "-r", jq], input=text, capture_output=True, text=True,
                                  check=True).stdout
        sys.stdout.write(text if text.endswith("\n") else text + "\n")

    def fail(code, msg=""):
        if msg:
            sys.stderr.write(msg + "\n")
        json.dump(state, open(path, "w"))
        sys.exit(code)

    def finish(code=0):
        json.dump(state, open(path, "w"))
        sys.exit(code)

    def next_id(key):
        val = state.get(key, 100)
        state[key] = val + 1
        return val

    def find_published_by_tag(tag):
        for rel in state["releases"]:
            if not rel["draft"] and rel["tag_name"] == tag:
                return rel
        return None

    def find_release_by_id(rid):
        for rel in state["releases"]:
            if rel["id"] == rid:
                return rel
        return None

    def now_iso():
        return state.get("now", "2026-12-19T00:45:00Z")

    def make_asset(name, content=None):
        return {
            "id": next_id("next_asset_id"),
            "name": name,
            "updated_at": now_iso(),
            "content": content if content is not None else name,
        }

    if args[0] == "api":
        if "--slurp" in args and ("--jq" in args or "-q" in args):
            fail(1, "the `--slurp` option is not supported with `--jq` or `--template`")
        endpoint = next(a for a in args[1:] if a.startswith("repos/"))
        method = option("--method", "GET")

        if method == "GET" and endpoint.endswith("/commits/nx2"):
            out({"sha": state["head"]})

        elif method == "GET" and "/releases/tags/" in endpoint:
            tag = endpoint.rsplit("/releases/tags/", 1)[1]
            if tag == "nightly" and state.get("fail_release_get_status"):
                fail(1, f"gh: Server Error (HTTP {state['fail_release_get_status']})")
            rel = find_published_by_tag(tag)
            if not rel:
                fail(1, "gh: Not Found (HTTP 404)")
            out(rel)

        elif method == "GET" and "/releases?" in endpoint:
            # Drafts appear before published releases, newest first.
            ordered = sorted(state["releases"], key=lambda r: (not r["draft"], -r["id"]))
            out([ordered] if "--slurp" in args else ordered)

        elif method == "GET" and "/releases/" in endpoint and "/releases/tags/" not in endpoint:
            rid = int(endpoint.rsplit("/", 1)[1])
            rel = find_release_by_id(rid)
            if not rel:
                fail(1, "gh: Not Found (HTTP 404)")
            out(rel)

        elif method == "DELETE" and "/releases/assets/" in endpoint:
            aid = int(endpoint.rsplit("/", 1)[1])
            found = False
            for rel in state["releases"]:
                before = len(rel["assets"])
                rel["assets"] = [a for a in rel["assets"] if a["id"] != aid]
                if len(rel["assets"]) != before:
                    found = True
                    break
            if not found:
                fail(1, "gh: Not Found (HTTP 404)")

        elif method == "PATCH" and "/releases/assets/" in endpoint:
            aid = int(endpoint.rsplit("/", 1)[1])
            new_name = fields()["name"]
            for rel in state["releases"]:
                for asset in rel["assets"]:
                    if asset["id"] == aid:
                        assert not any(a["name"] == new_name for a in rel["assets"]), "name taken"
                        asset["name"] = new_name
                        asset["updated_at"] = now_iso()
                        finish()
            fail(1, "gh: Not Found (HTTP 404)")

        elif method == "DELETE" and "/releases/" in endpoint:
            rid = int(endpoint.rsplit("/", 1)[1])
            before = len(state["releases"])
            state["releases"] = [r for r in state["releases"] if r["id"] != rid]
            if len(state["releases"]) == before:
                fail(1, "gh: Not Found (HTTP 404)")

        elif method == "PATCH" and "/releases/" in endpoint:
            rid = int(endpoint.rsplit("/", 1)[1])
            rel = find_release_by_id(rid)
            if not rel:
                fail(1, "gh: Not Found (HTTP 404)")
            body = json_input() or fields()
            if not rel["draft"] and body.get("tag_name") and body["tag_name"] != rel["tag_name"]:
                if state.get("fail_archive_patch"):
                    fail(1, "gh: Internal Server Error (HTTP 500)")
            if rel["draft"] and body.get("draft") is False:
                rem = state.get("fail_publish_draft_times", 0)
                if rem > 0:
                    state["fail_publish_draft_times"] = rem - 1
                    fail(1, "gh: Bad Gateway (HTTP 502)")
            new_tag = body.get("tag_name", rel["tag_name"])
            new_draft = body.get("draft", rel["draft"])
            if not new_draft:
                collision = find_published_by_tag(new_tag)
                if collision and collision["id"] != rid:
                    fail(1, f"gh: Validation Failed (HTTP 422): already_exists tag {new_tag}")
                assert new_tag in state["tags"], f"git tag {new_tag} must exist before publishing"
            was_draft = rel["draft"]
            if "tag_name" in body:
                rel["tag_name"] = body["tag_name"]
            if "target_commitish" in body:
                rel["target_commitish"] = body["target_commitish"]
            if "name" in body:
                rel["name"] = body["name"]
            if "body" in body:
                rel["body"] = body["body"]
            if "prerelease" in body:
                rel["prerelease"] = bool(body["prerelease"])
            if "make_latest" in body:
                rel["latest"] = body["make_latest"] == "true"
            if "draft" in body:
                rel["draft"] = bool(body["draft"])
            if was_draft and not rel["draft"]:
                # GitHub sets published_at once, when a draft transitions to published.
                rel["published_at"] = now_iso()
            rel["updated_at"] = now_iso()
            if state.get("fail_after_publish_commit_times", 0) > 0 and not rel["draft"] and rel["tag_name"] == "nightly":
                state["fail_after_publish_commit_times"] -= 1
                fail(1, "gh: Gateway Timeout after commit (HTTP 504)")
            out(rel)

        elif method == "GET" and "/git/ref/tags/" in endpoint:
            tag = endpoint.rsplit("/git/ref/tags/", 1)[1]
            if tag not in state["tags"]:
                fail(1, "gh: Not Found (HTTP 404)")
            out({"object": {"sha": state["tags"][tag], "type": "commit"}})

        elif method == "PATCH" and "/git/refs/tags/" in endpoint:
            tag = endpoint.rsplit("/git/refs/tags/", 1)[1]
            if tag == "nightly" and state.get("fail_move_nightly_times", 0) > 0:
                state["fail_move_nightly_times"] -= 1
                fail(1, "gh: Bad Gateway (HTTP 502)")
            f = fields()
            assert f["force"] == "true"
            state["tags"][tag] = f["sha"]

        elif method == "DELETE" and "/git/refs/tags/" in endpoint:
            tag = endpoint.rsplit("/git/refs/tags/", 1)[1]
            if tag not in state["tags"]:
                fail(1, "gh: Not Found (HTTP 404)")
            del state["tags"][tag]

        elif method == "POST" and endpoint.endswith("/git/refs"):
            f = fields()
            assert f["ref"].startswith("refs/tags/")
            tag = f["ref"].removeprefix("refs/tags/")
            assert tag not in state["tags"], f"ref {tag} already exists"
            state["tags"][tag] = f["sha"]

        else:
            fail(2, f"unexpected api call: {args}")

    elif args[:2] == ["cache", "list"]:
        out(state["caches"])
    elif args[:2] == ["cache", "delete"]:
        state["caches"] = [c for c in state["caches"] if str(c["id"]) != args[-1]]
    elif args[:2] == ["run", "list"]:
        out(state["runs"])
    elif args[:2] == ["release", "create"]:
        tag = args[2]
        is_draft = "--draft" in args
        files = [a for a in args[3:] if "/dist/" in a]
        if not is_draft:
            assert "--verify-tag" in args and tag in state["tags"]
        rel = {
            "id": next_id("next_release_id"),
            "tag_name": tag,
            "target_commitish": option("--target", "nx2"),
            "name": option("--title"),
            "body": open(option("--notes-file")).read(),
            "draft": is_draft,
            "prerelease": "--prerelease" in args,
            "latest": "--latest=false" not in args,
            "created_at": now_iso(),
            "published_at": None if is_draft else now_iso(),
            "updated_at": now_iso(),
            "assets": [],
        }
        state["releases"].append(rel)
        if state.get("fail_draft_create"):
            # Simulate an interrupted upload halfway through attaching assets to the draft.
            for f in files[:1]:
                rel["assets"].append(make_asset(os.path.basename(f), open(f).read()))
            fail(1, "gh: HTTP 500 during asset upload")
        for f in files:
            rel["assets"].append(make_asset(os.path.basename(f), open(f).read()))
        # Creating a draft NEVER creates a git tag.
        out(f"https://github.com/test/lichii/releases/tag/{tag}")
    elif args[:2] == ["release", "upload"]:
        assert "--clobber" not in args
        if state.get("fail_upload"):
            fail(1, "gh: HTTP 500 during upload")
        tag = args[2]
        rel = find_published_by_tag(tag)
        assert rel is not None
        files = args[3:args.index("--repo")]
        existing = {a["name"] for a in rel["assets"]}
        for f in files:
            name = os.path.basename(f)
            assert name not in existing, "an upload without --clobber fails on a taken name"
            rel["assets"].append(make_asset(name, open(f).read()))
    else:
        fail(2, f"unexpected command: {args}")

    finish()
    ''').lstrip()


def make_notes(sha, built="2026-12-18 12:42 UTC", tag="nightly", assets=()):
    lines = [f"Nightly build of `nx2` at {sha}, built {built}."]
    for name in assets:
        lines.append(f"- [{name}](https://github.com/test/lichii/releases/download/{tag}/{name})")
    return "\n".join(lines) + "\n"


class NightlyScripts(unittest.TestCase):
    def setUp(self):
        self.dir = pathlib.Path(tempfile.mkdtemp())
        (self.dir / "bin").mkdir()
        gh = self.dir / "bin" / "gh"
        gh.write_text(FAKE_GH)
        gh.chmod(0o755)
        self.state_path = self.dir / "state.json"
        self.summary = self.dir / "summary.md"
        self.env = dict(os.environ, FAKE_GH_STATE=str(self.state_path),
                        GITHUB_REPOSITORY="test/lichii",
                        GITHUB_STEP_SUMMARY=str(self.summary),
                        NIGHTLY_RETRY_DELAY="0",
                        PATH=f"{self.dir / 'bin'}{os.pathsep}{os.environ['PATH']}")

    def tearDown(self):
        subprocess.run(["rm", "-rf", str(self.dir)], check=True)

    def save(self, **state):
        state.setdefault("log", [])
        state.setdefault("runs", [])
        state.setdefault("tags", {})
        state.setdefault("releases", [])
        state.setdefault("next_release_id", 100)
        state.setdefault("next_asset_id", 1000)
        self.state_path.write_text(json.dumps(state))

    def load(self):
        return json.loads(self.state_path.read_text())

    def check(self, force=False, today="2026-12-18", expect_ok=True):
        env = dict(self.env, NIGHTLY_TODAY=today)
        result = subprocess.run([str(HERE / "nightly-check.sh"), "nx2", str(force).lower()],
                                env=env, capture_output=True, text=True)
        if expect_ok:
            self.assertEqual(result.returncode, 0, result.stderr)
            return dict(line.split("=", 1) for line in result.stdout.split())
        return result

    def publish(self, commit, notes, *files, title="Nightly · 18 Dec 2026 · 12:42 UTC", content_tag=""):
        notes_file = self.dir / "notes.md"
        notes_file.write_text(notes)
        dist = self.dir / "dist"
        if dist.exists():
            subprocess.run(["rm", "-rf", str(dist)], check=True)
        dist.mkdir()
        paths = []
        for name in files:
            path = dist / name
            path.write_text(f"{content_tag or commit}:{name}")
            paths.append(str(path))
        return subprocess.run([str(HERE / "publish-nightly.sh"), commit, title,
                               str(notes_file), *paths],
                              env=self.env, capture_output=True, text=True)

    @staticmethod
    def run_of(sha, status="completed", conclusion="success", test=False,
               created_at="2026-12-18T12:42:59Z", url="https://github.com/test/lichii/actions/runs/1"):
        return {"displayTitle": f"release-binaries nightly{' test' if test else ''} {sha}",
                "status": status, "conclusion": conclusion, "createdAt": created_at, "url": url}

    @staticmethod
    def release_of(sha, *assets, tag="nightly", rid=10, built="2026-12-18 12:42 UTC",
                   published_at="2026-12-10T16:20:09Z", updated_at="2026-12-18T12:59:41Z",
                   title="Nightly · 18 Dec 2026 · 12:42 UTC", notes=None, draft=False):
        return {
            "id": rid,
            "tag_name": tag,
            "target_commitish": "nx2",
            "name": title,
            "body": notes if notes is not None else make_notes(sha, built=built, tag=tag, assets=assets),
            "draft": draft,
            "prerelease": True,
            "latest": False,
            "created_at": updated_at,
            "published_at": published_at,
            "updated_at": updated_at,
            "assets": [
                {"id": 500 + i, "name": name, "updated_at": updated_at, "content": f"{sha}:{name}"}
                for i, name in enumerate(assets)
            ],
        }

    # --- nightly-check.sh schedule & deduplication ---

    def test_no_build_when_todays_nightly_has_the_head(self):
        # Original published_at is Dec 10, but notes show today's Dec 18 build -> skip.
        self.save(head=NEW, tags={"nightly": NEW},
                  releases=[self.release_of(NEW, built="2026-12-18 12:42 UTC",
                                            published_at="2026-12-10T16:20:09Z")])
        self.assertEqual(self.check(today="2026-12-18"), {"sha": NEW, "dispatch": "false"})

    def test_daily_refresh_builds_on_next_utc_day_even_when_head_unchanged(self):
        self.save(head=NEW, tags={"nightly": NEW},
                  releases=[self.release_of(NEW, built="2026-12-18 12:42 UTC")],
                  runs=[self.run_of(NEW, conclusion="success", created_at="2026-12-18T12:42:59Z")])
        self.assertEqual(self.check(today="2026-12-19"), {"sha": NEW, "dispatch": "true"})

    def test_same_day_new_commit_builds_immediately(self):
        self.save(head=NEW, tags={"nightly": OLD},
                  releases=[self.release_of(OLD, built="2026-12-18 00:42 UTC")],
                  runs=[self.run_of(OLD, conclusion="success", created_at="2026-12-18T00:42:59Z")])
        self.assertEqual(self.check(today="2026-12-18"), {"sha": NEW, "dispatch": "true"})

    def test_legacy_notes_without_built_timestamp_trigger_fresh_build(self):
        self.save(head=NEW, tags={"nightly": NEW},
                  releases=[self.release_of(NEW, notes=f"Nightly build of `nx2` at {NEW}.")])
        self.assertEqual(self.check(today="2026-12-18"), {"sha": NEW, "dispatch": "true"})

    def test_build_when_only_the_tag_has_the_head(self):
        self.save(head=NEW, tags={"nightly": NEW},
                  runs=[self.run_of(NEW, conclusion="cancelled", created_at="2026-12-18T00:42:00Z")])
        self.assertEqual(self.check(today="2026-12-18"), {"sha": NEW, "dispatch": "true"})
        self.save(head=NEW, tags={"nightly": NEW},
                  releases=[self.release_of(OLD, built="2026-12-18 00:42 UTC")])
        self.assertEqual(self.check(today="2026-12-18"), {"sha": NEW, "dispatch": "true"})

    def test_non_404_error_fails_check_instead_of_treating_as_missing(self):
        self.save(head=NEW, fail_release_get_status=500)
        result = self.check(today="2026-12-18", expect_ok=False)
        self.assertNotEqual(result.returncode, 0)

    def test_test_runs_do_not_block_the_nightly(self):
        for status, conclusion in (("in_progress", ""), ("completed", "success"),
                                   ("completed", "failure")):
            with self.subTest(status=status, conclusion=conclusion):
                self.save(head=NEW, tags={"nightly": OLD},
                          releases=[self.release_of(OLD, built="2026-12-18 00:42 UTC")],
                          runs=[self.run_of(NEW, status, conclusion, test=True,
                                            created_at="2026-12-18T04:42:00Z")])
                self.assertEqual(self.check(today="2026-12-18")["dispatch"], "true")

    def test_active_run_blocks_across_utc_midnight(self):
        for status in ("queued", "in_progress"):
            with self.subTest(status=status):
                self.save(head=NEW, tags={"nightly": NEW},
                          releases=[self.release_of(NEW, built="2026-12-18 12:42 UTC")],
                          runs=[self.run_of(NEW, status=status, conclusion="",
                                            created_at="2026-12-18T23:55:00Z")])
                self.assertEqual(self.check(today="2026-12-19")["dispatch"], "false")

    def test_same_day_completed_run_blocks_unless_cancelled_and_retries_next_day(self):
        for conclusion, same_day_dispatch, next_day_dispatch in (
            ("failure", "false", "true"),
            ("success", "false", "true"),
            ("cancelled", "true", "true"),
        ):
            with self.subTest(conclusion=conclusion):
                self.save(head=NEW, tags={"nightly": OLD},
                          releases=[self.release_of(OLD, built="2026-12-18 00:42 UTC")],
                          runs=[self.run_of(NEW, status="completed", conclusion=conclusion,
                                            created_at="2026-12-18T04:42:00Z")])
                self.assertEqual(self.check(today="2026-12-18")["dispatch"], same_day_dispatch)
                self.assertEqual(self.check(today="2026-12-19")["dispatch"], next_day_dispatch)

    def test_force_builds_anyway(self):
        self.save(head=NEW, tags={"nightly": NEW},
                  releases=[self.release_of(NEW, built="2026-12-18 12:42 UTC")],
                  runs=[self.run_of(NEW, conclusion="failure", created_at="2026-12-18T12:42:00Z")])
        self.assertEqual(self.check(force=True, today="2026-12-18"), {"sha": NEW, "dispatch": "true"})

    def test_summary_links_the_failed_run_that_prevented_a_retry(self):
        url = "https://github.com/test/lichii/actions/runs/123"
        run = self.run_of(NEW, conclusion="failure", created_at="2026-12-18T04:42:00Z", url=url)
        self.save(head=NEW, tags={"nightly": OLD},
                  releases=[self.release_of(OLD, built="2026-12-18 00:42 UTC")],
                  runs=[run])
        self.assertEqual(self.check(today="2026-12-18")["dispatch"], "false")
        summary = self.summary.read_text()
        self.assertIn("failure", summary)
        self.assertIn(url, summary)

    # --- publish-nightly.sh first publish, same-day update, daily rollover & recovery ---

    def test_first_publish_stages_draft_tags_commit_then_publishes_prerelease(self):
        self.save(head=NEW, now="2026-12-18T00:55:00Z")
        notes = make_notes(NEW, built="2026-12-18 00:42 UTC",
                           assets=("lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip"))
        result = self.publish(NEW, notes, "lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip",
                              title="Nightly · 18 Dec 2026 · 00:42 UTC")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = self.load()
        self.assertEqual(state["tags"], {"nightly": NEW})
        self.assertEqual(len(state["releases"]), 1)
        rel = state["releases"][0]
        self.assertEqual(rel["tag_name"], "nightly")
        self.assertFalse(rel["draft"])
        self.assertTrue(rel["prerelease"])
        self.assertFalse(rel["latest"])
        self.assertEqual(rel["published_at"], "2026-12-18T00:55:00Z")
        self.assertEqual(sorted(a["name"] for a in rel["assets"]),
                         ["lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip"])

    def test_same_day_update_replaces_in_place_without_creating_second_release(self):
        self.save(head=NEW, tags={"nightly": OLD}, now="2026-12-18T12:59:00Z",
                  releases=[self.release_of(OLD, "lichii-linux-x86_64.AppImage",
                                            "lichii-dropped.zip",
                                            "lichii-windows-x86_64.zip.next",
                                            rid=42, built="2026-12-18 00:42 UTC",
                                            published_at="2026-12-18T00:55:00Z")])
        notes = make_notes(NEW, built="2026-12-18 12:42 UTC",
                           assets=("lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip"))
        result = self.publish(NEW, notes, "lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip",
                              title="Nightly · 18 Dec 2026 · 12:42 UTC")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = self.load()
        self.assertEqual(state["tags"], {"nightly": NEW})
        self.assertEqual(len(state["releases"]), 1)
        rel = state["releases"][0]
        self.assertEqual(rel["id"], 42)
        self.assertEqual(rel["tag_name"], "nightly")
        self.assertEqual(rel["published_at"], "2026-12-18T00:55:00Z")
        self.assertEqual(sorted(a["name"] for a in rel["assets"]),
                         ["lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip"])
        self.assertIn(NEW, rel["body"])
        self.assertFalse(rel["latest"])
        # Order: leftover .next removed -> .next uploaded -> replaced/renamed -> tag moved -> notes edited.
        log = state["log"]
        steps = [" ".join(call[:2]) for call in log]
        upload = steps.index("release upload")
        self.assertEqual(sorted(os.path.basename(f) for f in log[upload][3:5]),
                         ["lichii-linux-x86_64.AppImage.next", "lichii-windows-x86_64.zip.next"])
        renames = [i for i, call in enumerate(log)
                   if "PATCH" in call and any("/releases/assets/" in a for a in call)]
        move = next(i for i, call in enumerate(log)
                    if "PATCH" in call and any(a.endswith("/git/refs/tags/nightly") for a in call))
        edit = next(i for i, call in enumerate(log)
                    if "PATCH" in call and any(a.endswith("/releases/42") for a in call))
        self.assertEqual(len(renames), 2)
        self.assertLess(upload, min(renames))
        self.assertLess(max(renames), move)
        self.assertLess(move, edit)

    def test_failed_same_day_upload_keeps_published_files_intact(self):
        self.save(head=NEW, tags={"nightly": OLD}, fail_upload=True,
                  releases=[self.release_of(OLD, "lichii-linux-x86_64.AppImage",
                                            rid=42, built="2026-12-18 00:42 UTC")])
        notes = make_notes(NEW, built="2026-12-18 12:42 UTC", assets=("lichii-linux-x86_64.AppImage",))
        result = self.publish(NEW, notes, "lichii-linux-x86_64.AppImage")
        self.assertNotEqual(result.returncode, 0)
        state = self.load()
        self.assertEqual(state["tags"]["nightly"], OLD)
        self.assertEqual([a["name"] for a in state["releases"][0]["assets"]],
                         ["lichii-linux-x86_64.AppImage"])
        self.assertIn(OLD, state["releases"][0]["body"])

    def test_next_day_rollover_archives_yesterday_with_true_build_date_not_dec10_published_at(self):
        # Simulates the first live migration: published_at is Dec 10, true build date is Dec 18.
        old_rel = self.release_of(OLD, "lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip",
                                  "lichii-stray.zip.next",
                                  rid=476961057, built="2026-12-18 12:42 UTC",
                                  published_at="2026-12-10T16:20:09Z",
                                  updated_at="2026-12-18T12:59:41Z",
                                  title="Nightly · 18 Dec 2026 · 12:42 UTC")
        self.save(head=OLD, tags={"nightly": OLD}, now="2026-12-19T00:55:00Z", releases=[old_rel])

        # Unchanged SHA on Dec 19!
        notes = make_notes(OLD, built="2026-12-19 00:42 UTC",
                           assets=("lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip"))
        result = self.publish(OLD, notes, "lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip",
                              title="Nightly · 19 Dec 2026 · 00:42 UTC", content_tag="dec19")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = self.load()

        # Exactly two published releases: Dec 18 archived + Dec 19 nightly; no drafts.
        self.assertEqual(len(state["releases"]), 2)
        self.assertFalse(any(r["draft"] for r in state["releases"]))
        by_tag = {r["tag_name"]: r for r in state["releases"]}
        self.assertEqual(set(by_tag), {"nightly-2026-12-18", "nightly"})

        archived = by_tag["nightly-2026-12-18"]
        self.assertEqual(archived["id"], 476961057)
        self.assertEqual(state["tags"]["nightly-2026-12-18"], OLD)
        self.assertTrue(archived["prerelease"])
        self.assertFalse(archived["latest"])
        # Stray .next dropped; real Dec 18 assets remain intact and downloadable.
        self.assertEqual(sorted(a["name"] for a in archived["assets"]),
                         ["lichii-linux-x86_64.AppImage", "lichii-windows-x86_64.zip"])
        self.assertEqual(archived["assets"][0]["content"], f"{OLD}:lichii-linux-x86_64.AppImage")
        self.assertIn("/releases/download/nightly-2026-12-18/lichii-linux-x86_64.AppImage", archived["body"])
        self.assertNotIn("/releases/download/nightly/", archived["body"])

        current = by_tag["nightly"]
        self.assertNotEqual(current["id"], archived["id"])
        self.assertEqual(state["tags"]["nightly"], OLD)
        self.assertEqual(current["published_at"], "2026-12-19T00:55:00Z")
        self.assertTrue(current["prerelease"])
        self.assertFalse(current["latest"])
        self.assertEqual(current["name"], "Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertEqual(current["assets"][0]["content"], "dec19:lichii-linux-x86_64.AppImage")
        self.assertIn("/releases/download/nightly/lichii-linux-x86_64.AppImage", current["body"])

        # Verify staging draft created BEFORE old release was retagged, and old release retagged
        # BEFORE draft was published as nightly.
        log = state["log"]
        draft_create = next(i for i, c in enumerate(log) if c[:2] == ["release", "create"])
        archive_patch = next(i for i, c in enumerate(log)
                             if "PATCH" in c and any(a.endswith("/releases/476961057") for a in c))
        publish_patch = next(i for i, c in enumerate(log)
                             if "PATCH" in c and any(a.endswith(f"/releases/{current['id']}") for a in c))
        self.assertLess(draft_create, archive_patch)
        self.assertLess(archive_patch, publish_patch)

    def test_legacy_migration_without_built_line_uses_asset_updated_at_not_published_at(self):
        legacy = self.release_of(OLD, "lichii-linux-x86_64.AppImage", rid=50,
                                 notes=f"Nightly build of `nx2` at {OLD}.",
                                 published_at="2026-12-10T16:20:09Z",
                                 updated_at="2026-12-17T22:00:00Z")
        self.save(head=NEW, tags={"nightly": OLD}, now="2026-12-18T00:55:00Z", releases=[legacy])
        notes = make_notes(NEW, built="2026-12-18 00:42 UTC", assets=("lichii-linux-x86_64.AppImage",))
        result = self.publish(NEW, notes, "lichii-linux-x86_64.AppImage",
                              title="Nightly · 18 Dec 2026 · 00:42 UTC")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = self.load()
        self.assertEqual({r["tag_name"] for r in state["releases"]}, {"nightly-2026-12-17", "nightly"})

    def test_multi_day_and_same_day_sequence_keeps_one_release_per_utc_day(self):
        self.save(head=OLD, now="2026-12-18T00:55:00Z")
        # Day 1, build 1
        r = self.publish(OLD, make_notes(OLD, built="2026-12-18 00:42 UTC", assets=("a.zip",)),
                         "a.zip", title="Nightly · 18 Dec 2026 · 00:42 UTC", content_tag="d1b1")
        self.assertEqual(r.returncode, 0, r.stderr)
        # Day 1, build 2 (same day -> in place)
        state = self.load()
        state["now"] = "2026-12-18T12:55:00Z"
        self.state_path.write_text(json.dumps(state))
        r = self.publish(NEW, make_notes(NEW, built="2026-12-18 12:42 UTC", assets=("a.zip",)),
                         "a.zip", title="Nightly · 18 Dec 2026 · 12:42 UTC", content_tag="d1b2")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(self.load()["releases"]), 1)
        # Day 2, build 1 (rollover)
        state = self.load()
        state["now"] = "2026-12-19T00:55:00Z"
        self.state_path.write_text(json.dumps(state))
        r = self.publish(NEW, make_notes(NEW, built="2026-12-19 00:42 UTC", assets=("a.zip",)),
                         "a.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC", content_tag="d2b1")
        self.assertEqual(r.returncode, 0, r.stderr)
        # Day 2, build 2 (same day -> in place)
        state = self.load()
        state["now"] = "2026-12-19T08:55:00Z"
        self.state_path.write_text(json.dumps(state))
        r = self.publish(THIRD, make_notes(THIRD, built="2026-12-19 08:42 UTC", assets=("a.zip",)),
                         "a.zip", title="Nightly · 19 Dec 2026 · 08:42 UTC", content_tag="d2b2")
        self.assertEqual(r.returncode, 0, r.stderr)
        # Day 3, build 1 (rollover, unchanged SHA)
        state = self.load()
        state["now"] = "2026-12-20T00:55:00Z"
        self.state_path.write_text(json.dumps(state))
        r = self.publish(THIRD, make_notes(THIRD, built="2026-12-20 00:42 UTC", assets=("a.zip",)),
                         "a.zip", title="Nightly · 20 Dec 2026 · 00:42 UTC", content_tag="d3b1")
        self.assertEqual(r.returncode, 0, r.stderr)

        final = self.load()
        by_tag = {rel["tag_name"]: rel for rel in final["releases"]}
        self.assertEqual(set(by_tag), {"nightly-2026-12-18", "nightly-2026-12-19", "nightly"})
        self.assertEqual(by_tag["nightly-2026-12-18"]["assets"][0]["content"], "d1b2:a.zip")
        self.assertEqual(by_tag["nightly-2026-12-19"]["assets"][0]["content"], "d2b2:a.zip")
        self.assertEqual(by_tag["nightly"]["assets"][0]["content"], "d3b1:a.zip")

    def test_failed_rollover_upload_leaves_live_nightly_untouched_and_cleans_draft(self):
        old_rel = self.release_of(OLD, "a.zip", "b.zip", rid=42, built="2026-12-18 12:42 UTC")
        self.save(head=NEW, tags={"nightly": OLD}, fail_draft_create=True, releases=[old_rel])
        notes = make_notes(NEW, built="2026-12-19 00:42 UTC", assets=("a.zip", "b.zip"))
        result = self.publish(NEW, notes, "a.zip", "b.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertNotEqual(result.returncode, 0)
        state = self.load()
        self.assertEqual(state["tags"], {"nightly": OLD})
        self.assertEqual(len(state["releases"]), 1)
        self.assertEqual(state["releases"][0]["tag_name"], "nightly")
        self.assertEqual(sorted(a["name"] for a in state["releases"][0]["assets"]), ["a.zip", "b.zip"])

    def test_failed_archive_patch_leaves_live_nightly_untouched_and_cleans_draft(self):
        old_rel = self.release_of(OLD, "a.zip", rid=42, built="2026-12-18 12:42 UTC")
        self.save(head=NEW, tags={"nightly": OLD}, fail_archive_patch=True, releases=[old_rel])
        notes = make_notes(NEW, built="2026-12-19 00:42 UTC", assets=("a.zip",))
        result = self.publish(NEW, notes, "a.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertNotEqual(result.returncode, 0)
        state = self.load()
        self.assertEqual(len(state["releases"]), 1)
        self.assertEqual(state["releases"][0]["tag_name"], "nightly")
        self.assertFalse(state["releases"][0]["draft"])

    def test_abandoned_staging_draft_is_cleaned_up_on_next_run(self):
        old_rel = self.release_of(OLD, "a.zip", rid=42, built="2026-12-18 12:42 UTC")
        abandoned = self.release_of(NEW, "a.zip", rid=99, tag="nightly-staging", draft=True,
                                    built="2026-12-19 00:42 UTC")
        self.save(head=NEW, tags={"nightly": OLD}, releases=[old_rel, abandoned])
        notes = make_notes(NEW, built="2026-12-19 04:42 UTC", assets=("a.zip",))
        result = self.publish(NEW, notes, "a.zip", title="Nightly · 19 Dec 2026 · 04:42 UTC")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = self.load()
        self.assertFalse(any(r["draft"] for r in state["releases"]))
        self.assertEqual({r["tag_name"] for r in state["releases"]}, {"nightly-2026-12-18", "nightly"})

    def test_transient_publish_failure_retries_in_place_and_persistent_failure_rolls_back(self):
        # Transient 1-time 502 on draft publish recovers within the same run.
        old_rel = self.release_of(OLD, "a.zip", rid=42, built="2026-12-18 12:42 UTC")
        self.save(head=NEW, tags={"nightly": OLD}, fail_publish_draft_times=1, releases=[old_rel])
        notes = make_notes(NEW, built="2026-12-19 00:42 UTC", assets=("a.zip",))
        result = self.publish(NEW, notes, "a.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual({r["tag_name"] for r in self.load()["releases"]},
                         {"nightly-2026-12-18", "nightly"})

        # Exhausted retries on draft publish roll back the archive so /releases/tags/nightly stays live.
        old_rel2 = self.release_of(OLD, "a.zip", rid=43, built="2026-12-18 12:42 UTC")
        self.save(head=NEW, tags={"nightly": OLD}, fail_publish_draft_times=5, releases=[old_rel2])
        result = self.publish(NEW, notes, "a.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertNotEqual(result.returncode, 0)
        mid = self.load()
        self.assertEqual(mid["tags"], {"nightly": OLD})
        self.assertEqual(len(mid["releases"]), 1)
        self.assertEqual(mid["releases"][0]["id"], 43)
        self.assertEqual(mid["releases"][0]["tag_name"], "nightly")
        self.assertFalse(mid["releases"][0]["draft"])
        self.assertIn("/releases/download/nightly/a.zip", mid["releases"][0]["body"])
        self.assertEqual([a["name"] for a in mid["releases"][0]["assets"]], ["a.zip"])

        # Exhausted retries on final tag move also roll back the archive cleanly even when ref
        # writes keep failing, because refs/tags/nightly never moved away from OLD.
        old_rel3 = self.release_of(OLD, "a.zip", rid=44, built="2026-12-18 12:42 UTC")
        self.save(head=NEW, tags={"nightly": OLD}, fail_move_nightly_times=10, releases=[old_rel3])
        result_tag = self.publish(NEW, notes, "a.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertNotEqual(result_tag.returncode, 0)
        mid_tag = self.load()
        self.assertEqual(mid_tag["tags"], {"nightly": OLD})
        self.assertEqual([r["tag_name"] for r in mid_tag["releases"]], ["nightly"])

        # If draft publication committed on GitHub before returning errors across retries, do NOT
        # roll back the nightly ref away from the newly published release.
        old_rel4 = self.release_of(OLD, "a.zip", rid=45, built="2026-12-18 12:42 UTC")
        self.save(head=NEW, tags={"nightly": OLD}, fail_after_publish_commit_times=5, releases=[old_rel4])
        result_commit = self.publish(NEW, notes, "a.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertEqual(result_commit.returncode, 0, result_commit.stderr)
        committed = self.load()
        self.assertEqual(committed["tags"], {"nightly-2026-12-18": OLD, "nightly": NEW})
        self.assertEqual({r["tag_name"] for r in committed["releases"]},
                         {"nightly-2026-12-18", "nightly"})

        # Subsequent retry completes the rollover cleanly.
        mid["fail_publish_draft_times"] = 0
        self.state_path.write_text(json.dumps(mid))
        result2 = self.publish(NEW, notes, "a.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertEqual(result2.returncode, 0, result2.stderr)
        final = self.load()
        self.assertEqual({r["tag_name"] for r in final["releases"]},
                         {"nightly-2026-12-18", "nightly"})

    def test_hard_kill_after_archive_triggers_same_day_automatic_recovery(self):
        # Simulates a runner SIGKILL between archiving yesterday and publishing the staged draft:
        # /releases/tags/nightly is 404 while nightly-2026-12-18 exists, and today's run failed.
        archived = self.release_of(OLD, "a.zip", rid=42, tag="nightly-2026-12-18",
                                   built="2026-12-18 12:42 UTC")
        abandoned = self.release_of(NEW, "a.zip", rid=99, tag="nightly-staging", draft=True,
                                    built="2026-12-19 00:42 UTC")
        failed_today = self.run_of(NEW, status="completed", conclusion="failure",
                                   created_at="2026-12-19T00:42:59Z")
        self.save(head=NEW, tags={"nightly-2026-12-18": OLD, "nightly": OLD},
                  releases=[archived, abandoned], runs=[failed_today])

        # Unattended 4-hour check does NOT suppress the failed SHA when nightly is missing.
        self.assertEqual(self.check(today="2026-12-19"), {"sha": NEW, "dispatch": "true"})
        self.assertIn("Recovery:", self.summary.read_text())

        # Still blocks if a recovery run is already queued or in progress.
        active = self.run_of(NEW, status="in_progress", conclusion="",
                             created_at="2026-12-19T04:42:59Z")
        state = self.load()
        state["runs"].insert(0, active)
        self.state_path.write_text(json.dumps(state))
        self.assertEqual(self.check(today="2026-12-19")["dispatch"], "false")

        # When the recovery run publishes, it keeps nightly-2026-12-18 intact and restores nightly.
        notes = make_notes(NEW, built="2026-12-19 04:42 UTC", assets=("a.zip",))
        result = self.publish(NEW, notes, "a.zip", title="Nightly · 19 Dec 2026 · 04:42 UTC")
        self.assertEqual(result.returncode, 0, result.stderr)
        final = self.load()
        self.assertFalse(any(r["draft"] for r in final["releases"]))
        self.assertEqual({r["tag_name"] for r in final["releases"]},
                         {"nightly-2026-12-18", "nightly"})

    def test_archive_tag_collision_preserves_existing_history(self):
        existing_archive = self.release_of(OLD, "old.zip", rid=10, tag="nightly-2026-12-18",
                                           built="2026-12-18 00:42 UTC")
        live = self.release_of(NEW, "a.zip", rid=42, tag="nightly", built="2026-12-18 12:42 UTC")
        # Also test a bare git ref without a release occupying -2: must pick -3 without overwriting -2.
        self.save(head=THIRD,
                  tags={"nightly-2026-12-18": OLD, "nightly-2026-12-18-2": OLD, "nightly": NEW},
                  releases=[existing_archive, live])
        notes = make_notes(THIRD, built="2026-12-19 00:42 UTC", assets=("a.zip",))
        result = self.publish(THIRD, notes, "a.zip", title="Nightly · 19 Dec 2026 · 00:42 UTC")
        self.assertEqual(result.returncode, 0, result.stderr)
        state = self.load()
        self.assertEqual({r["tag_name"] for r in state["releases"]},
                         {"nightly-2026-12-18", "nightly-2026-12-18-3", "nightly"})
        self.assertEqual(state["tags"]["nightly-2026-12-18-2"], OLD)
        self.assertEqual(state["tags"]["nightly-2026-12-18-3"], NEW)

    def test_refuses_stale_older_day_retry(self):
        live = self.release_of(NEW, "a.zip", rid=42, built="2026-12-19 00:42 UTC")
        self.save(head=NEW, tags={"nightly": NEW}, releases=[live])
        stale_notes = make_notes(OLD, built="2026-12-18 23:55 UTC", assets=("a.zip",))
        result = self.publish(OLD, stale_notes, "a.zip", title="Nightly · 18 Dec 2026 · 23:55 UTC")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.load()["releases"][0]["tag_name"], "nightly")
        self.assertIn(NEW, self.load()["releases"][0]["body"])

    def test_refuses_stale_older_day_retry_when_nightly_missing_but_newer_archive_exists(self):
        archived = self.release_of(NEW, "a.zip", rid=42, tag="nightly-2026-12-20",
                                   built="2026-12-20 00:42 UTC")
        self.save(head=OLD, tags={"nightly-2026-12-20": NEW}, releases=[archived])
        stale_notes = make_notes(OLD, built="2026-12-19 23:55 UTC", assets=("a.zip",))
        result = self.publish(OLD, stale_notes, "a.zip", title="Nightly · 19 Dec 2026 · 23:55 UTC")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual([r["tag_name"] for r in self.load()["releases"]], ["nightly-2026-12-20"])

    def test_refuses_bad_sha_missing_commit_or_missing_built_timestamp(self):
        self.save(head=NEW, tags={"nightly": OLD})
        self.assertNotEqual(
            self.publish(NEW, "Nightly build, built 2026-12-18 12:42 UTC.", "a.zip").returncode, 0)
        self.assertNotEqual(
            self.publish(NEW, f"Nightly build of `nx2` at {NEW}.", "a.zip").returncode, 0)
        self.assertNotEqual(
            self.publish(NEW[:7], f"at {NEW[:7]}, built 2026-12-18 12:42 UTC.", "a.zip").returncode, 0)
        self.assertEqual(self.load()["tags"], {"nightly": OLD})
        self.assertEqual(self.load()["releases"], [])

    # --- prune-caches.sh ---

    def prune(self, saved):
        return subprocess.run([str(HERE / "prune-caches.sh"), "^objects-linux-", saved],
                              env=dict(self.env, GITHUB_REF="refs/heads/nx2"),
                              capture_output=True, text=True, check=True)

    def test_concurrent_prunes_keep_the_newest_cache(self):
        caches = [{"id": 1, "key": "objects-linux-old", "createdAt": "2026-12-10T10:00:00Z"},
                  {"id": 2, "key": "objects-linux-stable", "createdAt": "2026-12-10T11:00:00Z"},
                  {"id": 3, "key": "objects-linux-nightly", "createdAt": "2026-12-10T11:05:00Z"},
                  {"id": 4, "key": "cpm-linux-x", "createdAt": "2026-12-10T09:00:00Z"}]
        self.save(caches=caches)
        self.prune("objects-linux-stable")
        self.prune("objects-linux-nightly")
        self.assertEqual([c["id"] for c in self.load()["caches"]], [3, 4])

    def test_prune_keeps_everything_without_the_saved_cache(self):
        caches = [{"id": 1, "key": "objects-linux-old", "createdAt": "2026-12-10T10:00:00Z"}]
        self.save(caches=caches)
        self.prune("objects-linux-missing")
        self.assertEqual(self.load()["caches"], caches)


if __name__ == "__main__":
    sys.exit(unittest.main())
