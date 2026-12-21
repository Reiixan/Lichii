#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the Linux PC write boundary with a synthetic profile, never a game."""

import argparse
import errno
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pc_profile import Hold, inspect_tree, private_directory, require_space


TRIAL = Path("/trial")
EXECUTABLE = Path("/package/usr/bin/lichii")
SWITCHES = "nx2_switches.txt"
DUMMY_RELEASE = 1
ENV = {
    "PATH": "/usr/bin",
    "PWD": "/trial",
    "LC_CTYPE": "C.UTF-8",
    "HOME": "/trial/home",
    "XDG_DATA_HOME": "/trial/data",
    "XDG_CONFIG_HOME": "/trial/config",
    "XDG_CACHE_HOME": "/trial/cache",
    "XDG_RUNTIME_DIR": "/trial/runtime",
    "TMPDIR": "/trial/tmp",
    "__GL_SHADER_DISK_CACHE_PATH": "/trial/driver",
    "__GL_SHADER_DISK_CACHE_SIZE": "10737418240",
}
PATHS = {
    "EdenDir": "", "AmiiboDir": "amiibo", "CacheDir": "cache", "ConfigDir": "config",
    "CrashDumpsDir": "crash_dumps", "DumpDir": "dump", "KeysDir": "keys", "LoadDir": "load",
    "LogDir": "log", "LosslessDir": "lossless", "NANDDir": "nand", "PlayTimeDir": "play_time",
    "PostPresetDir": "post_presets", "PostShaderDir": "post_shaders", "SaveDir": "nand",
    "ScreenshotsDir": "screenshots", "SDMCDir": "sdmc", "ShaderDir": "cache/shader",
    "TASDir": "tas", "IconsDir": "icons", "StreamlineDir": "streamline",
    "FidelityFxDir": "fidelityfx", "FlyHighDir": "flyhigh",
}
EXPECTED = {name: str(TRIAL / "user" / subdir) for name, subdir in PATHS.items()}


def release_number(image):
    tags = set(re.findall(rb"Lichii build-([^\0 ]*) ", image))
    if len(tags) == 1:
        tag = tags.pop()
        if re.fullmatch(rb"[1-9][0-9]{0,9}", tag) and int(tag) <= 0xFFFFFFFF:
            return int(tag)
    raise Hold("expected one numbered release in the guarded Qt build")


def qt_config(build):
    if type(build) is not int or not 0 < build <= 0xFFFFFFFF:
        raise Hold("missing release number")
    settings = {
        "UI": {
            "firstStart": False, "last_seen_release": build, "check_for_updates": False,
            "gui_hide_backend_warning": True, "gui_force_x11": False, "enable_gamemode": False,
            "enable_discord_presence": False,
        },
        "Services": {"airplane_mode": True, "nextendo_enabled": False},
        "System": {"device_name": "Lichii"},
        "WebService": {"eden_username": "Lichii"},
        "Renderer": {
            "scaling_filter": 15, "gpu_accuracy": 0, "nvdec_emulation": 2,
            "async_presentation": True,
            "render_thread_default_migrated": True, "vertex_input_dynamic_state": True,
            "use_disk_shader_cache": True, "use_vulkan_driver_pipeline_cache": True,
        },
    }
    lines = []
    for section, values in settings.items():
        lines.append(f"[{section}]")
        for key, value in values.items():
            text = str(value).lower() if isinstance(value, bool) else str(value)
            lines.extend([f"{key}\\default=false", f"{key}={text}"])
        if section == "UI":
            lines.append(f"Screenshots\\screenshot_path={EXPECTED['ScreenshotsDir']}")
    lines.append("[Data%20Storage]")
    for name in ["NAND", "Save", "SDMC", "Load", "Dump", "TAS"]:
        lines.append(f"{name.lower()}_directory={EXPECTED[name + 'Dir']}")
    return ("\n".join(lines) + "\n").encode()


