#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

from dataclasses import replace
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch
from shutil import which

if sys.platform == "linux":
    import fcntl
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import pc_session as pc


BOOT = "[   1.000000] Frontend <Info> main_window.cpp:3269:BootGame: Booting game: 0000000000000001 | dummy | 1"
CLEAN = "[   2.000000] Frontend <Info> main_window.cpp:3585:OnEmulationStopped: Emulation cleanup completed"
CLOSE = "[   2.001000] Frontend <Info> main_window.cpp:8323:closeEvent: Closing frontend after emulation cleanup"


INSIDE = Path(__file__) == Path("/tools/test_pc_session.py") and os.getppid() == 1


@unittest.skipUnless(sys.platform == "linux" and not INSIDE and which("bwrap"), "requires bubblewrap")
class PrivateSessionTest(unittest.TestCase):
    def test_supervision(self):
        with tempfile.TemporaryDirectory() as tmp:
            tools = Path(__file__).resolve().parent
            subprocess.run([
                "/usr/bin/bwrap", "--unshare-net", "--unshare-user", "--unshare-pid",
                "--new-session", "--cap-drop", "ALL", "--clearenv",
                "--ro-bind", "/usr", "/usr", "--symlink", "usr/lib", "/lib",
                "--symlink", "usr/lib64", "/lib64", "--proc", "/proc", "--dev", "/dev",
                "--ro-bind", str(tools), "/tools", "--bind", tmp, "/tmp", "--remount-ro", "/",
                "/usr/bin/python3", "-IB", "/tools/test_pc_session.py", "SessionTest", "-v",
            ], check=True, env={}, stdin=subprocess.DEVNULL)


