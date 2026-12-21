#!/usr/bin/env python3
# SPDX-License-License-Identifier: GPL-3.0-or-later
"""Rehearse a private profile backup and restore on Linux, without starting Lichii."""

import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import tempfile


class Hold(RuntimeError):
    pass


GIB = 1 << 30
RESERVE = 50 * GIB


def require_space(directory, additional):
    if additional < 0 or shutil.disk_usage(directory).free < RESERVE + additional:
        raise Hold("insufficient space for planned allocations and reserve")


def directory(path):
    if not path.is_absolute() or path.resolve(strict=True) != path or not path.is_dir():
        raise Hold("expected a canonical absolute directory")
    return path


def private_directory(path):
    info = directory(path).stat()
    if info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise Hold("expected a private directory owned by the operator")


def mount_id(fd):
    for line in Path(f"/proc/self/fdinfo/{fd}").read_text().splitlines():
        if line.startswith("mnt_id:"):
            return int(line.split()[1])
    raise Hold("cannot verify mount")


def sync_dir(path):
    fd = os.open(path, os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def write_record(path, record):
    with path.open("x") as out:
        json.dump(record, out, sort_keys=True)
        out.flush()
        os.fsync(out.fileno())
    sync_dir(path.parent)


def walk_error(error):
    raise error


def inspect_tree(root, copy_to=None):
    """Inventory every entry, optionally streaming files into a new private tree."""
    directory(root)
    if copy_to is not None:
        private_directory(copy_to.parent)
        if copy_to.is_relative_to(root):
            raise Hold("backup inside source")
        copy_to.mkdir(mode=0o700)

    entries = {}
    mount = None
    for base, dirs, files, fd in os.fwalk(root, onerror=walk_error, follow_symlinks=False):
        relative = Path(base).relative_to(root)
        if mount is None:
            mount = mount_id(fd)
        if mount_id(fd) != mount:
            raise Hold("nested mount in profile")
        if copy_to is not None:
            target = copy_to / relative
            if relative != Path("."):
                target.mkdir(mode=0o700)
        entries[str(relative)] = {"type": "directory"}
        for name in dirs:
            if not stat.S_ISDIR(os.stat(name, dir_fd=fd, follow_symlinks=False).st_mode):
                raise Hold("linked directory in profile")
        for name in files:
            info = os.stat(name, dir_fd=fd, follow_symlinks=False)
            if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                raise Hold("linked or special file in profile")
            flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK
            with os.fdopen(os.open(name, flags, dir_fd=fd), "rb") as source:
                if (not os.path.samestat(info, os.fstat(source.fileno()))
                        or mount_id(source.fileno()) != mount):
                    raise Hold("file identity changed or file mounted over profile")
                if copy_to is None:
                    digest = hashlib.file_digest(source, "sha256")
                else:
                    require_space(target, info.st_size)
                    digest = hashlib.sha256()
                    with (target / name).open("xb") as out:
                        while block := source.read(1 << 20):
                            out.write(block)
                            digest.update(block)
                        out.flush()
                        os.fsync(out.fileno())
                if os.fstat(source.fileno()).st_ctime_ns != info.st_ctime_ns:
                    raise Hold("file changed during read")
            entries[str(relative / name)] = {
                "type": "file", "size": info.st_size, "sha256": digest.hexdigest(),
            }
    if "." not in entries:
        raise Hold("missing profile root")
    if copy_to is not None:
        for name, entry in reversed(entries.items()):
            if entry["type"] == "directory":
                sync_dir(copy_to / name)
        sync_dir(copy_to.parent)
    return entries


def verify(roots, backup):
    private_directory(backup)
    record = json.loads((backup / "manifest.json").read_bytes())
    if [str(r) for r in roots] != record["roots"] or len(roots) != len(record["trees"]):
        raise Hold("protected roots changed")
    for index, (root, expected) in enumerate(zip(roots, record["trees"], strict=True)):
        if inspect_tree(root) != expected:
            raise Hold("protected profile changed; never restore automatically")
        if inspect_tree(backup / str(index)) != expected:
            raise Hold("backup no longer matches manifest")


def back_up(roots, backup, other_allocations):
    private_directory(backup.parent)
    if not roots or other_allocations < 0 or any(backup.is_relative_to(directory(root)) for root in roots):
        raise Hold("missing or overlapping protected roots")
    if any(a.is_relative_to(b) for i, a in enumerate(roots) for j, b in enumerate(roots) if i != j):
        raise Hold("duplicate or nested protected roots")
    trees = [inspect_tree(root) for root in roots]
    size = sum(e.get("size", 0) for tree in trees for e in tree.values())
    require_space(backup.parent, size + other_allocations)
    backup.mkdir(mode=0o700)
    for index, root in enumerate(roots):
        if inspect_tree(root, backup / str(index)) != trees[index]:
            raise Hold("protected profile changed during backup")
    write_record(backup / "manifest.json", {"roots": list(map(str, roots)), "trees": trees})
    verify(roots, backup)
    require_space(backup, other_allocations)


@contextmanager
def protected_run(workspace, roots):
    private_directory(workspace)
    backup = workspace / "backup"
    pending = workspace / "pending"
    lock = os.open(workspace, os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        verify(roots, backup)
        if pending.exists():
            raise Hold("previous run incomplete; review before a clean restart")
        write_record(pending, {"pid": os.getpid()})
        try:
            yield
        finally:
            verify(roots, backup)
        pending.unlink()
        sync_dir(workspace)
    finally:
        os.close(lock)


def rehearse(workspace):
    private_directory(workspace)
    require_space(workspace, 1 << 20)
    with tempfile.TemporaryDirectory(dir=workspace) as tmp:
        base = Path(tmp)
        source = base / "dummy"
        (source / "nand").mkdir(parents=True)
        (source / "nand/save").write_bytes(b"synthetic save")
        (source / "empty").mkdir()
        (source / "qt-config.ini").write_bytes(b"[UI]\nfirstStart=false\n")
        back_up([source], base / "backup", 1 << 19)
        with protected_run(base, [source]):
            restored = base / "restored"
            inspect_tree(base / "backup/0", restored)
            if inspect_tree(source) != inspect_tree(restored):
                raise Hold("restore mismatch")
            (restored / "nand/save").write_bytes(b"synthetic loss")
            if inspect_tree(source) == inspect_tree(restored):
                raise Hold("comparator missed the negative fixture")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workspace", type=Path, help="absolute, local, mode 0700 directory")
    args = parser.parse_args()
    rehearse(args.workspace)
    print("Dummy restore verified; detected changed bytes. No live profile checked.")
