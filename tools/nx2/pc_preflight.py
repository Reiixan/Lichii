#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prepare and supervise one owner-started, no-game Linux Qt preflight."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from pc_profile import (GIB, Hold, back_up, directory, inspect_tree, mount_id, private_directory,
                        protected_run, require_space, verify, write_record)
from pc_sandbox import (EXECUTABLE, SWITCHES, TRIAL, boundary, check_effective_paths, check_fresh,
                        check_loopback, check_switches, device_args, prepare_fresh, release_number)
from pc_session import Identity, Session, check_handles, check_idle, check_profile_locks, digest


FIRMWARE = "nand/system/Contents/registered"
TOOLS = ["pc_profile.py", "pc_sandbox.py", "pc_session.py", "pc_preflight.py"]
CONFIG_PATHS = {"nand_directory", "sdmc_directory", "load_directory", "save_directory",
                "dump_directory", "tas_directory", "screenshot_path"}


def default_roots():
    home = Path.home()
    if any(os.environ.get(key) for key in ["XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME",
                                          "__GL_SHADER_DISK_CACHE_PATH"]):
        raise Hold("custom profile roots require a separate inventory")
    return [home / ".local/share/lichii", home / ".config/lichii", home / ".cache/lichii"]


def check_workspace(workspace):
    private_directory(workspace)
    fd = os.open(workspace, os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        mount = str(mount_id(fd))
    finally:
        os.close(fd)
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        if line.split()[0] == mount and line.split(" - ")[1].split()[0] in {
                "btrfs", "ext4", "xfs", "zfs"}:
            return
    raise Hold("workspace needs a verified local disk")


def check_roots(roots):
    data, config, _ = map(directory, roots)
    check_idle()
    check_profile_locks(roots)
    if (config / SWITCHES).exists() or not (config / "qt-config.ini").is_file():
        raise Hold("unreviewed configuration or switches")
    for ini in config.rglob("*.ini"):
        if ini.is_symlink():
            raise Hold("linked configuration")
        for line in ini.read_text(encoding="utf-8-sig").splitlines():
            key, _, value = line.partition("=")
            if key.strip().lower().split("\\")[-1] not in CONFIG_PATHS:
                continue
            value = value.strip().strip('"')
            if value and not directory(Path(value)).is_relative_to(data):
                raise Hold("external profile override requires a separate inventory")
    if not any(directory(data / "keys").glob("*.keys")) or not any(directory(data / FIRMWARE).iterdir()):
        raise Hold("cannot verify local keys and firmware inputs")
    if any(directory(root).is_relative_to(other) for root in roots for other in roots if root != other):
        raise Hold("overlapping profile roots")


def dependencies(executable):
    queue = [executable]
    for pattern in ["libnvidia-gl*.so.*", "libnvidia-egl*.so.*", "libnvidia-gpucomp.so.*",
                    "libvulkan.so.*", "libGLX*.so.*", "libpulse.so.*", "libEGL*.so.*",
                    "qt6/plugins/platforms/*wayland*.so", "qt6/plugins/wayland*/*.so"]:
        queue.extend(Path("/usr/lib").glob(pattern))
    files = {}
    while queue:
        path = queue.pop().resolve(strict=True)
        if str(path) in files:
            continue
        files[str(path)] = digest(path)
        table = subprocess.check_output(["/usr/bin/readelf", "-d", str(path)], env={"LC_ALL": "C"})
        search = []
        for raw in re.findall(rb"\((?:RUNPATH|RPATH)\).*?\[([^\]]+)\]", table):
            for name in os.fsdecode(raw).split(":"):
                folder = Path(name.replace("$ORIGIN", str(path.parent))).resolve(strict=True)
                if path == executable or not folder.is_relative_to("/usr/lib"):
                    raise Hold("expected a system-linked trial binary")
                search.append(folder)
        search.append(Path("/usr/lib"))
        for name in re.findall(rb"\(NEEDED\).*?\[([^\]]+)\]", table):
            library = next((p for loc in search if (p := loc / os.fsdecode(name)).is_file()), None)
            if not library or not library.resolve(strict=True).is_relative_to("/usr/lib"):
                raise Hold("missing or non-system dependency")
            queue.append(library)
    return files


def package_record(package, revision):
    binary = directory(package) / EXECUTABLE.relative_to("/package")
    switches = HERE.parents[1] / "dist" / SWITCHES
    check_switches(package, digest(switches))
    entries = inspect_tree(package)
    if set(entries) != {".", "usr", "usr/bin", "usr/bin/lichii", f"usr/bin/{SWITCHES}"}:
        raise Hold("unexpected package layout")
    if not re.fullmatch("[a-f0-9]{40}", revision) or not os.access(binary, os.X_OK):
        raise Hold("missing executable or revision")
    image = binary.read_bytes()
    if (revision.encode() not in image or b"LICHII_PC_TRIAL\0" not in image
            or b"LICHII_TEST_FIXTURE\0" in image):
        raise Hold("expected the guarded Qt build at the pinned revision")
    return {"revision": revision, "release": release_number(image),
            "binary": digest(binary), "package": entries,
            "libraries": dependencies(binary), "tools": {name: digest(HERE / name) for name in TOOLS}}


def plan(workspace, revision, additional):
    check_workspace(workspace)
    roots = default_roots()
    if additional < 20 * GIB or any(workspace.is_relative_to(root) or root.is_relative_to(workspace)
                                    for root in roots):
        raise Hold("budget or workspace cannot isolate the trial")
    require_space(workspace, additional)
    record = package_record(workspace / "package", revision)
    check_roots(roots)
    backup = workspace / "backup"
    back_up(roots, backup, additional)
    check_roots(roots)
    write_record(workspace / "plan.json", {
        "build": record, "additional": additional, "backup": digest(backup / "manifest.json"),
    })


def verify_plan(workspace, expected_digest=None, expected_record=None):
    plan_bytes = (workspace / "plan.json").read_bytes()
    plan_digest = hashlib.sha256(plan_bytes).hexdigest()
    record = json.loads(plan_bytes)
    if expected_digest is not None and (plan_digest != expected_digest or record != expected_record):
        raise Hold("plan changed")
    backup = workspace / "backup"
    if digest(backup / "manifest.json") != record["backup"]:
        raise Hold("backup manifest changed")
    package = workspace / "package"
    if package_record(package, record["build"]["revision"]) != record["build"]:
        raise Hold("package, dependencies or supervision changed")
    return plan_digest, record


def _prepare(workspace, roots, run):
    plan_digest, record = verify_plan(workspace)
    backup = workspace / "backup"
    package = workspace / "package"
    check_roots(roots)
    require_space(workspace, record["additional"])
    build = record["build"]["release"]
    prepare_fresh(run, build)
    check_fresh(run, build)
    firmware = run / "user" / FIRMWARE
    firmware.parent.mkdir(mode=0o700, parents=True)
    firmware.parent.chmod(0o700)
    expected = inspect_tree(backup / "0" / FIRMWARE, firmware)
    if inspect_tree(firmware) != expected:
        raise Hold("firmware staging mismatch")
    verify(roots, backup)
    args = boundary(run, package) + device_args()
    for name in TOOLS:
        args.extend(["--ro-bind", str(HERE / name), f"/tools/{name}"])
    args.extend(["--ro-bind", str(backup / "0/keys"), "/trial/user/keys",
                 "--ro-bind", "/etc/fonts", "/etc/fonts",
                 "--bind", str(run / "tmp"), "/tmp",
                 "--setenv", "LICHII_PC_TRIAL", "preflight", "--remount-ro", "/",
                 "/usr/bin/python3", "-IB", "/tools/pc_preflight.py", "monitor",
                 run.parent.name, record["build"]["binary"]])
    check_roots(roots)
    return args, plan_digest, record


def prepare(workspace, roots, run):
    return _prepare(workspace, roots, run)[0]


def interactive():
    return all(stream.isatty() for stream in (sys.stdin, sys.stdout, sys.stderr))


def await_owner(child):
    interrupted = False
    while True:
        try:
            status = child.wait()
            break
        except KeyboardInterrupt:
            interrupted = True
            print("Interrupted. Close the window normally; no signal sent.", flush=True)
    if interrupted or status:
        raise Hold("preflight interrupted or unsuccessful")


def monitor(run_id, binary_hash):
    if (os.getppid() != 1 or Path.cwd() != TRIAL or not interactive()
            or os.environ.get("LICHII_PC_TRIAL") != "preflight"
            or digest(EXECUTABLE) != binary_hash):
        raise Hold("not a supervised, isolated preflight")
    check_idle()
    check_loopback()
    log = TRIAL / "user/log/eden_log.txt"
    if log.exists() or any((TRIAL / "driver").iterdir()):
        raise Hold("stale launch")
    with (TRIAL / "console.log").open("xb") as console:
        child = subprocess.Popen([str(EXECUTABLE)], stdin=subprocess.DEVNULL,
                                 stdout=console, stderr=subprocess.STDOUT)
    try:
        identity = Identity.read(child, EXECUTABLE, TRIAL)
        if identity.binary != binary_hash:
            raise Hold("unexpected child binary")
        session = Session(TRIAL, identity, run_id, "no-game", "preflight", False)
        if input("When the empty Qt window is ready and idle, type idle: ") != "idle":
            raise Hold("operator aborted")
        check_effective_paths(json.loads((TRIAL / "user/log/paths-0.json").read_bytes()))
        if any((TRIAL / "user/log").glob("paths-[12].json")):
            raise Hold("unexpected boot attempt")
        output = TRIAL / "checkpoints.json"
        write_record(output, {"run": run_id, "route": session.route, "title": session.title,
                              "marker": "end"})
        write_record(TRIAL / "end.json", {"run": run_id, "route": session.route,
                     "title": session.title, "count": 0, "loss": 0, "recorder": False,
                     "sha256": digest(output)})
        session.before_close(child, EXECUTABLE, TRIAL, writes_idle=True)
        print("Close the Qt window normally now. Do not approve a save prompt.", flush=True)
        session.wait_for_close(child, time.monotonic(), log, TRIAL / "user")
        check_handles([TRIAL / "driver"])
    finally:
        if child.poll() is None:
            print("Trial held. The application remains yours to close.", flush=True)
            await_owner(child)


def owner_preflight(workspace):
    check_workspace(workspace)
    if not interactive():
        raise Hold("requires the operator's interactive terminal")
    if input("Start the guarded Qt window without a game? Type start: ") != "start":
        raise Hold("operator declined")
    roots = default_roots()
    check_roots(roots)
    with protected_run(workspace, roots):
        run = Path(tempfile.mkdtemp(prefix="qt-", dir=workspace)) / "preflight"
        args, plan_digest, record = _prepare(workspace, roots, run)
        check_roots(roots)
        await_owner(subprocess.Popen(args, env={}))
        exit_record = json.loads((run / "exit.json").read_bytes())
        identity = exit_record.get("identity")
        if (exit_record.get("status") != 0 or exit_record.get("run") != run.parent.name
                or not isinstance(identity, dict)
                or identity.get("binary") != record["build"]["binary"]):
            raise Hold("incomplete exit")
        verify_plan(workspace, plan_digest, record)
        check_roots(roots)


if __name__ == "__main__":
    if Path(__file__) == Path("/tools/pc_preflight.py") and sys.argv[1:2] == ["monitor"]:
        monitor(*sys.argv[2:])
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        modes = parser.add_subparsers(dest="action", required=True)
        create = modes.add_parser("plan")
        create.add_argument("workspace", type=Path)
        create.add_argument("revision")
        create.add_argument("--additional-gib", type=int, required=True)
        modes.add_parser("owner-preflight").add_argument("workspace", type=Path)
        args = parser.parse_args()
        if args.action == "plan":
            plan(args.workspace, args.revision, args.additional_gib * GIB)
        else:
            owner_preflight(args.workspace)