@unittest.skipUnless(INSIDE, "run by PrivateSessionTest in a private PID namespace")
class SessionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.profile = self.root / "profile"
        self.profile.mkdir()
        self.log = self.profile / "session.log"
        self.log.write_text("\n".join([BOOT, CLEAN, CLOSE]))
        self.exe = Path(sys.executable).resolve()
        self.child = subprocess.Popen(
            [self.exe, "-IB", "-c", "import sys; sys.exit(int(sys.stdin.read() or 0))"],
            cwd=self.root, stdin=subprocess.PIPE, env={},
        )
        self.addCleanup(self.child.wait)
        self.addCleanup(self.child.stdin.close)
        identity = pc.Identity.read(self.child, self.exe, self.root)
        self.session = pc.Session(self.root, identity, "run-1", "dummy", "0000000000000001", False)

    def flush(self, session, **overrides):
        path = self.root / ("intervals.bin" if session.recorder else "checkpoints.json")
        if session.recorder:
            path.write_bytes(b"synthetic")
        else:
            pc.write_record(path, {"run": session.run_id, "route": session.route,
                                   "title": session.title, "marker": "end"})
        pc.write_record(self.root / "end.json", {
            "run": session.run_id, "route": session.route, "title": session.title,
            "count": 2 if session.recorder else 0, "loss": 0, "sha256": pc.digest(path),
            "recorder": session.recorder, **overrides,
        })

    def ready(self, session):
        session.before_close(self.child, self.exe, self.root, writes_idle=True)

    def close(self, session, status=0):
        start = time.monotonic()
        self.child.stdin.write(str(status).encode())
        self.child.stdin.close()
        session.wait_for_close(self.child, start, self.log, self.profile)

    def test_clean(self):
        self.flush(self.session)
        self.ready(self.session)
        self.close(self.session)
        saved = json.loads((self.root / "exit.json").read_bytes())
        self.assertEqual(saved["status"], 0)
        self.assertEqual(saved["log"], pc.digest(self.log))
        self.assertEqual(saved["identity"]["pid"], self.child.pid)

    def test_identity_and_pending_writes(self):
        self.flush(self.session)
        for update in [{"pid": self.child.pid + 1}, {"start_ticks": 0}, {"binary": ""}]:
            bad = replace(self.session.identity, **update)
            with self.assertRaises(pc.Hold):
                self.ready(replace(self.session, identity=bad))
        with self.assertRaises(pc.Hold):
            self.session.before_close(self.child, self.exe, self.root, writes_idle=False)
        self.assertIsNone(self.child.poll())
        self.assertFalse((self.root / "close-ready.json").exists())

    def test_flush_missing_or_damaged(self):
        session = replace(self.session, recorder=True)
        with self.assertRaises(FileNotFoundError):
            self.ready(session)
        for update in [{"loss": 1}, {"count": 1}, {"sha256": ""}, {"run": "prior"}]:
            self.flush(session, **update)
            with self.assertRaises(pc.Hold):
                self.ready(session)
            (self.root / "end.json").unlink()
            (self.root / "intervals.bin").unlink()
        self.flush(session)
        self.ready(session)
        (self.root / "intervals.bin").write_bytes(b"changed")
        with self.assertRaisesRegex(pc.Hold, "changed"):
            self.close(session)

    def test_timeout_leaves_child_live(self):
        self.flush(self.session)
        self.ready(self.session)
        with (patch.object(pc.time, "monotonic", return_value=1000.0),
              patch.object(self.child, "wait",
                           side_effect=subprocess.TimeoutExpired(self.child.args, 200.0)) as wait):
            with self.assertRaisesRegex(pc.Hold, "timed out"):
                self.session.wait_for_close(self.child, 990.0, self.log, self.profile)
            wait.assert_called_once_with(timeout=200.0)
        self.assertIsNone(self.child.poll())
        self.assertFalse((self.root / "exit.json").exists())

    def test_disposable_close_bound_to_verified_identity(self):
        self.flush(self.session)
        self.ready(self.session)
        read_fd, write_fd = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
        self.addCleanup(os.close, read_fd)
        self.addCleanup(os.close, write_fd)
        for wrong in [replace(self.session, title="preflight"), replace(self.session, run_id="old")]:
            with self.assertRaises(pc.Hold):
                wrong.authorize_disposable_close(self.child, self.exe, self.root, write_fd)
        with self.assertRaises(BlockingIOError):
            os.read(read_fd, 96)
        self.session.authorize_disposable_close(self.child, self.exe, self.root, write_fd)
        self.assertTrue(os.read(read_fd, 96).startswith(f"{self.child.pid}:{self.session.title}:".encode()))
        self.assertIsNone(self.child.poll())

    def test_false_success_exit_zero(self):
        self.flush(self.session)
        self.ready(self.session)
        self.log.write_text("\n".join([BOOT, "Settings saved; exiting without emulation cleanup", CLOSE]))
        with self.assertRaisesRegex(pc.Hold, "failed shutdown"):
            self.close(self.session)
        self.assertEqual(self.child.returncode, 0)
        self.assertFalse((self.root / "exit.json").exists())

    def test_missing_and_stale_markers(self):
        for lines in [[BOOT, CLOSE], [CLEAN, CLOSE], [BOOT, CLEAN], [BOOT, CLOSE, CLEAN],
                      [BOOT, CLEAN, BOOT, CLEAN, CLOSE], [BOOT, CLEAN, CLOSE, "exit watchdog"]]:
            self.log.write_text("\n".join(lines))
            with self.assertRaises(pc.Hold):
                pc.check_log(self.log, self.session.title)

    def test_no_game_preflight_is_not_gameplay(self):
        with self.assertRaises(pc.Hold):
            pc.check_log(self.log, "preflight")
        self.log.write_text(CLOSE)
        pc.check_log(self.log, "preflight")
        with self.assertRaises(pc.Hold):
            pc.check_log(self.log, self.session.title)
        for msg in ["SIGTERM: closing without confirmation",
                    "SIGTERM: accepting the open close confirmation"]:
            self.log.write_text(f"{msg}\n{CLOSE}")
            with self.assertRaises(pc.Hold):
                pc.check_log(self.log, "preflight")

    def test_abnormal_exit(self):
        self.flush(self.session)
        self.ready(self.session)
        with self.assertRaisesRegex(pc.Hold, "abnormal"):
            self.close(self.session, status=1)

    def test_open_handle_blocks_exit(self):
        self.flush(self.session)
        self.ready(self.session)
        with self.log.open("rb"), self.assertRaisesRegex(pc.Hold, "handle"):
            self.close(self.session)

    def test_existing_listener_is_never_contacted(self):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.setblocking(False)
            with self.assertRaisesRegex(pc.Hold, "listener"):
                pc.check_idle(listener.getsockname()[1])
            with self.assertRaises(BlockingIOError):
                listener.accept()

    def test_active_and_unknown_profile_locks(self):
        lock = self.profile / "eden_log.txt.lock"
        with lock.open("xb") as stream:
            fcntl.flock(stream.fileno(), fcntl.LOCK_EX)
            with self.assertRaisesRegex(pc.Hold, "profile lock held"):
                pc.check_profile_locks([self.profile])
        pc.check_profile_locks([self.profile])
        (self.profile / "unknown.lock").touch()
        with self.assertRaisesRegex(pc.Hold, "unrecognized"):
            pc.check_profile_locks([self.profile])


def load_tests(loader, tests, pattern):
    return loader.loadTestsFromTestCase(SessionTest if INSIDE else PrivateSessionTest)


if __name__ == "__main__":
    if Path(__file__) == Path("/tools/test_pc_session.py") and not INSIDE:
        raise SystemExit("missing private PID namespace")
    unittest.main()