def prepare_fresh(run, build):
    private_directory(run.parent)
    run.mkdir(mode=0o700)
    for value in ENV.values():
        if value.startswith("/trial/"):
            (run / Path(value).relative_to(TRIAL)).mkdir(mode=0o700)
    for path in set(PATHS.values()):
        (run / "user" / path).mkdir(mode=0o700, parents=True, exist_ok=True)
    (run / "user/config/qt-config.ini").write_bytes(qt_config(build))


def check_fresh(run, build):
    private_directory(run)
    entries = inspect_tree(run)
    required = {str(Path("user") / subdir) for subdir in PATHS.values()}
    required.update(str(Path(v).relative_to(TRIAL)) for v in ENV.values() if v.startswith("/trial/"))
    if set(entries) != required | {".", "user/config/qt-config.ini"}:
        raise Hold("missing portable root or unexpected profile, cache or switch entry")
    if any(entries[name]["type"] != "directory" for name in required):
        raise Hold("non-directory in portable layout")
    if (run / "user/config/qt-config.ini").read_bytes() != qt_config(build):
        raise Hold("unexpected configuration")


def check_switches(package, expected_hash):
    switches = package / EXECUTABLE.parent.relative_to("/package") / SWITCHES
    if list(package.rglob(SWITCHES)) != [switches] or switches.resolve(strict=True) != switches:
        raise Hold("unexpected switch file")
    data = switches.read_bytes()
    if hashlib.sha256(data).hexdigest() != expected_hash:
        raise Hold("packaged switches changed")
    lines = [line.strip() for line in data.splitlines() if line.strip() and not line.startswith(b"#")]
    if lines != [b"EDEN_NX2_SPLIT=2", b"EDEN_NX2_FENCE_BATCH=1"]:
        raise Hold("unreviewed packaged switches")


def check_effective_paths(paths):
    if paths != EXPECTED:
        raise Hold("incomplete or unexpected effective paths")
    for value in paths.values():
        path = Path(value)
        if path.resolve(strict=True) != path or not path.is_dir():
            raise Hold("effective path is not a canonical directory")


def boundary(run, package):
    args = [
        "/usr/bin/bwrap", "--unshare-user", "--unshare-pid", "--unshare-ipc", "--unshare-net",
        "--new-session", "--cap-drop", "ALL", "--clearenv",
        "--ro-bind", "/usr", "/usr", "--symlink", "usr/bin", "/bin",
        "--symlink", "usr/lib", "/lib", "--symlink", "usr/lib64", "/lib64",
        "--dev", "/dev", "--proc", "/proc", "--ro-bind", str(package), "/package",
        "--bind", str(run), str(TRIAL), "--chdir", str(TRIAL),
    ]
    for name, value in ENV.items():
        args.extend(["--setenv", name, value])
    return args


def device_args():
    args = []
    for name in ["/dev/dri/renderD128", "/dev/dri/card1", "/dev/nvidia0", "/dev/nvidiactl",
                 "/dev/nvidia-uvm", "/dev/nvidia-modeset"]:
        if not Path(name).is_char_device():
            raise Hold("missing NVIDIA device")
        args.extend(["--dev-bind", name, name])
    for name in ["/sys", "/etc/ld.so.cache"]:
        args.extend(["--ro-bind", name, name])
    runtime = Path(os.environ["XDG_RUNTIME_DIR"])
    wayland = os.environ["WAYLAND_DISPLAY"]
    if not wayland.startswith("wayland-") or not wayland[8:].isdigit():
        raise Hold("expected a local Wayland socket")
    for source, name in [(wayland, "wayland-0"), ("pulse/native", "pulse")]:
        path = runtime / source
        if not path.is_socket() or path.resolve() != path or path.stat().st_uid != os.getuid():
            raise Hold("unexpected display or audio socket")
        args.extend(["--ro-bind", str(path), f"/trial/runtime/{name}"])
    args.extend(["--setenv", "WAYLAND_DISPLAY", "wayland-0", "--setenv", "QT_QPA_PLATFORM",
                 "wayland", "--setenv", "PULSE_SERVER", "unix:/trial/runtime/pulse"])
    return args


