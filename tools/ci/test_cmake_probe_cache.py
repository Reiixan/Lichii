#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

import pathlib
import tempfile
import unittest

import cmake_probe_cache


SAMPLE_CACHE = """
// This is the CMakeCache file.
# Comment line
CMAKE_C_COMPILER:FILEPATH=/usr/bin/gcc
CMAKE_BUILD_TYPE:STRING=Release
HAVE_STDINT_H:INTERNAL=1
HAVE_SYS_TYPES_H:INTERNAL=1
HAVE_UNISTD_H:INTERNAL=
SIZEOF_INT:INTERNAL=4
HAVE_SIZEOF_INT:INTERNAL=TRUE
SDL_CPU_X64:INTERNAL=1
SDL_CPU_ARM64:INTERNAL=
TUKLIB_CPUCORES_SCHED_GETAFFINITY:INTERNAL=1
BOOST_FILESYSTEM_HAS_STATX:INTERNAL=
HAVE_MY_CUSTOM_DIR:INTERNAL=1
HAVE_STRANGE_VALUE:INTERNAL=/usr/include/foo.h
ENABLE_QT:BOOL=ON
LICHII_TESTS:BOOL=OFF
Qt6_DIR:PATH=/home/runner/Qt
WORDS_BIGENDIAN:INTERNAL=0
"""


class CMakeProbeCacheTest(unittest.TestCase):
    def test_extracts_only_safe_feature_probes(self) -> None:
        probes = dict(cmake_probe_cache.extract_probes(SAMPLE_CACHE))
        self.assertEqual(
            probes,
            {
                "BOOST_FILESYSTEM_HAS_STATX": "",
                "HAVE_SIZEOF_INT": "TRUE",
                "HAVE_STDINT_H": "1",
                "HAVE_SYS_TYPES_H": "1",
                "HAVE_UNISTD_H": "",
                "SDL_CPU_ARM64": "",
                "SDL_CPU_X64": "1",
                "SIZEOF_INT": "4",
                "TUKLIB_CPUCORES_SCHED_GETAFFINITY": "1",
                "WORDS_BIGENDIAN": "0",
            },
        )

    def test_rejects_paths_and_build_options(self) -> None:
        probes = dict(cmake_probe_cache.extract_probes(SAMPLE_CACHE))
        for forbidden in (
            "CMAKE_C_COMPILER",
            "CMAKE_BUILD_TYPE",
            "HAVE_MY_CUSTOM_DIR",
            "HAVE_STRANGE_VALUE",
            "ENABLE_QT",
            "LICHII_TESTS",
            "Qt6_DIR",
        ):
            self.assertNotIn(forbidden, probes)

    def test_main_writes_valid_preload_script(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            cache_file = root / "CMakeCache.txt"
            out_file = root / "probes.cmake"
            cache_file.write_text(SAMPLE_CACHE, encoding="utf-8")
            rc = cmake_probe_cache.main([str(cache_file), str(out_file)])
            self.assertEqual(rc, 0)
            content = out_file.read_text(encoding="utf-8")
            self.assertIn('set(HAVE_STDINT_H "1" CACHE INTERNAL "Cached CI feature probe")', content)
            self.assertIn('set(SIZEOF_INT "4" CACHE INTERNAL "Cached CI feature probe")', content)
            self.assertNotIn("CMAKE_C_COMPILER", content)


if __name__ == "__main__":
    unittest.main()
