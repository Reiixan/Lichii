#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Sends made-up bug reports the way Lichii does, to fill a development server or to check a deployed one.

    python3 -I send_sample.py http://127.0.0.1:8770 --count 20
    python3 -I send_sample.py https://lichii-bugs.example --count 1 --megabytes 40 --delete

--delete removes each report again after the server confirmed it. Against 127.0.0.1 every report uses its own
made-up address, so the limits per address don't get in the way.
"""

import argparse
import datetime
import hashlib
import io
import json
import os
import random
import secrets
import struct
import urllib.request
import zipfile
import zlib

GAMES = [("0400C3F00006E000", "Mario Kart World", "1.4.0"), ("040074A01BF12000", "Donkey Kong Bananza", "2.0.0"),
         ("040077201BE50000", "Kirby Air Riders", "1.2.0"), ("0400486024DEC000", "The Legend of Zelda: Ocarina of Time", "1.0.1")]
GPUS = [("GeForce RTX 4070", "621.47"), ("GeForce RTX 3060", "620.15"), ("Radeon RX 7800 XT", "26.12.1"), ("Intel Arc B390", "32.0")]
BUILDS = [("nightly-f290bbeded", "nightly", "f290bbeded", "Nightly · 22 Dec 2026 · 20:42 UTC | nightly"),
          ("nightly-0d1788a731", "nightly", "0d1788a731", "Nightly · 21 Dec 2026 · 00:57 UTC | nightly"),
          ("build-731", "stable", "4c0e80c1aa", "Lichii 2026.12.2 | build-731")]
FAILURES = [
    ("previous", 'Host crash: unhandled exception 0xc0000005 at lichii.exe+0x1c4e7a2 on thread 18244 "GPU", info 0x0 0x18; '
                 "stack: lichii.exe+0x1c4e7a2 lichii.exe+0x1c4b310 lichii.exe+0x1c39f86"),
    ("previous", "Device loss occurred! First seen at vk_scheduler.cpp:412 (Submit) on thread 77"),
    ("current", "Emulated program broke execution! reason=0x00000000000000, info1=0x00000000000000, info2=0x00000000000000"),
    ("loading", ""), ("", "")]
DESCRIPTIONS = ["Road went pink, then it crashed", "Shadows flicker near water", "Never gets past Launching", ""]


def screenshot(width=320, height=180):
    rows = b"".join(b"\0" + bytes(v for x in range(width) for v in (x * 255 // width, y * 255 // height, 140)) for y in range(height))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def log_text(release, commit, program, failure):
    lines = [f"[   0.100000] Frontend <Info> qt_common/qt_common.cpp:246:Log: Release: {release} | {commit}",
             f"[   2.500000] Frontend <Info> lichii/main_window.cpp:3649:Boot: Booting game: {program} | Sample | 1.0"]
    lines += [f"[{t:4d}.000000] HW.GPU <Warning> video_core/sample.cpp:10:Draw: Draw skipped {t}" for t in range(3, 60)]
    if failure:
        lines.append(f"[  60.000000] Common <Critical> common/sample.cpp:20:Fail: {failure}")
    return "\n".join(lines) + "\n"


def sample(megabytes):
    program, title, version = random.choice(GAMES)
    gpu, driver = random.choice(GPUS)
    tag, channel, commit, release = random.choice(BUILDS)
    where, failure = random.choice(FAILURES)
    description = random.choice(DESCRIPTIONS)
    game = {"program_id": program, "version": version, "title": title, "switch2": True}
    manifest = {"format": "lichii-bug-bundle", "version": 1, "description": description, "game": game,
                "system": {"os": "Windows 11", "cpu": "AMD Ryzen 7 7700", "threads": 16, "ram_mib": 32768},
                "frame": {"captured": True, "frame": 51234, "passes": 118, "draws": 2961, "dispatches": 214},
                "frame_times": {"seconds": 10, "frames": 587, "fps": 58.7, "p99_ms": 24.6, "stutters": 4},
                "dropped": [{"what": "frame sampled textures", "files": 412, "bytes": 51200000, "reason": "size limit"}]}
    files = {"bundle.json": json.dumps(manifest), "README.md": "A made-up report for tests.",
             "settings.txt": "[Renderer] resolution_setup = Res2X (global: Res1X)\n[Renderer] use_vsync = Fifo\n",
             "mods.json": "[]", "screenshot.png": screenshot(),
             "logs/eden_log.txt": log_text(release, commit, program, failure if where == "current" else ""),
             "logs/eden_log.txt.old": log_text(release, commit, program, failure if where == "previous" else "")}
    if megabytes:
        files["frame/filler.bin"] = os.urandom(megabytes << 20)
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, data in files.items():
            archive.writestr(name, data)
    data = out.getvalue()
    now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    return data, {"schema": 1, "kind": "manual", "created_at": now, "description": description,
                  "build": {"tag": tag, "commit": commit, "channel": channel},
                  "platform": {"os": "windows", "os_version": "Windows 11 26H2", "arch": "x86_64"}, "game": game,
                  "gpu": {"name": gpu, "driver": driver, "api": "1.4.325"},
                  "state": "loading" if where == "loading" else "running",
                  "file": {"format": "lichii-bug-bundle", "format_version": 1, "bytes": len(data),
                           "sha256": hashlib.sha256(data).hexdigest()}}


class Client:
    def __init__(self, url):
        self.url = url.rstrip("/")
        self.headers = {"Authorization": "Bearer " + secrets.token_urlsafe(32), "User-Agent": "Lichii/sample",
                        "Accept": "application/json"}
        if self.url.startswith("http://127.0.0.1"):
            self.headers["CF-Connecting-IP"] = f"10.{random.randrange(256)}.{random.randrange(256)}.{random.randrange(256)}"

    def call(self, method, path, body=None, **headers):
        request = urllib.request.Request(self.url + path, data=body, method=method,
                                         headers={**self.headers, **{k.replace("_", "-"): v for k, v in headers.items()}})
        with urllib.request.urlopen(request, timeout=300) as answer:
            raw = answer.read()
        return json.loads(raw) if raw else None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("url")
    parser.add_argument("--count", type=int, default=1)
    parser.add_argument("--megabytes", type=int, default=0, help="extra random data in each ZIP")
    parser.add_argument("--delete", action="store_true")
    args = parser.parse_args()
    for _ in range(args.count):
        client = Client(args.url)
        data, body = sample(args.megabytes)
        report = client.call("POST", "/v1/reports", json.dumps(body).encode(), Content_Type="application/json")
        path, size = "/v1/reports/" + report["id"], report["part_bytes"]
        for n in range(report["part_count"]):
            part = data[n * size:(n + 1) * size]
            client.call("PUT", f"{path}/parts/{n}", part, Content_Type="application/octet-stream",
                        X_Part_SHA256=hashlib.sha256(part).hexdigest())
        print(json.dumps(client.call("POST", path + "/complete", b"")))
        if args.delete:
            client.call("DELETE", path)


if __name__ == "__main__":
    main()