def check_loopback():
    if [name for _, name in socket.if_nameindex()] != ["lo"]:
        raise Hold("external network interface")
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen()
        with socket.create_connection(server.getsockname(), timeout=2) as client:
            with server.accept()[0] as peer:
                peer.settimeout(2)
                client.sendall(b"test")
                if peer.recv(4, socket.MSG_WAITALL) != b"test":
                    raise Hold("loopback failed")


def probe():
    if Path.cwd() != TRIAL or os.environ != ENV:
        raise Hold("unexpected working directory or environment")
    check_loopback()
    check_fresh(TRIAL, DUMMY_RELEASE)
    check_effective_paths(EXPECTED)
    for path in [Path("/protected/save"), EXECUTABLE, Path("/game/content")]:
        if not os.statvfs(path).f_flag & os.ST_RDONLY or path.read_bytes() != b"fixture":
            raise Hold("expected dummy input")
        try:
            with path.open("ab") as out:
                out.write(b"unexpected")
        except OSError as exc:
            if exc.errno != errno.EROFS:
                raise
        else:
            raise Hold("write reached a protected file")
    for path in ["user/nand/save", "user/cache/shader/test", "driver/test"]:
        (TRIAL / path).write_bytes(b"disposable")


def rehearse(workspace):
    private_directory(workspace)
    require_space(workspace, 1 << 20)
    tools = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(dir=workspace) as tmp:
        root = Path(tmp)
        run, package = root / "run", root / "package"
        prepare_fresh(run, DUMMY_RELEASE)
        check_fresh(run, DUMMY_RELEASE)
        for path in ["protected/save", "game/content", "package/usr/bin/lichii"]:
            (root / path).parent.mkdir(parents=True)
            (root / path).write_bytes(b"fixture")
        source = tools.parents[1] / "dist" / SWITCHES
        (package / "usr/bin" / SWITCHES).write_bytes(source.read_bytes())
        check_switches(package, hashlib.sha256(source.read_bytes()).hexdigest())
        before = [inspect_tree(root / name) for name in ["package", "protected", "game"]]
        args = boundary(run, package)
        for name in ["protected", "game"]:
            args.extend(["--ro-bind", str(root / name), f"/{name}"])
        for name in ["pc_profile.py", "pc_sandbox.py"]:
            args.extend(["--ro-bind", str(tools / name), f"/tools/{name}"])
        args.extend(["--remount-ro", "/", "/usr/bin/python3", "-IB", "/tools/pc_sandbox.py"])
        subprocess.run(args, check=True, env={}, stdin=subprocess.DEVNULL)
        if [inspect_tree(root / name) for name in ["package", "protected", "game"]] != before:
            raise Hold("protected bytes changed")
        for path in ["user/nand/save", "user/cache/shader/test", "driver/test"]:
            if (run / path).read_bytes() != b"disposable":
                raise Hold("missing isolated writes")


def probe_devices(workspace):
    with tempfile.TemporaryDirectory(dir=workspace) as tmp:
        root = Path(tmp)
        run = root / "run"
        prepare_fresh(run, DUMMY_RELEASE)
        package = root / "package"
        package.mkdir()
        args = boundary(run, package) + device_args() + ["--remount-ro", "/"]
        for cmd, expected in [(["/usr/bin/vulkaninfo", "--summary"], b"NVIDIA GeForce RTX 3080"),
                              (["/usr/bin/pactl", "info"], b"Default Sink:")]:
            result = subprocess.run(args + cmd, check=True, capture_output=True,
                                    stdin=subprocess.DEVNULL, env={})
            if expected not in result.stdout:
                raise Hold("expected GPU or audio sink not found")
        if not any(path.is_file() for path in (run / "driver").rglob("*")):
            raise Hold("no private driver cache activity")


