#!/usr/bin/env python3
"""Turns crash addresses of a CI build into function, file and line (docs/nx2/symbols.md).

  symbolize.py build-731 -p windows-x86_64 0x286f759 lichii.exe+0x16f0de7
  symbolize.py nx2-nightly-a80f231c6b -p windows-x86_64 --stack eden_log.txt
  symbolize.py --symbols <dir with the symbol files> 0x286f759

Addresses are hex offsets from the module's load address, as in Lichii's "Host crash" line."""

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

REPO = "zortos293/lichii"
WORKFLOW = "release-binaries.yml"
DRAFT = "symbols"
MACHO_BASE = 0x100000000
# A frame: lichii.exe+0x1234, glibc's /path/lichii(+0x1234) or winedbg's lichii (+0x1234).
FRAME = re.compile(r"([\w.-]+) ?\(?\+(0x[0-9a-fA-F]+)")
CHECKOUT = re.compile(r"^.*[\\/]lichii[\\/]lichii[\\/]", re.IGNORECASE)


def elf_id(data):
    if data[4:6] != b"\x02\x01":
        return None
    offset, = struct.unpack_from("<Q", data, 0x28)
    size, count = struct.unpack_from("<HH", data, 0x3A)
    for i in range(count):
        kind, _, _, start, length = struct.unpack_from("<IQQQQ", data, offset + i * size + 4)
        end = start + length
        while kind == 7 and start + 12 <= end:
            name, desc, note = struct.unpack_from("<III", data, start)
            at = start + 12 + (name + 3 & ~3)
            if note == 3 and data[start + 12:start + 12 + name] == b"GNU\0":
                return data[at:at + desc].hex()
            start = at + (desc + 3 & ~3)
    return None


def pe_id(data):
    pe, = struct.unpack_from("<I", data, 0x3C)
    sections, optional = struct.unpack_from("<H12xH", data, pe + 6)
    directory, = struct.unpack_from("<I", data, pe + 24 + 112 + 6 * 8)
    entries = struct.unpack_from("<I", data, pe + 24 + 112 + 6 * 8 + 4)[0] // 28
    for i in range(sections):
        size, start, _, raw = struct.unpack_from("<4I", data, pe + 24 + optional + i * 40 + 8)
        if start <= directory < start + size:
            for entry in range(raw + directory - start, raw + directory - start + entries * 28, 28):
                kind, _, _, at = struct.unpack_from("<4I", data, entry + 12)
                if kind == 2 and data[at:at + 4] == b"RSDS":
                    return guid(data[at + 4:at + 20])
    return None


def pdb_id(data):
    block, _, _, size, _, table = struct.unpack_from("<6I", data, 32)

    def pages(length):
        return (length + block - 1) // block

    blocks = struct.unpack_from(f"<{pages(size)}I", data, table * block)
    directory = b"".join(data[b * block:(b + 1) * block] for b in blocks)
    count, first, second = struct.unpack_from("<3I", directory)
    if second == 0xFFFFFFFF:
        return None
    first = 0 if first == 0xFFFFFFFF else first
    # Stream 1 holds the version, signature, age and GUID.
    info = struct.unpack_from("<I", directory, 4 + 4 * count + 4 * pages(first))[0] * block
    return guid(data[info + 12:info + 28])


def macho_id(data):
    at = 32
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        command, size = struct.unpack_from("<II", data, at)
        if command == 0x1B:
            return data[at + 8:at + 24].hex()
        at += size
    return None


def guid(raw):
    a, b, c = struct.unpack_from("<IHH", raw)
    return f"{a:08x}{b:04x}{c:04x}{raw[8:16].hex()}"


def binary_id(path):
    """The ELF build ID, PDB GUID or Mach-O UUID, as lowercase hex; None if the file has none."""
    data = Path(path).read_bytes()
    for magic, read in ((b"\x7fELF", elf_id), (b"MZ", pe_id), (b"Microsoft C/C++ MSF 7.00", pdb_id),
                        (b"\xcf\xfa\xed\xfe", macho_id)):
        if data.startswith(magic):
            return read(data)
    return None


def normal_id(text):
    return re.sub(r"[^0-9a-f]", "", text.lower())


def match(symbols, shipped):
    """Checks every symbol file against the program that ships, and returns lichii's ID."""
    ids = {}
    for file in sorted(Path(symbols).iterdir()):
        program = Path(shipped) / (file.stem if file.suffix == ".debug" else file.stem + ".exe")
        found, expected = binary_id(file), binary_id(program)
        if not found or found != expected:
            sys.exit(f"{file} ({found}) does not match {program} ({expected})")
        ids[file.stem] = found
    if "lichii" not in ids:
        sys.exit(f"{symbols} has no symbols for lichii")
    return ids["lichii"]


