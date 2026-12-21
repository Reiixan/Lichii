#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests npdm_info.py's META header fields on a synthetic main.npdm."""

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / "npdm_info.py"


def make_npdm():
    """META header as ProgramMetadata::Header lays it out, plus an empty ACI0."""
    meta = bytearray(0x80)
    meta[0:4] = b"META"
    meta[0x0C] = 1
    meta[0x0E] = 44
    meta[0x0F] = 0
    struct.pack_into("<I", meta, 0x10, 0xDEADBEEF)  # reserved
    struct.pack_into("<I", meta, 0x14, 0x1FE00000)  # system_resource_size
    struct.pack_into("<I", meta, 0x18, 0x12345678)  # process_category
    struct.pack_into("<I", meta, 0x1C, 0x100000)  # main_stack_size
    meta[0x20:0x24] = b"test"
    aci = bytearray(0x40)
    aci[0:4] = b"ACI0"
    struct.pack_into("<Q", aci, 0x10, 0x0100000000001000)
    struct.pack_into("<IIIIII", aci, 0x20, 0x40, 0, 0x40, 0, 0x40, 0)
    struct.pack_into("<IIII", meta, 0x70, 0x80, len(aci), 0, 0)
    return bytes(meta + aci)


class NpdmInfo(unittest.TestCase):
    def test_header_fields(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "main.npdm"
            path.write_bytes(make_npdm())
            out = subprocess.run([sys.executable, "-I", str(SCRIPT), str(path)],
                                 capture_output=True, text=True, check=True).stdout
        header = out.splitlines()[0]
        self.assertIn("sys_res=0x1fe00000 ", header)
        self.assertIn("process_category=0x12345678 ", header)
        self.assertIn("stack=0x100000 ", header)
        self.assertIn("name=test", header)


if __name__ == "__main__":
    unittest.main()
