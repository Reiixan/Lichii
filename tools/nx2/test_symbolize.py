#!/usr/bin/env python3
"""Tests symbolize.py on a small ELF program, and archive-symbols.sh against a fake gh."""

import json
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest
import zipfile
from pathlib import Path
from unittest import mock

import symbolize

ARCHIVE = Path(__file__).resolve().parents[1] / "ci" / "archive-symbols.sh"
COMMIT = "1" * 40
SOURCE = """
#include <cstdio>
static inline int Inner(volatile int* p) {
    return *p + 1;
}
__attribute__((noinline)) int Outer(int* p) {
    return Inner(p) * 3;
}
int main(int argc, char**) {
    std::printf("%d", Outer(&argc));
}
"""
FAKE_GH = textwrap.dedent(r'''
    #!/usr/bin/env python3
    import os, sys
    with open(os.environ["FAKE_GH_LOG"], "a") as log:
        print(*(os.path.basename(arg) for arg in sys.argv[1:]), file=log)
    if sys.argv[1] == "api":
        print(os.environ["FAKE_GH_DRAFT"])
''').lstrip()


def build(directory, *flags):
    directory.mkdir()
    program = directory / "lichii"
    subprocess.run(["g++", "-O2", "-g1", "-Wl,--build-id", "-x", "c++", "-", "-o", program, *flags],
                   input=SOURCE, text=True, check=True)
    symbols = directory / "symbols"
    symbols.mkdir()
    subprocess.run(["objcopy", "--only-keep-debug", program, symbols / "lichii.debug"], check=True)
    subprocess.run(["strip", program], check=True)
    return program, symbols