def gh(*args, missing_ok=False):
    result = subprocess.run(["gh", *args], capture_output=True, text=True)
    if result.returncode:
        if missing_ok and re.search(r"404|422|not found", result.stderr, re.IGNORECASE):
            return None
        sys.exit(f"gh {' '.join(args)}: {result.stderr.strip()}")
    return result.stdout


def api(path, jq, missing_ok=False):
    out = gh("api", "--paginate", f"repos/{REPO}/{path}", "--jq", f"{jq} | tojson",
             missing_ok=missing_ok)
    return [json.loads(line) for line in (out or "").splitlines()]


def find_runs(build):
    """The CI runs that made a build, and its stable tag if it has one."""
    fields = "{id, number: .run_number, title: .display_title, created: .created_at}"
    runs = f"actions/workflows/{WORKFLOW}/runs?per_page=100"
    if tag := re.search(r"build-([1-9]\d*)", build):
        # The newest runs come first, so stop at the one asked for instead of reading every page.
        number = int(tag[1])
        for page in range(1, 11):
            found = json.loads(gh("api", f"repos/{REPO}/{runs}&page={page}", "--jq",
                                  f"[.workflow_runs[] | {fields}]"))
            hits = [run for run in found if run["number"] == number]
            if hits or not found or found[-1]["number"] < number:
                return hits, tag[0]
        return [], tag[0]
    built = None
    if re.fullmatch(r"nightly(-\d{4}-\d\d-\d\d(-\d+)?)?", build):
        notes = gh("api", f"repos/{REPO}/releases/tags/{build}", "--jq", ".body")
        commit = re.search(r"\b[0-9a-f]{40}\b", notes)[0]
        built = re.search(r"built (\S+) (\d\d:\d\d) UTC", notes)
    elif sha := re.search(r"(?<![0-9a-z])[0-9a-f]{7,40}$", build):
        commit = gh("api", f"repos/{REPO}/commits/{sha[0]}", "--jq", ".sha").strip()
    else:
        sys.exit(f"'{build}' is not a build tag, a nightly or a commit")
    found = api(f"{runs}&head_sha={commit}", f".workflow_runs[] | {fields}")
    if "nightly" in build:
        found = [run for run in found if run["title"] == f"release-binaries nightly {commit}"]
    if built:
        found = [run for run in found if run["created"].startswith(f"{built[1]}T{built[2]}")]
    return found, None


def fetch(build, platform, wanted):
    """Downloads one build's symbols, or finds them in the cache, and returns their directory."""
    runs, tag = find_runs(build)
    name = re.compile(rf"symbols-{re.escape(platform)}-[0-9a-f]{{40}}(?:-([0-9a-f]+))?")
    found = []
    for run in runs:
        for item in api(f"actions/runs/{run['id']}/artifacts?per_page=100",
                        ".artifacts[] | {id, name, expired}"):
            if (hit := name.fullmatch(item["name"])) and not item["expired"]:
                found.append((hit[1], f"run {run['number']} of {run['created']}",
                              f"actions/artifacts/{item['id']}/zip"))
    if wanted:
        found = [item for item in found if item[0] in (wanted, None)]
    if tag and not found:
        archive = re.compile(rf"symbols-{tag}-{re.escape(platform)}-([0-9a-f]+)\.zip")
        for item in api("releases?per_page=100",
                        f'.[] | select(.draft and .tag_name == "{DRAFT}") | .assets[] | {{id, name}}'):
            if (hit := archive.fullmatch(item["name"])) and wanted in (hit[1], None):
                found.append((hit[1], f"the archive of {tag}", f"releases/assets/{item['id']}"))
    if len(found) != 1:
        lines = "".join(f"\n  {binary or 'unknown ID'}  {source}" for binary, source, _ in found)
        sys.exit(f"{len(found)} sets of {platform} symbols match {build}"
                 + (f"; pick one with --id:{lines}" if found else ""))
    binary, source, url = found[0]
    cache = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "lichii-symbols"
    target = cache / re.sub(r"\W+", "-", f"{platform}-{binary or url}")
    if not target.exists():
        print(f"Downloading the {platform} symbols from {source}", file=sys.stderr)
        cache.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=cache) as scratch:
            archive = Path(scratch) / "symbols.zip"
            with archive.open("wb") as file:
                accept = "application/octet-stream" if "assets" in url else "application/json"
                subprocess.run(["gh", "api", "-H", f"Accept: {accept}", f"repos/{REPO}/{url}"],
                               stdout=file, check=True)
            unpacked = Path(scratch) / "symbols"
            zipfile.ZipFile(archive).extractall(unpacked)
            try:
                unpacked.rename(target)
            except OSError:
                # Another run may have stored the same symbols meanwhile.
                if not target.exists():
                    raise
    return target