def probe_qt(workspace, fixture):
    if fixture.name != "pc_trial_tests" or fixture.resolve(strict=True) != fixture:
        raise Hold("expected the synthetic Qt test executable")
    image = fixture.read_bytes()
    if b"LICHII_TEST_FIXTURE\0" not in image:
        raise Hold("expected the synthetic Qt test executable")
    build = release_number(image)
    redirects = {f"{key}:{target}": (EXPECTED[key], target)
                 for key in ("DumpDir", "TASDir", "ScreenshotsDir")
                 for target in ("/protected", EXPECTED["CacheDir"])}
    for scenario in ["clean", "wrong-release", *redirects, "extra-switch", "missing-portable"]:
        with tempfile.TemporaryDirectory(dir=workspace) as tmp:
            root = Path(tmp)
            run = root / "run"
            prepare_fresh(run, build)
            check_fresh(run, build)
            package = root / "package"
            binary = package / "usr/bin"
            binary.mkdir(parents=True)
            (binary / EXECUTABLE.name).touch()
            switches = Path(__file__).resolve().parents[2] / "dist" / SWITCHES
            (binary / SWITCHES).write_bytes(switches.read_bytes())
            check_switches(package, hashlib.sha256(switches.read_bytes()).hexdigest())
            protected = root / "protected"
            protected.mkdir()
            (protected / "title.nup").write_bytes(b"not a game")
            if scenario == "wrong-release":
                (run / "user/config/qt-config.ini").write_bytes(qt_config(1 if build != 1 else 2))
            elif scenario in redirects:
                ini = run / "user/config/qt-config.ini"
                source, target = redirects[scenario]
                ini.write_bytes(ini.read_bytes().replace(source.encode(), target.encode()))
            elif scenario == "extra-switch":
                (run / "config/lichii").mkdir()
                (run / "config/lichii" / SWITCHES).write_bytes(b"EDEN_NX2_SPLIT=0\n")
            elif scenario == "missing-portable":
                (run / "user").rename(root / "removed")
            args = boundary(run, package)
            if scenario != "missing-portable":
                args.extend(["--ro-bind", str(protected), "/trial/user/keys"])
            args.extend([
                "--ro-bind", str(protected), "/protected", "--ro-bind", str(protected), "/game",
                "--ro-bind", "/etc/fonts", "/etc/fonts",
                "--ro-bind", str(fixture), str(EXECUTABLE), "--ro-bind", "/etc/ld.so.cache",
                "/etc/ld.so.cache", "--setenv", "LICHII_PC_TRIAL", "0000000000000001",
                "--setenv", "LICHII_TEST_FIXTURE", "pc-trial-synthetic-v1",
                "--remount-ro", "/", str(EXECUTABLE),
            ])
            result = subprocess.run(args, env={}, stdin=subprocess.DEVNULL)
            if result.returncode != (0 if scenario == "clean" else 2):
                raise Hold(f"unexpected Qt fixture result: {scenario}, {result.returncode}")
            evidence = sorted((run / "user/log").glob("paths-*.json"))
            if len(evidence) != (3 if scenario == "clean" else 0):
                raise Hold("unexpected path records")
            if any(json.loads(path.read_bytes()) != EXPECTED for path in evidence):
                raise Hold("Qt resolved unexpected paths")


if __name__ == "__main__":
    if Path(__file__) == Path("/tools/pc_sandbox.py"):
        probe()
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("workspace", type=Path)
        parser.add_argument("--devices", action="store_true")
        parser.add_argument("--qt-fixture", type=Path)
        args = parser.parse_args()
        rehearse(args.workspace)
        if args.devices:
            probe_devices(args.workspace)
        if args.qt_fixture:
            probe_qt(args.workspace, args.qt_fixture)
        print("Synthetic mount, network and cache checks passed. No emulator tested.")
