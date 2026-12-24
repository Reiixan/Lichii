#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fills an empty development server with invented reports, spread over two weeks, for the dashboard.

    python3 -I seed.py --uploads http://127.0.0.1:8770 --dashboard http://127.0.0.1:8780 --data data [--hostile]

Every report goes through the real upload API and is read by the real reader. Only then are the times in the
database moved into the past, because the server sets them itself. --hostile adds reports that try to break the pages.
"""

import argparse
import collections
import datetime
import hashlib
import io
import json
import pathlib
import random
import secrets
import sqlite3
import time
import urllib.request
import zipfile

ASSETS = pathlib.Path(__file__).resolve().parent / "assets"
UTC = datetime.timezone.utc
HOUR = 3600
DAY = 24 * HOUR
NOW = int(time.time())

GAMES = {
    "mkw": ("0400C3F00006E000", "Mario Kart World", "1.4.0"),
    "kar": ("040077201BE50000", "Kirby Air Riders", "1.2.0"),
    "dkb": ("040074A01BF12000", "Donkey Kong Bananza", "2.0.0"),
    "mp4": ("040019A01E2F2001", "Metroid Prime 4: Beyond", "1.1.0"),
    "totk": ("0400F2C0115B6001", "The Legend of Zelda: Tears of the Kingdom", "1.4.2"),
    "spl3": ("0100C2500FC20000", "Splatoon 3", "11.0.1"),
    "smw": ("010015100B514000", "Super Mario Bros. Wonder", "1.0.1"),
    "pik": ("0400B7C00933A000", "Pikmin 4", "1.1.0"),
}
NVIDIA = [("NVIDIA GeForce RTX 3060", "621.47"), ("NVIDIA GeForce RTX 4070", "621.47"), ("NVIDIA GeForce RTX 4060 Laptop GPU", "620.15"),
          ("NVIDIA GeForce RTX 5070 Ti", "621.47")]
AMD = [("AMD Radeon RX 7800 XT", "26.12.1"), ("AMD Radeon RX 9070 XT", "26.12.1")]
INTEL = [("Intel(R) Arc(TM) B580 Graphics", "32.0.101.8331")]
SYSTEMS = ["Windows 11 26H2"] * 9 + ["Ubuntu 24.04"]
CRASH = ('Host crash: unhandled exception 0xc0000005 at lichii.exe+0x1c4e7a2 on thread 18244 "GPU", info 0x0 0x18; stack: '
         + " ".join(f"lichii.exe+{offset}" for offset in ("0x1c4e7a2", "0x1c4b310", "0x1c39f86", "0x1d02c44", "0x1d01b70", "0x1b7710e",
                                                          "0x1aa93c2", "0x19fe020", "0x19e4417", "0x19e2b96", "0x88d1f4", "0x88c0aa")))
LOST = "Device loss occurred! First seen at vk_swapchain.cpp:412 (Present) on thread 77"
STOPPED = "GPU unresponsive: tick 88123 not reached after 10 s without progress; GPU at tick 88121"
MEMORY = "The GPU driver ran out of host memory"
ASSERT = "maxwell_dma.cpp: unreachable: unknown copy mode"


def nightly(days_ago):
    built = datetime.datetime.fromtimestamp(NOW, UTC).replace(hour=0, minute=41, second=0) - datetime.timedelta(days=days_ago)
    commit = hashlib.sha1(built.strftime("%Y%m%d").encode()).hexdigest()
    name = f"Nightly · {built.day} {built.strftime('%b %Y · %H:%M')} UTC"
    return {"tag": f"nightly-{commit[:10]}", "commit": commit, "channel": "nightly", "release": f"{name} | nightly", "at": int(built.timestamp())}


def stable(number, version, days_ago):
    return {"tag": f"build-{number}", "commit": hashlib.sha1(str(number).encode()).hexdigest(), "channel": "stable",
            "release": f"Lichii {version} | build-{number}", "at": NOW - days_ago * DAY}


BUILDS = [stable(701, "2026.12.1", 16), stable(731, "2026.12.2", 6), nightly(4), nightly(3), nightly(2), nightly(1), nightly(0)]


def build_for(at, back=0):
    """The newest build that was out at a time, or one from a few builds before it."""
    out = [b for b in sorted(BUILDS, key=lambda b: b["at"]) if b["at"] <= at] or BUILDS[:1]
    return out[max(0, len(out) - 1 - back)]


def at_day(days_ago, spread=1.0):
    """A time on a day before today, or before now when it is today."""
    if days_ago == 0:
        return NOW - int(random.uniform(0.02, min(1, spread)) * (NOW % DAY))
    return NOW - NOW % DAY - days_ago * DAY + int(random.uniform(0.1, 0.95) * DAY)


def log_text(build, program, failure, extra=()):
    head = [(0.1, "Frontend", "Info", f"Release: {build['release']} | {build['commit']}"), (2.5, "Frontend", "Info", f"Booting game: {program} | Sample | 1.0")]
    body = [(3 + i * 1.9, "HW.GPU", "Warning", "Draw skipped (no pipeline): vs=0x0 ps=0x0 rt0=0x4131e0000 3840x2176") for i in range(212)]
    body += [(4 + i * 1.7, "Render.Vulkan", "Info", f"Runtime pipelines in the last 10 s: {i % 5} built, {i % 7 * 1.9:.1f} ms on the GPU thread") for i in range(236)]
    body += list(extra)
    tail = [(409.774, "Service.HID", "Info", "SetPollingMode: Set polling mode 0, device_index=3"),
            (411.87, "HW.Memory", "Error", "ReportUnmappedRead: Unmapped Device ReadBlock (size = 69632, 4096 bytes unmapped)"),
            (412.204, "HW.Memory", "Error", "ReportUnmappedRead: Unmapped Device ReadBlock (size = 69632, 4096 bytes unmapped)")]
    if failure:
        tail += [(412.338, "Common", "Critical", failure), (412.391, "Common", "Critical", "Host crash: minidump of process 9120 written next to the log")]
    lines = head + sorted(body) + tail
    return "\n".join(f"[{at:12.6f}] {name} <{level}> sample/sample.cpp:10:Sample: {text}" for at, name, level, text in lines) + "\n"


def frame_files():
    draws = [("shadow", 9, 8, "D16_UNORM"), ("depth", 22, 8, "D32_FLOAT"), ("colour", 23, 0, "A8B8G8R8_UNORM"),
             ("normal", 23, 1, "A2B10G10R10_UNORM"), ("lit", 71, 0, "R16G16B16A16_FLOAT")]
    lines, files = [{"kind": "frame", "frame": 51234, "seconds": 409.1}], {}
    for i, (image, at, slot, form) in enumerate(draws + [("lit", None, 0, "A8B8G8R8_UNORM")]):
        name = f"{i:04}_" + ("present" if at is None else f"pass{at:03}_rt{slot}") + ".jpg"
        files["frame/" + name] = (ASSETS / f"{image}.jpg").read_bytes()
        where = {"kind": "present", "after_draws": 2961} if at is None else {"kind": "pass", "pass": at, "first_draw": at * 20, "draw_count": 20, "slot": slot}
        lines.append({"name": name[:-4], **where, "format": form, "width": 1920, "height": 1080, "raw": None, "png": None, "preview": name})
    files["frame/manifest.jsonl"] = "\n".join(json.dumps(line) for line in lines) + "\n"
    return files


SETTINGS = """[Renderer] resolution_setup = Res2X (default: Res1X)
[Renderer] gpu_accuracy = Low (default: High)
[Renderer] vram_usage_mode = Aggressive (default: Conservative)
[Renderer] use_vsync = Mailbox (default: Fifo)
[Renderer] mkw_60fps = true (global: false) (default: false)
[Audio] volume = 100 (default: 100)
"""
MODS = [{"name": "Update", "version": "1.4.0", "type": "update", "enabled": True}]


def make_zip(report):
    build, (program, title, version) = report["build"], report["game"]
    current, previous = (report["failure"], None) if report["where"] == "current" else (None, report["failure"])
    full = report["full"]
    manifest = {"format": "lichii-bug-bundle", "version": 1, "description": report["description"],
                "system": {"os": report["system"], "cpu": "AMD Ryzen 7 7700", "threads": 16, "ram_mib": 32600},
                "frame": {"captured": full, "error": "" if full else "Capture timed out.", "frame": 51234, "passes": 118, "draws": 2961, "dispatches": 214},
                "frame_times": {"seconds": 10, "frames": 587, "fps": 58.7, "p99_ms": 24.6, "stutters": 4}}
    if full:
        manifest["dropped"] = [{"what": "frame sampled textures", "files": 412, "bytes": 51200000, "reason": "size limit"}]
    files = {"bundle.json": json.dumps(manifest), "README.md": "An invented report for tests.", "settings.txt": SETTINGS, "mods.json": json.dumps(MODS),
             "logs/eden_log.txt": log_text(build, program, current, report["extra"]), "logs/eden_log.txt.old": log_text(build, program, previous)}
    if full:
        files |= {"screenshot.png": (ASSETS / "screenshot.png").read_bytes(), **frame_files()}
    files |= report["files"]
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, data in files.items():
            archive.writestr(name, data)
    return out.getvalue()


def call(base, method, path, body=None, headers=()):
    request = urllib.request.Request(base + path, data=body, method=method, headers=dict(headers))
    with urllib.request.urlopen(request, timeout=120) as answer:
        raw = answer.read()
    return json.loads(raw) if raw else None


def report(game, build, at, description="", failure=None, where="previous", state="running", gpu=None, full=False, files=None, extra=(), arrived=1.0, bad=False):
    return {"game": GAMES[game], "build": build, "at": at, "description": description, "failure": failure, "where": where, "state": state,
            "gpu": gpu or random.choice(NVIDIA + AMD), "system": random.choice(SYSTEMS), "full": full, "files": files or {}, "extra": extra, "arrived": arrived, "bad": bad}


def send(base, r):
    data = b"not a ZIP at all" if r["bad"] else make_zip(r)
    program, title, version = r["game"]
    created = datetime.datetime.fromtimestamp(r["at"], UTC).strftime("%Y-%m-%dT%H:%M:%SZ")
    body = {"schema": 1, "kind": "manual", "created_at": created, "description": r["description"],
            "build": {k: r["build"][k] for k in ("tag", "commit", "channel")},
            "platform": {"os": "windows" if "Windows" in r["system"] else "linux", "os_version": r["system"], "arch": "x86_64"},
            "game": {"program_id": program, "version": version, "title": title, "switch2": program.startswith("04")},
            "gpu": {"name": r["gpu"][0], "driver": r["gpu"][1], "api": "1.4.325"}, "state": r["state"],
            "file": {"format": "lichii-bug-bundle", "format_version": 1, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}}
    if r["arrived"] < 1:
        body["file"]["bytes"] = int(18.4 * 2**20)
    headers = {"Authorization": "Bearer " + secrets.token_urlsafe(32), "CF-Connecting-IP": ".".join(str(random.randrange(1, 255)) for _ in range(4))}
    made = call(base, "POST", "/v1/reports", json.dumps(body).encode(), {**headers, "Content-Type": "application/json"})
    r["id"], size = made["id"], made["part_bytes"]
    if r["arrived"] < 1:
        data = bytes(int(made["part_count"] * r["arrived"]) * size)
    for n in range(-(-len(data) // size)):
        part = data[n * size:(n + 1) * size]
        call(base, "PUT", f"/v1/reports/{r['id']}/parts/{n}", part, {**headers, "X-Part-SHA256": hashlib.sha256(part).hexdigest()})
    if r["arrived"] == 1:
        call(base, "POST", f"/v1/reports/{r['id']}/complete", b"", headers)
    return r["id"]


def daily(game, counts, **values):
    """One report per count, oldest day first, ending today."""
    out = []
    for i, n in enumerate(counts):
        for _ in range(n):
            at = at_day(len(counts) - 1 - i)
            out.append(report(game, build_for(at, random.choice((0, 0, 1, 2))), at, **values))
    return out


def problems():
    joining = []
    today, midnight = nightly(0), NOW - NOW % DAY
    for at in [nightly(1)["at"] + HOUR // 2 + i * (midnight - nightly(1)["at"] - HOUR) // 13 for i in range(13)]:
        joining.append(report("mkw", nightly(1), at, failure=CRASH, gpu=random.choice(NVIDIA)))
    for i in range(21):
        at = NOW - 240 - int((i / 21) ** 1.6 * max(HOUR, NOW - midnight - 2 * HOUR))
        joining.append(report("mkw", today if at > today["at"] + HOUR and i % 3 else nightly(1), at, failure=CRASH, gpu=NVIDIA[i % 4]))
    joining[-3].update(description="Road went pink, then it crashed", full=True, gpu=NVIDIA[1], build=nightly(1), at=NOW - 48 * 60)
    joining[-9].update(description="Crashed in the second lap of Mario Bros. Circuit")
    driver = lambda: random.choice(AMD)
    out = {
        "joining": joining,
        "launching": daily("kar", [4, 6, 7, 6], state="loading"),
        "fence": daily("dkb", [2, 3, 1, 2, 4, 3, 3, 1], failure=STOPPED),
        "lost": [dict(r, gpu=driver()) for r in daily("mp4", [3, 2, 4, 3, 2], failure=LOST)],
        "shadows": [dict(r, description=d, full=not i) for i, (r, d) in enumerate(zip(daily("totk", [1, 0, 2, 1, 2, 1]), (
            "Shadows flicker near water", "Flickering shadows at the lake", "Shadow of trees blinks when I walk", "Same flicker as yesterday",
            "Water edge shadows flash on and off", "Shadows flicker near water", "Shadows")))],
        "memory": daily("spl3", [1, 1, 0, 2, 0, 1, 0, 0, 1], failure=MEMORY, where="current"),
        "saves": daily("smw", [2, 3, 1, 2, 1, 2, 1], state="stuck"),
        "copy": daily("pik", [1, 2, 0, 1, 0, 0, 0, 0, 0], failure=ASSERT),
        # Other Mario Kart World reports, so older builds have something to compare the crash with.
        "other": [report("mkw", nightly(3), at_day(3)) for _ in range(5)] + [report("mkw", nightly(2), at_day(2)) for _ in range(9)],
    }
    out["other"][0]["description"] = "Music stops after a race"
    out["other"][6]["description"] = "Can we get split screen for four players? It works on the console and I would love to use it with my family over the holidays. Everything else runs great, thank you!"
    out["uploading"] = [report("mkw", today, NOW - 200, "Pink road again, this time in the tunnel", gpu=NVIDIA[1], arrived=0.67),
                        report("dkb", today, NOW - 5 * HOUR, "Froze in the lagoon", gpu=AMD[0], arrived=0.34)]
    out["refused"] = [report("dkb", today, NOW - 7 * HOUR, "Second try", bad=True)]
    return out


HOSTILE_TEXT = '<img src=x onerror="document.title=\'owned\'"><script>document.title="owned"</script> [x](javascript:alert(1)) \u202egnp.exe'


def hostile():
    """Everything a stranger controls, filled with things that would hurt a page that trusts it."""
    build = {"tag": "dev-1a2b3c4", "commit": "<b>", "channel": "dev", "release": "x", "at": NOW}
    line = 'Host crash: unhandled exception 0xc0000005 at <img/src=x/onerror=document.title="owned">+0x1 on thread 1 "<script>document.title=1</script>", stack: <svg/onload=document.title="owned">+0x1'
    entries = [{"kind": "pass", "pass": 1, "slot": 0, "preview": name, "width": "<b>", "height": {}, "format": ["x"]}
               for name in ("../../../../server", "https://evil.example/a.jpg", "//evil.example/a.jpg", "a.svg", "ok.jpg", "page.html", 7, None)]
    bundle = {"format": "lichii-bug-bundle", "version": 1, "system": {"cpu": HOSTILE_TEXT, "threads": "<b>", "ram_mib": [1]},
              "frame": {"captured": True, "frame": "<b>", "passes": -1, "error": HOSTILE_TEXT},
              "frame_times": {"frames": 5, "fps": "<b>", "stutters": {}}, "dropped": [{"what": HOSTILE_TEXT, "files": 2, "bytes": 3, "reason": "<b>"}, 5, None]}
    files = {"bundle.json": json.dumps(bundle), "mods.json": json.dumps([{"name": HOSTILE_TEXT, "type": "mod", "enabled": True}, 4, None, {"name": {}}]),
             "settings.txt": f"[Renderer] {'<b>x</b>'} = {HOSTILE_TEXT} (default: <i>y</i>)\n",
             "frame/manifest.jsonl": "not json\n[1]\nnull\n" + "\n".join(json.dumps(e) for e in entries), "frame/ok.jpg": (ASSETS / "lit.jpg").read_bytes(),
             "frame/page.html": "<script>1</script>", "screenshot.png": '<svg xmlns="http://www.w3.org/2000/svg" onload="alert(1)"/>'}
    GAMES["bad"] = ("0100BAD0BAD0B000", HOSTILE_TEXT, "<b>1</b>")
    common = {"gpu": ("<b>GPU</b> NVIDIA " + "W" * 120, HOSTILE_TEXT), "files": files, "extra": [(9.0, "<b>Class</b>", "Error", HOSTILE_TEXT)]}
    return [report("bad", build, NOW - 90, HOSTILE_TEXT, failure=line, **common),
            report("bad", build, NOW - 60, "A" * 3900, failure=line, where="current", **common)]


def shift(data, reports):
    db = sqlite3.connect(data / "reports.sqlite3", timeout=30)
    with db:
        for r in reports:
            expires = r["at"] + (7 if r["arrived"] < 1 else 90) * DAY
            db.execute("UPDATE reports SET registered_at=?, received_at=iif(received_at IS NULL, NULL, ?), expires_at=? WHERE id=?", (r["at"], r["at"] + 60, expires, r["id"]))
        first = collections.defaultdict(lambda: NOW)
        for r in reports:
            first[r["build"]["tag"]] = min(first[r["build"]["tag"]], r["at"])
        for tag, at in first.items():
            db.execute("UPDATE builds SET first_seen=? WHERE tag=?", (at, tag))
    db.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--uploads", required=True)
    parser.add_argument("--dashboard", required=True)
    parser.add_argument("--data", required=True, type=pathlib.Path)
    parser.add_argument("--hostile", action="store_true")
    args = parser.parse_args()
    random.seed(4)
    sets = problems()
    if args.hostile:
        sets["hostile"] = hostile()
    everything = [r for reports in sets.values() for r in reports]
    for r in everything:
        send(args.uploads, r)
    api = lambda method, path, body=None: call(args.dashboard + "/api/v1", method, path, body and json.dumps(body).encode(), {"Content-Type": "application/json"})
    while api("GET", "/server")["waiting_to_read"]:
        time.sleep(0.3)
    api("POST", "/problems", {"title": "“Shadows flicker near water”", "report_ids": [r["id"] for r in sets["shadows"]]})
    shift(args.data, everything)

    problem = {name: api("GET", f"/reports/{reports[0]['id']}")["problem_id"] for name, reports in sets.items()}
    edit = lambda name, **change: api("PATCH", f"/problems/{problem[name]}", change)
    issue = "https://github.com/zortos293/lichii/issues/"
    edit("joining", title="Crash while joining textures")
    edit("launching", title="Never gets past Launching", status="investigating", issue=issue + "9003",
         note="Reproduced on a test machine. Now checking why the first frame never finishes.")
    edit("fence", title="GPU thread waits on a fence forever", issue=issue + "9001")
    edit("lost", title="Vulkan device lost while presenting")
    edit("memory", title="Out of video memory after a match", issue=issue + "9004")
    edit("saves", title="Freezes when the save list opens", status="fixed", fixed_in="next-nightly")
    edit("copy", title="Unknown copy mode in the caves", status="ignored")
    api("PATCH", f"/reports/{sets['joining'][-3]['id']}", {"pinned": True})
    print(json.dumps({"problems": problem, "reports": {name: [r["id"] for r in reports] for name, reports in sets.items()}}))


if __name__ == "__main__":
    main()