def load(directory, wanted):
    """Maps module names to symbol files, refusing a PDB that is not its program's."""
    modules = {}
    for file in sorted(Path(directory).iterdir()):
        if file.suffix == ".debug":
            modules[file.stem] = file
        elif file.suffix == ".pdb":
            program = file.with_suffix(".exe")
            if not program.exists():
                sys.exit(f"{file} needs {program.name} from the same build next to it")
            if binary_id(program) != binary_id(file):
                sys.exit(f"{file.name} and {program.name} are from different builds")
            modules[file.stem] = program
    if "lichii" not in modules:
        sys.exit(f"{directory} has no symbols for lichii")
    if wanted and binary_id(modules["lichii"]) != wanted:
        sys.exit(f"{directory} holds {binary_id(modules['lichii'])}, not {wanted}")
    return modules


def parse_stack(text):
    """Yields (module, offset, is a return address). A return address is after its call, which
    can already be the next line, so it is looked up one byte earlier. In a log, only the crash
    lines count: they name an exception's address before the stack, which then starts with it."""
    lines = text.splitlines()
    crashes = [line for line in lines if "Host crash:" in line]
    first = True
    for line in crashes or lines:
        frames = [(module, int(offset, 16)) for module, offset in FRAME.findall(line)]
        if crashes:
            fault = FRAME.search(line.partition("; stack:")[0])
            exact = (1 + (frames[1:2] == frames[:1])) if fault else 0
        else:
            exact = 1 if first or len(frames) > 1 else 0
        for i, frame in enumerate(frames):
            yield *frame, i >= exact
        first = first and not frames


def find_symbolizer():
    names = ["llvm-symbolizer", *(f"llvm-symbolizer-{major}" for major in range(30, 13, -1))]
    found = next(filter(None, map(shutil.which, names)), None)
    return found or sys.exit("Install LLVM: llvm-symbolizer is not on PATH")


def symbolize(modules, frames):
    """Returns one list of (function, position) per frame, innermost inline call first."""
    results = [[] for _ in frames]
    symbolizer = find_symbolizer()
    for name, file in modules.items():
        wanted = [i for i, (module, _, _) in enumerate(frames)
                  if module.lower().removesuffix(".exe") == name]
        if not wanted:
            continue
        with file.open("rb") as opened:
            base = MACHO_BASE if opened.read(4) == b"\xcf\xfa\xed\xfe" else 0
        addresses = [hex(base + frames[i][1] - frames[i][2]) for i in wanted]
        out = subprocess.run([symbolizer, f"--obj={file}", "--relative-address", "--inlines",
                              "--output-style=JSON"], input="\n".join(addresses) + "\n",
                             capture_output=True, text=True, check=True).stdout
        for i, line in zip(wanted, out.splitlines(), strict=True):
            for symbol in json.loads(line).get("Symbol", []):
                if symbol["FunctionName"]:
                    path = CHECKOUT.sub("", symbol["FileName"]).replace("\\", "/")
                    results[i].append((symbol["FunctionName"],
                                       f"{path}:{symbol['Line']}" if path else "no line"))
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("items", nargs="*", metavar="build, addresses",
                        help="build-N, nightly, nightly-YYYY-MM-DD, a commit or the log's version "
                             "(left out with --symbols), then addresses")
    parser.add_argument("-p", "--platform", default="windows-x86_64",
                        help="package name, such as linux-x86_64-pgo (default: %(default)s)")
    parser.add_argument("--id", type=normal_id, help="build ID or PDB GUID of lichii")
    parser.add_argument("--stack", metavar="FILE", help="text with module+0x frames; - reads stdin")
    parser.add_argument("--symbols", metavar="DIR", help="use these symbol files")
    parser.add_argument("--match", nargs=2, metavar=("SYMBOLS", "SHIPPED"),
                        help="CI: check symbol files against the packaged programs, print the ID")
    args = parser.parse_intermixed_args()
    if args.match:
        print(match(*args.match))
        return
    if not args.symbols and not args.items:
        parser.error("name a build or pass --symbols")
    addresses = args.items if args.symbols else args.items[1:]
    frames = []
    for address in addresses:
        module, _, offset = address.rpartition("+")
        try:
            frames.append((module or "lichii", int(offset, 16), False))
        except ValueError:
            parser.error(f"'{address}' is not a hex address")
    if args.stack:
        text = sys.stdin.read() if args.stack == "-" else Path(args.stack).read_text(errors="replace")
        frames += parse_stack(text)
    if not frames:
        parser.error("no addresses given or found")
    modules = load(args.symbols or fetch(args.items[0], args.platform, args.id), args.id)
    for (module, offset, _), symbols in zip(frames, symbolize(modules, frames)):
        print(f"{module}+{offset:#x}")
        for function, position in symbols or [("??", "not in Lichii's symbols")]:
            print(f"    {function}\n        {position}")


if __name__ == "__main__":
    main()
