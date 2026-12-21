#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check one supervised Linux child. Never signal a process or attach to a session."""

from dataclasses import asdict, dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pc_profile import Hold, directory, private_directory, write_record


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def check_idle(port=6545):
    for table in ["tcp", "tcp6"]:
        for line in Path(f"/proc/net/{table}").read_text().splitlines()[1:]:
            fields = line.split()
            if fields[3] == "0A" and int(fields[1].split(":")[1], 16) == port:
                raise Hold("debug listener already present")
    for comm in Path("/proc").glob("[0-9]*/comm"):
        try:
            name = comm.read_text(errors="replace").strip().lower()
        except FileNotFoundError:
            continue
        if name in {"lichii", "eden", "eden-cli", "lichii-cli", "yuzu"} or name.startswith("lichii-"):
            raise Hold("another emulator is running")


def check_profile_locks(roots):
    held = set()
    for line in Path("/proc/locks").read_text().splitlines():
        match = re.search(r" ([0-9a-fA-F]+):([0-9a-fA-F]+):(\d+) ", line)
        if match:
            major, minor, inode = match.groups()
            held.add((os.makedev(int(major, 16), int(minor, 16)), int(inode)))
    for root in roots:
        for path in root.rglob("*.lock"):
            info = path.lstat()
            if (info.st_dev, info.st_ino) in held:
                raise Hold("profile lock held")
            if info.st_size or not (path.name == "eden_log.txt.lock" or "shader" in path.parts):
                raise Hold("unrecognized profile lock")


def check_handles(roots):
    for root in roots:
        directory(root)
    for process in Path("/proc").glob("[0-9]*"):
        try:
            if process.stat().st_uid != os.getuid():
                continue
            for fd in (process / "fd").iterdir():
                try:
                    target = fd.readlink()
                except FileNotFoundError:
                    continue
                if any(target.is_relative_to(root) for root in roots):
                    raise Hold("profile handle still open")
        except (FileNotFoundError, ProcessLookupError):
            continue


@dataclass(frozen=True)
class Identity:
    pid: int
    start_ticks: int
    binary: str

    @classmethod
    def read(cls, child, executable, cwd):
        proc = Path("/proc") / str(child.pid)
        if child.poll() is not None:
            raise Hold("child not live")
        fields = (proc / "stat").read_text().rsplit(")", 1)[1].split()
        if ((proc / "exe").readlink() != executable or (proc / "cwd").readlink() != cwd
                or int(fields[1]) != os.getpid()):
            raise Hold("unexpected child, executable or working directory")
        return cls(child.pid, int(fields[19]), digest(proc / "exe"))


def check_log(path, title):
    lines = path.read_text(errors="replace").splitlines()
    if any(bad in line for line in lines for bad in (
            "Emulation thread failed to stop", "exiting without emulation cleanup",
            "Closing Lichii: the GPU", "Host crash:", "exit watchdog", "SIGTERM:",
            "PC trial refused")):
        raise Hold("failed shutdown")
    markers = []
    for line in lines:
        match = re.fullmatch(r"\[\s*\d+\.\d+\] Frontend <Info> [^:]+:\d+:(\w+): (.*)", line)
        if not match:
            continue
        function, message = match.groups()
        if message.startswith("Booting game: "):
            markers.append((function, message.split(" | ", 1)[0]))
        elif message in {"Emulation cleanup completed", "Closing frontend after emulation cleanup"}:
            markers.append((function, message))
    expected = [
        ("BootGame", f"Booting game: {title}"),
        ("OnEmulationStopped", "Emulation cleanup completed"),
        ("closeEvent", "Closing frontend after emulation cleanup"),
    ]
    if markers != (expected[-1:] if title == "preflight" else expected):
        raise Hold("missing, duplicated or out-of-order boot and cleanup markers")


@dataclass(frozen=True)
class Session:
    directory: Path
    identity: Identity
    run_id: str
    route: str
    title: str
    recorder: bool

    def before_close(self, child, executable, cwd, *, writes_idle):
        private_directory(self.directory)
        if writes_idle is not True or Identity.read(child, executable, cwd) != self.identity:
            raise Hold("write in progress or child identity changed")
        end = self.directory / "end.json"
        record = json.loads(end.read_bytes())
        output = self.directory / ("intervals.bin" if self.recorder else "checkpoints.json")
        count = record.get("count")
        if (record.get("recorder") is not self.recorder or type(count) is not int
                or count < (2 if self.recorder else 0)
                or (not self.recorder and count != 0) or type(record.get("loss")) is not int
                or not output.stat().st_size or record != {
                    "run": self.run_id, "route": self.route, "title": self.title, "count": count,
                    "loss": 0, "sha256": digest(output), "recorder": self.recorder,
                }):
            raise Hold("missing or invalid durable end record")
        if not self.recorder and json.loads(output.read_bytes()) != {
                "run": self.run_id, "route": self.route, "title": self.title, "marker": "end"}:
            raise Hold("missing independent end checkpoint")
        if child.poll() is not None:
            raise Hold("child stopped before close")
        write_record(self.directory / "close-ready.json", {
            "identity": asdict(self.identity), "run": self.run_id, "route": self.route,
            "title": self.title, "end": digest(end), "output": record["sha256"],
        })

    def wait_for_close(self, child, requested_at, log, profile):
        deadline = requested_at + 210
        ready = json.loads((self.directory / "close-ready.json").read_bytes())
        if (child.pid != self.identity.pid or ready["identity"] != asdict(self.identity)
                or ready["run"] != self.run_id or ready["title"] != self.title
                or ready["route"] != self.route):
            raise Hold("close belongs to another session")
        remaining = deadline - time.monotonic()
        if not 0 < remaining <= 210:
            raise Hold("invalid close deadline")
        try:
            status = child.wait(timeout=remaining)
        except subprocess.TimeoutExpired as exc:
            raise Hold("close timed out; leave process to operator") from exc
        if status != 0 or time.monotonic() > deadline:
            raise Hold("late or abnormal exit")
        check_log(log, self.title)
        check_handles([profile])
        output = self.directory / ("intervals.bin" if self.recorder else "checkpoints.json")
        if ready["end"] != digest(self.directory / "end.json") or ready["output"] != digest(output):
            raise Hold("end record changed after close")
        write_record(self.directory / "exit.json", {
            "run": self.run_id, "status": status, "log": digest(log), "identity": ready["identity"],
        })

    def authorize_disposable_close(self, child, executable, cwd, write_fd):
        """Write one short-lived confirmation for the guarded child's normal Qt close only."""
        ready = json.loads((self.directory / "close-ready.json").read_bytes())
        if (not re.fullmatch("[0-9A-F]{16}", self.title) or self.title == "0000000000000000"
                or ready["identity"] != asdict(self.identity) or ready["run"] != self.run_id
                or ready["title"] != self.title or ready["route"] != self.route
                or ready["end"] != digest(self.directory / "end.json")
                or Identity.read(child, executable, cwd) != self.identity):
            raise Hold("close authorization does not match the verified child")
        ticket = f"{child.pid}:{self.title}:{time.monotonic_ns() // 1_000_000}".encode()
        if os.write(write_fd, ticket) != len(ticket):
            raise Hold("incomplete close authorization")