class Symbolize(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)

    def test_symbols_match_only_the_program_they_came_from(self):
        program, symbols = build(self.root / "a")
        other, _ = build(self.root / "b", "-DOTHER", "-Wl,--defsym=other=1")
        self.assertRegex(symbolize.match(symbols, program.parent), r"^[0-9a-f]{40}$")
        with self.assertRaisesRegex(SystemExit, "does not match"):
            symbolize.match(symbols, other.parent)
        with self.assertRaisesRegex(SystemExit, "not abc"):
            symbolize.load(symbols, "abc")

    def test_address_gives_inlined_function_file_and_line(self):
        try:
            symbolize.find_symbolizer()
        except SystemExit:
            self.skipTest("llvm-symbolizer is not installed")
        _, symbols = build(self.root / "a")
        listing = subprocess.run(["nm", symbols / "lichii.debug"], capture_output=True, text=True,
                                 check=True).stdout
        start = next(int(line.split()[0], 16) for line in listing.splitlines() if "Outer" in line)
        frames = [("lichii", start + offset, False) for offset in range(12)] + [("other.dll", 1, False)]
        results = symbolize.symbolize(symbolize.load(symbols, None), frames)
        self.assertEqual(results.pop(), [])
        inlined = next(result for result in results if len(result) == 2)
        self.assertEqual([name.split("(")[0] for name, _ in inlined], ["Inner", "Outer"])
        self.assertTrue(inlined[0][1].endswith(":4"), inlined)
        self.assertTrue(inlined[1][1].endswith(":7"), inlined)

    def test_stack_frames_after_the_first_are_return_addresses(self):
        crash = "Host crash: unhandled exception at a.dll+0x10 on thread 1; stack: a.dll+0x10 lichii.exe+0x20"
        self.assertEqual(list(symbolize.parse_stack(crash)),
                         [("a.dll", 16, False), ("a.dll", 16, False), ("lichii.exe", 32, True)])
        self.assertEqual(list(symbolize.parse_stack("/opt/lichii(+0x10) [0x55]\n/opt/lichii(+0x20) [0x66]")),
                         [("lichii", 16, False), ("lichii", 32, True)])
        self.assertEqual(list(symbolize.parse_stack("4 0x0000014078b029 in eden-cli (+0x78b029) (0x007ffff)")),
                         [("eden-cli", 0x78B029, False)])

    def test_a_recursive_frame_is_a_return_address(self):
        crash = "Host crash: unhandled exception 0xc0000005 at a+0x10 on thread 1; stack: a+0x10 b+0x20 a+0x10"
        self.assertEqual([returns for *_, returns in symbolize.parse_stack(crash)],
                         [False, False, True, True])
        self.assertEqual([returns for *_, returns in symbolize.parse_stack("a+0x10 a+0x10")],
                         [False, True])

    def test_an_abort_stack_holds_only_return_addresses(self):
        crash = "Host crash: abort() on thread 1; stack: a+0x10 b+0x20"
        self.assertEqual([returns for *_, returns in symbolize.parse_stack(crash)], [True, True])

    def test_a_commit_built_twice_needs_the_id(self):
        runs = [{"id": i, "number": i, "title": f"release-binaries nightly {COMMIT}",
                 "created": f"2026-12-2{i}T00:00:00Z"} for i in (1, 2)]

        def api(path, *_, **__):
            run = path.split("/")[2]
            return [{"id": 5, "name": f"symbols-linux-x86_64-{COMMIT}-{run * 40}", "expired": False},
                    {"id": 6, "name": f"symbols-linux-x86_64-pgo-{COMMIT}-{'3' * 40}", "expired": False}]

        cached = self.root / "lichii-symbols" / f"linux-x86_64-{'2' * 40}"
        cached.mkdir(parents=True)
        with mock.patch.object(symbolize, "find_runs", return_value=(runs, None)), \
                mock.patch.object(symbolize, "api", api), \
                mock.patch.dict(os.environ, XDG_CACHE_HOME=str(self.root)):
            with self.assertRaisesRegex(SystemExit, "2 sets of linux-x86_64 symbols"):
                symbolize.fetch(COMMIT, "linux-x86_64", None)
            self.assertEqual(symbolize.fetch(COMMIT, "linux-x86_64", "2" * 40), cached)

    def test_stable_build_is_found_in_the_archive_after_its_run_expired(self):
        cached = self.root / "lichii-symbols" / "linux-x86_64-abc"
        cached.mkdir(parents=True)
        assets = [{"id": 1, "name": "symbols-build-7-linux-x86_64-abc.zip"},
                  {"id": 2, "name": "symbols-build-7-linux-x86_64-pgo-def.zip"},
                  {"id": 3, "name": "symbols-build-77-linux-x86_64-fed.zip"}]
        with mock.patch.object(symbolize, "find_runs", return_value=([], "build-7")), \
                mock.patch.object(symbolize, "api", return_value=assets), \
                mock.patch.dict(os.environ, XDG_CACHE_HOME=str(self.root)):
            self.assertEqual(symbolize.fetch("build-7", "linux-x86_64", None), cached)

    def test_id_finds_the_archive_past_a_live_artifact_of_another_build(self):
        cached = self.root / "lichii-symbols" / "linux-x86_64-abc"
        cached.mkdir(parents=True)

        def api(path, *_, **__):
            if path.startswith("releases"):
                return [{"id": 1, "name": "symbols-build-7-linux-x86_64-abc.zip"}]
            return [{"id": 5, "name": f"symbols-linux-x86_64-{COMMIT}-def", "expired": False}]

        runs = [{"id": 1, "number": 7, "created": "2026-12-21T00:00:00Z"}]
        with mock.patch.object(symbolize, "find_runs", return_value=(runs, "build-7")), \
                mock.patch.object(symbolize, "api", api), \
                mock.patch.dict(os.environ, XDG_CACHE_HOME=str(self.root)):
            self.assertEqual(symbolize.fetch("build-7", "linux-x86_64", "abc"), cached)

    def test_two_downloads_of_one_build_share_the_cache(self):
        cached = self.root / "lichii-symbols" / "linux-x86_64-abc"

        def download(*_, stdout, **__):
            with zipfile.ZipFile(stdout, "w") as archive:
                archive.writestr("lichii.debug", "mine")
            cached.mkdir()
            (cached / "lichii.debug").write_text("theirs")

        assets = [{"id": 1, "name": "symbols-build-7-linux-x86_64-abc.zip"}]
        with mock.patch.object(symbolize, "find_runs", return_value=([], "build-7")), \
                mock.patch.object(symbolize, "api", return_value=assets), \
                mock.patch.object(symbolize.subprocess, "run", download), \
                mock.patch.dict(os.environ, XDG_CACHE_HOME=str(self.root)):
            self.assertEqual(symbolize.fetch("build-7", "linux-x86_64", None), cached)
        self.assertEqual((cached / "lichii.debug").read_text(), "theirs")
        self.assertEqual(list(cached.parent.iterdir()), [cached])


class Archive(unittest.TestCase):
    def archive(self, draft):
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "gh").write_text(FAKE_GH)
            (root / "gh").chmod(0o755)
            for name in ("windows-x86_64", "linux-x86_64-pgo"):
                artifact = root / "symbols" / f"symbols-{name}-{COMMIT}-abc"
                artifact.mkdir(parents=True)
                (artifact / "lichii.debug").write_text(name)
            result = subprocess.run(
                [ARCHIVE, "build-7", COMMIT, root / "symbols"], capture_output=True, text=True,
                env={**os.environ, "PATH": f"{root}:{os.environ['PATH']}", "FAKE_GH_DRAFT": draft,
                     "FAKE_GH_LOG": str(root / "log"), "GITHUB_REPOSITORY": "o/r"})
            return result, (root / "log").read_text().splitlines()

    def test_creates_the_draft_once_and_uploads_each_platform(self):
        upload = ("release upload symbols symbols-build-7-linux-x86_64-pgo-abc.zip "
                  "symbols-build-7-windows-x86_64-abc.zip --repo r --clobber")
        result, log = self.archive("")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(log[1], r"^release create symbols .*--draft ")
        self.assertEqual(log[2], upload)
        result, log = self.archive("true")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(log[1:], [upload])

    def test_refuses_a_published_release(self):
        result, log = self.archive("false")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(len(log), 1)


if __name__ == "__main__":
    unittest.main()
