#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

import os
import pathlib
import plistlib
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
IS_WINDOWS = sys.platform == "win32"
EXE_NAME = "lichii.exe" if IS_WINDOWS else "lichii"
CONFIG_ENV = "EDEN_APPDATA_ROAMING" if IS_WINDOWS else "XDG_CONFIG_HOME"


def _split_windows_command_line(command):
    """Split a Windows command line following CommandLineToArgvW quoting rules."""
    args = []
    current = []
    in_quotes = False
    token_started = False
    i = 0
    n = len(command)
    while i < n:
        ch = command[i]
        if ch in (" ", "\t") and not in_quotes:
            if token_started:
                args.append("".join(current))
                current = []
                token_started = False
            i += 1
            continue
        token_started = True
        if ch == "\\":
            bs = 0
            while i < n and command[i] == "\\":
                bs += 1
                i += 1
            if i < n and command[i] == '"':
                current.append("\\" * (bs // 2))
                if bs % 2 == 1:
                    current.append('"')
                else:
                    in_quotes = not in_quotes
                i += 1
            else:
                current.append("\\" * bs)
        elif ch == '"':
            if in_quotes and i + 1 < n and command[i + 1] == '"':
                current.append('"')
                i += 2
            else:
                in_quotes = not in_quotes
                i += 1
        else:
            current.append(ch)
            i += 1
    if token_started:
        args.append("".join(current))
    return args


def resolve_cxx(cxx_env=None, *, is_windows=IS_WINDOWS):
    if cxx_env:
        if os.path.isfile(cxx_env) or shutil.which(cxx_env):
            return [cxx_env]
        parts = (
            _split_windows_command_line(cxx_env)
            if is_windows
            else shlex.split(cxx_env, posix=True)
        )
        return parts if parts else [cxx_env]
    found = next((name for name in ("c++", "clang++", "g++") if shutil.which(name)), None)
    if not found:
        return None if is_windows else ["c++"]
    return [found]


class CxxResolution(unittest.TestCase):
    def test_preserves_unquoted_executable_path_with_spaces(self):
        with tempfile.TemporaryDirectory() as tmp:
            spaced = pathlib.Path(tmp) / "compiler dir" / ("clang++.exe" if IS_WINDOWS else "clang++")
            spaced.parent.mkdir(parents=True)
            spaced.write_text("", encoding="utf-8")
            self.assertEqual(resolve_cxx(str(spaced)), [str(spaced)])

    def test_splits_wrapper_and_quoted_argument_forms(self):
        with tempfile.TemporaryDirectory() as tmp:
            spaced = pathlib.Path(tmp) / "zig dir" / ("zig.exe" if IS_WINDOWS else "zig")
            spaced.parent.mkdir(parents=True)
            spaced.write_text("", encoding="utf-8")
            self.assertEqual(resolve_cxx("ccache clang++"), ["ccache", "clang++"])
            self.assertEqual(resolve_cxx(f'"{spaced}" c++'), [str(spaced), "c++"])

    def test_windows_embedded_quoted_argument_with_spaces(self):
        self.assertEqual(
            resolve_cxx(r'clang++ --sysroot="C:\SDK Root"', is_windows=True),
            ["clang++", r"--sysroot=C:\SDK Root"],
        )
        self.assertEqual(
            resolve_cxx(r'"C:\Compiler Dir\clang++.exe" c++', is_windows=True),
            [r"C:\Compiler Dir\clang++.exe", "c++"],
        )

    def test_posix_preserves_literal_double_quotes(self):
        self.assertEqual(
            resolve_cxx("""clang++ '-DPROBE_LABEL="nx2"'""", is_windows=False),
            ["clang++", '-DPROBE_LABEL="nx2"'],
        )


class SwitchDiscovery(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = pathlib.Path(self.tmp.name)
        self.bin = self.root / "mount/usr/bin"
        self.bin.mkdir(parents=True)
        self.config = self.root / "config/lichii"
        self.config.mkdir(parents=True)
        self.exe = self.bin / EXE_NAME
        source = self.root / "probe.cpp"
        source.write_text('''#include "lichii/nx2_switches.h"
#include <iostream>
#ifdef _WIN32
#include <windows.h>
namespace Common::FS {
std::filesystem::path GetExeDirectory() {
    wchar_t exe_path[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) == 0) {
        return {};
    }
    return std::filesystem::path{exe_path}.parent_path();
}
std::filesystem::path GetAppDataRoamingDirectory() {
    if (const wchar_t* override_path = _wgetenv(L"EDEN_APPDATA_ROAMING")) {
        return std::filesystem::path{override_path};
    }
    return {};
}
}
#else
namespace Common::FS {
std::filesystem::path GetDataDirectory(const std::string&) {
    return std::getenv("XDG_CONFIG_HOME");
}
}
#endif
int main(int argc, char** argv) {
    LoadNx2Switches(argv[0]);
    const char* value = std::getenv(argc > 1 ? argv[1] : "EDEN_NX2_PRELOAD_ALL_PIPELINES");
    std::cout << (value ? value : "unset");
}
''')
        cxx = resolve_cxx(os.environ.get("CXX"))
        if cxx is None:
            self.skipTest("no C++ compiler found on Windows (set CXX)")
        subprocess.run(
            [*cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src"), str(source), "-o", str(self.exe)],
            check=True,
        )

    def run_probe(self, executable, name="EDEN_NX2_PRELOAD_ALL_PIPELINES", **env):
        clean = os.environ.copy()
        clean.pop("EDEN_NX2_PRELOAD_ALL_PIPELINES", None)
        clean.pop(name, None)
        clean.pop("APPIMAGE", None)
        clean[CONFIG_ENV] = str(self.config.parent)
        clean.update(env)
        return subprocess.check_output([str(executable), name], env=clean, cwd=self.root, text=True)

    def test_untrusted_sidecars_cannot_set_host_environment(self):
        outer = self.root / "app"
        outer.mkdir()
        image = outer / "Lichii.AppImage"
        image.touch()
        forbidden = ("LD_PRELOAD", "LD_LIBRARY_PATH", "LIBVULKAN_PATH", "QT_PLUGIN_PATH",
                     "PATH", "HOME", "XDG_CONFIG_HOME", "EDEN_APPDATA_ROAMING",
                     "LICHII_DO_STARTUP_CHECKS", "EDEN_STREAMLINE_DIR")
        for folder in (self.bin, outer):
            sidecar = folder / "nx2_switches.txt"
            sidecar.write_text("".join(f"{name}=/untrusted\n" for name in forbidden))
            for name in forbidden:
                with self.subTest(folder=folder, name=name):
                    expected = str(self.config.parent) if name == CONFIG_ENV else "unset"
                    self.assertEqual(self.run_probe(self.exe, name, APPIMAGE=str(image)), expected)
            sidecar.unlink()

    def test_diagnostics_and_explicit_user_environment(self):
        supported = ("EDEN_NX2_PRELOAD_ALL_PIPELINES", "EDEN_DKB_FRAME_TRACE",
                     "EDEN_DKB_INDIRECT_READBACK", "EDEN_NATIVE_DRAW_CAPTURE",
                     "EDEN_NATIVE_DRAW_DIAGNOSTICS", "EDEN_NATIVE_FRAME_CAPTURE",
                     "EDEN_NATIVE_SHADER_OVERRIDE_DIR", "EDEN_PUNCH_HOLE",
                     "EDEN_STARFOX_WINDOW_TRACE", "EDEN_VI2_MAX_RESOLUTION_MODE",
                     "EGLANTINE_EXPERIMENTAL_STATIC_VERTEX_REPACK", "EGLANTINE_TEST_VERTEX_REPACK")
        (self.bin / "nx2_switches.txt").write_text("".join(f"{name}=1\n" for name in supported))
        for name in supported:
            with self.subTest(name=name):
                self.assertEqual(self.run_probe(self.exe, name), "1")
                self.assertEqual(self.run_probe(self.exe, name, **{name: "2"}), "2")
        (self.config / "nx2_switches.txt").write_text("EDEN_STREAMLINE_DIR=/trusted\n")
        self.assertEqual(self.run_probe(self.exe, "EDEN_STREAMLINE_DIR"), "/trusted")

    def test_invalid_config_base_does_not_search_cwd(self):
        cwd_config = self.root / "lichii"
        cwd_config.mkdir()
        (cwd_config / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=99\n")
        for base in ("", "."):
            with self.subTest(base=base):
                self.assertEqual(self.run_probe(self.exe, **{CONFIG_ENV: base}), "unset")

    def test_executable_path_symlink_and_precedence(self):
        (self.root / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=99\n")
        self.assertEqual(self.run_probe(self.exe), "unset")
        (self.bin / "nx2_switches.txt").write_text('EDEN_NX2_PRELOAD_ALL_PIPELINES="1"\n')
        if IS_WINDOWS:
            self.assertEqual(self.run_probe(self.exe), "1")
            (self.config / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=2\n")
            self.assertEqual(self.run_probe(self.exe), "2")
            self.assertEqual(self.run_probe(self.exe, EDEN_NX2_PRELOAD_ALL_PIPELINES="3"), "3")
        else:
            linkdir = self.root / "links"
            linkdir.mkdir()
            (linkdir / "lichii").symlink_to(self.exe)
            self.assertEqual(self.run_probe("lichii", PATH=str(linkdir)), "1")
            (self.config / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=2\n")
            self.assertEqual(self.run_probe(linkdir / "lichii"), "2")
            self.assertEqual(self.run_probe(linkdir / "lichii", EDEN_NX2_PRELOAD_ALL_PIPELINES="3"), "3")

    @unittest.skipUnless(sys.platform.startswith("linux"), "AppImage requires Linux")
    def test_appimage_external_overrides_internal(self):
        (self.bin / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=1\n")
        outer = self.root / "app"
        outer.mkdir()
        image = outer / "Lichii.AppImage"
        image.touch()
        self.assertEqual(self.run_probe(self.bin / "lichii", APPIMAGE=str(image)), "1")
        self.assertEqual(self.run_probe(self.bin / "lichii", APPIMAGE=str(outer / "missing.AppImage")), "1")
        (outer / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=2\n")
        self.assertEqual(self.run_probe(self.bin / "lichii", APPIMAGE=str(image)), "2")
        link = self.root / "link.AppImage"
        link.symlink_to(image)
        self.assertEqual(self.run_probe(self.bin / "lichii", APPIMAGE=str(link)), "2")
        self.assertEqual(self.run_probe(self.bin / "lichii", APPIMAGE="app/Lichii.AppImage"), "1")
        (self.config / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=3\n")
        self.assertEqual(self.run_probe(self.bin / "lichii", APPIMAGE=str(image)), "3")
        self.assertEqual(self.run_probe(self.bin / "lichii", APPIMAGE=str(image), EDEN_NX2_PRELOAD_ALL_PIPELINES="4"), "4")

    @unittest.skipUnless(sys.platform == "darwin", "macOS bundle signing requires macOS")
    def test_signed_macos_resources_and_precedence(self):
        app = self.root / "Switch Probe.app"
        contents = app / "Contents"
        macos = contents / "MacOS"
        resources = contents / "Resources"
        macos.mkdir(parents=True)
        resources.mkdir()
        executable = macos / "lichii"
        shutil.copy2(self.bin / "lichii", executable)
        (contents / "Info.plist").write_bytes(plistlib.dumps({
            "CFBundleExecutable": "lichii",
            "CFBundleIdentifier": "io.github.zortos293.lichii.switch-probe",
            "CFBundlePackageType": "APPL",
        }))
        (resources / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=1\n")
        subprocess.run(["codesign", "--force", "--sign", "-", str(app)], check=True)
        subprocess.run(["codesign", "--verify", "--deep", "--strict", str(app)], check=True)

        link = self.root / "lichii"
        link.symlink_to(executable)
        self.assertEqual(self.run_probe(executable), "1")
        self.assertEqual(self.run_probe("lichii", PATH=str(self.root)), "1")
        (self.config / "nx2_switches.txt").write_text("EDEN_NX2_PRELOAD_ALL_PIPELINES=2\n")
        self.assertEqual(self.run_probe(link), "2")
        self.assertEqual(self.run_probe(link, EDEN_NX2_PRELOAD_ALL_PIPELINES="3"), "3")


if __name__ == "__main__":
    unittest.main()
