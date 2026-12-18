#!/usr/bin/env python3
"""Independent validator and test suite for initramfs-builder-v2.

Re-implements the v2 image layout/checksum/tree checks from
Docs/fs/initramfs_format/format_v2_draft.md without sharing code with the C++
builder.
"""

import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

MAGIC = 0x34A6346ADB9E0FE2
HEADER_BYTES = 128
INODE_BYTES = 48
DENTRY_BYTES = 16
S_IFMT = 0o170000
S_IFDIR = 0o40000
S_IFREG = 0o100000
PERM_MASK = 0o7777
FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x00000100000001B3

HEADER_FMT = "<16Q"
INODE_FMT = "<IIIIQQQQ"
DENTRY_FMT = "<QQ"


class ValidationError(Exception):
    pass


def fnv1a64(data: bytes) -> int:
    h = FNV_OFFSET
    for b in data:
        h ^= b
        h = (h * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def align_up(v: int, a: int = 8) -> int:
    return v if v % a == 0 else v + (a - v % a)


def check(cond, msg):
    if not cond:
        raise ValidationError(msg)


def parse_image(data: bytes):
    check(len(data) >= HEADER_BYTES, "image shorter than header")
    fields = struct.unpack_from(HEADER_FMT, data, 0)
    names = [
        "magic", "version", "flags", "header_bytes", "image_size",
        "checksum", "inode_count", "inode_table_off", "inode_table_size",
        "dentry_count", "dentry_table_off", "dentry_table_size",
        "name_seg_off", "name_seg_size", "data_seg_off", "data_seg_size",
    ]
    hdr = dict(zip(names, fields))

    check(hdr["magic"] == MAGIC, "bad magic")
    check(hdr["version"] == 1, "bad version")
    check(hdr["flags"] == 0, "bad flags")
    check(hdr["header_bytes"] == HEADER_BYTES, "bad header_bytes")
    check(hdr["image_size"] == len(data), "image_size mismatch")

    # Full-image checksum with the checksum field logically zeroed.
    buf = bytearray(data)
    buf[0x28:0x30] = b"\x00" * 8
    check(fnv1a64(bytes(buf)) == hdr["checksum"], "checksum mismatch")

    check(hdr["inode_count"] >= 1, "inode_count < 1")
    check(hdr["inode_table_size"] == hdr["inode_count"] * INODE_BYTES,
          "inode_table_size mismatch")
    check(hdr["dentry_table_size"] == hdr["dentry_count"] * DENTRY_BYTES,
          "dentry_table_size mismatch")

    segs = [
        ("inode", hdr["inode_table_off"], hdr["inode_table_size"]),
        ("dentry", hdr["dentry_table_off"], hdr["dentry_table_size"]),
        ("name", hdr["name_seg_off"], hdr["name_seg_size"]),
        ("data", hdr["data_seg_off"], hdr["data_seg_size"]),
    ]
    for name, off, size in segs:
        check(off >= HEADER_BYTES, f"{name} starts inside header")
        check(off + size <= hdr["image_size"], f"{name} exceeds image")
    for i in range(len(segs)):
        for j in range(i + 1, len(segs)):
            an, ao, asz = segs[i]
            bn, bo, bsz = segs[j]
            if asz == 0 or bsz == 0:
                continue
            check(ao + asz <= bo or bo + bsz <= ao,
                  f"{an} and {bn} segments overlap")

    inodes = []
    for i in range(hdr["inode_count"]):
        off = hdr["inode_table_off"] + i * INODE_BYTES
        mode, uid, gid, reserved, size, data_off, child_first, child_count = \
            struct.unpack_from(INODE_FMT, data, off)
        check(mode & ~(S_IFMT | PERM_MASK) == 0, f"inode {i} undefined mode bits")
        check(reserved == 0, f"inode {i} reserved != 0")
        ftype = mode & S_IFMT
        check(ftype in (S_IFDIR, S_IFREG), f"inode {i} bad type")
        if ftype == S_IFDIR:
            check(size == 0 and data_off == 0, f"dir inode {i} has size/data")
            check(child_first + child_count <= hdr["dentry_count"],
                  f"dir inode {i} child range out of bounds")
        else:
            check(child_first == 0 and child_count == 0,
                  f"file inode {i} has children")
            check(data_off >= hdr["data_seg_off"],
                  f"file inode {i} data_off before data segment")
            check(data_off + size <= hdr["data_seg_off"] + hdr["data_seg_size"],
                  f"file inode {i} data range out of bounds")
        inodes.append({
            "index": i, "mode": mode, "uid": uid, "gid": gid,
            "size": size, "data_off": data_off,
            "child_first": child_first, "child_count": child_count,
            "type": ftype,
        })
    check(inodes[0]["type"] == S_IFDIR, "root inode 0 is not a directory")

    dentries = []
    for i in range(hdr["dentry_count"]):
        off = hdr["dentry_table_off"] + i * DENTRY_BYTES
        name_off, inode_index = struct.unpack_from(DENTRY_FMT, data, off)
        check(inode_index < hdr["inode_count"], f"dentry {i} bad inode_index")
        check(name_off >= hdr["name_seg_off"], f"dentry {i} name_off before segment")
        check(name_off < hdr["name_seg_off"] + hdr["name_seg_size"],
              f"dentry {i} name_off out of range")
        end = hdr["name_seg_off"] + hdr["name_seg_size"]
        nul = data.find(b"\x00", name_off, end)
        check(nul != -1, f"dentry {i} name missing NUL in name segment")
        raw_name = data[name_off:nul]
        check(0 < len(raw_name) <= 255, f"dentry {i} bad name length")
        check(raw_name not in (b".", b".."), f"dentry {i} dot name")
        check(b"/" not in raw_name, f"dentry {i} name contains slash")
        dentries.append({
            "index": i, "name_off": name_off, "inode_index": inode_index,
            "name": raw_name,
        })

    # Directory child intervals must partition the whole dentry table.
    intervals = []
    for ino in inodes:
        if ino["type"] == S_IFDIR and ino["child_count"] > 0:
            intervals.append((ino["child_first"],
                              ino["child_first"] + ino["child_count"],
                              ino["index"]))
    intervals.sort()
    cur = 0
    for start, end, idx in intervals:
        check(start == cur, f"dentry ranges not contiguous at inode {idx}")
        cur = end
    check(cur == hdr["dentry_count"], "dentry ranges do not cover table")

    # Per-directory duplicate names.
    for ino in inodes:
        if ino["type"] != S_IFDIR:
            continue
        seen = set()
        for k in range(ino["child_count"]):
            d = dentries[ino["child_first"] + k]
            check(d["name"] not in seen, f"duplicate name in dir {ino['index']}")
            seen.add(d["name"])

    # Tree reachability / indegree checks, plus path metadata map.
    indegree = [0] * hdr["inode_count"]
    for d in dentries:
        indegree[d["inode_index"]] += 1
    check(indegree[0] == 0, "root has an incoming dentry")
    for i in range(1, hdr["inode_count"]):
        check(indegree[i] == 1, f"inode {i} indegree != 1")

    visited = set()
    path_map = {}

    def walk(ino_idx: int, prefix: str):
        check(ino_idx not in visited, "cycle in directory tree")
        visited.add(ino_idx)
        ino = inodes[ino_idx]
        path_map[prefix or "/"] = {
            "inode": ino, "dentry": None,
            "data": (data[ino["data_off"]:ino["data_off"] + ino["size"]]
                     if ino["type"] == S_IFREG else None),
        }
        if ino["type"] == S_IFDIR:
            for k in range(ino["child_count"]):
                d = dentries[ino["child_first"] + k]
                name = d["name"].decode("utf-8")
                child_path = prefix + "/" + name
                path_map[child_path] = {
                    "inode": inodes[d["inode_index"]],
                    "dentry": d,
                    "data": (data[
                        inodes[d["inode_index"]]["data_off"]:
                        inodes[d["inode_index"]]["data_off"] +
                        inodes[d["inode_index"]]["size"]]
                        if inodes[d["inode_index"]]["type"] == S_IFREG else None),
                }
                walk(d["inode_index"], child_path)

    walk(0, "")
    check(len(visited) == hdr["inode_count"], "unreachable inode(s)")

    return {
        "header": hdr,
        "inodes": inodes,
        "dentries": dentries,
        "paths": path_map,
        "raw": data,
    }


def run_builder(builder, config_path, root, out):
    return subprocess.run(
        [str(builder), "--config", str(config_path),
         "--root", str(root), "--out", str(out)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )


def write_config(path: Path, cfg):
    if isinstance(cfg, str):
        path.write_text(cfg)
    else:
        path.write_text(json.dumps(cfg))


def assert_fails(builder, tmp: Path, name: str, cfg, root: Path):
    cfg_path = tmp / f"bad_{name}.json"
    out = tmp / f"bad_{name}.img"
    if out.exists():
        out.unlink()
    write_config(cfg_path, cfg)
    res = run_builder(builder, cfg_path, root, out)
    check(res.returncode != 0,
          f"negative case '{name}' unexpectedly succeeded")
    check(not out.exists(),
          f"negative case '{name}' left output file behind")
    leftovers = [p.name for p in tmp.iterdir()
                 if p.name.startswith(out.name + ".tmp.")]
    check(not leftovers,
          f"negative case '{name}' left temp files: {leftovers}")
    return res


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <path-to-initramfs-builder-v2>")
        return 2
    builder = Path(sys.argv[1]).resolve()
    check(builder.is_file(), f"builder not found: {builder}")

    with tempfile.TemporaryDirectory(prefix="initramfs_v2_test_") as td:
        tmp = Path(td).resolve()
        root = tmp / "root"
        (root / "src").mkdir(parents=True)

        files = {
            "kernel.elf": b"KERNEL-CONTENT\x00\xff\x10",
            "uhello": b"#!/bin/sh\necho hi\n",
            "smoke.txt": b"smoke\n",
            "root_only.txt": b"root\n",
            "c.txt": b"c",
            "d.txt": b"d",
            "empty.txt": b"",
            "custom.bin": b"\x00\x01\xfe\xff",
            "zero.txt": b"zero",
        }
        for name, content in files.items():
            (root / "src" / name).write_bytes(content)

        cfg = {
            "files": [
                {"dest_path": "/kernel.elf",
                 "src": "${PROJECT_ROOT}/src/kernel.elf"},
                {"dest_path": "/tests/uhello",
                 "src": "${PROJECT_ROOT}/src/uhello",
                 "permission": "755"},
                {"dest_path": "/scripts/smoke.txt",
                 "src": "${PROJECT_ROOT}/src/smoke.txt"},
                {"dest_path": "/scripts/root_only.txt",
                 "src": "${PROJECT_ROOT}/src/root_only.txt",
                 "permission": "0600", "uid": 0, "gid": 0},
                {"dest_path": "/a/b/c.txt",
                 "src": f"{root}/src/c.txt"},
                {"dest_path": "/a/d.txt",
                 "src": "${PROJECT_ROOT}/src/d.txt"},
                {"dest_path": "/empty.txt",
                 "src": "${PROJECT_ROOT}/src/empty.txt"},
                {"dest_path": "/custom.bin",
                 "src": "${PROJECT_ROOT}/src/custom.bin",
                 "permission": "4755",
                 "uid": 4000000000, "gid": 4294967295},
                {"dest_path": "/zero.txt",
                 "src": "${PROJECT_ROOT}/src/zero.txt",
                 "permission": "000"},
            ]
        }
        cfg_path = tmp / "config.json"
        write_config(cfg_path, cfg)
        out1 = tmp / "out1.img"
        out2 = tmp / "out2.img"

        res1 = run_builder(builder, cfg_path, root, out1)
        check(res1.returncode == 0,
              f"builder failed: {res1.stdout}\n{res1.stderr}")
        res2 = run_builder(builder, cfg_path, root, out2)
        check(res2.returncode == 0, f"second build failed: {res2.stderr}")
        data = out1.read_bytes()
        check(data == out2.read_bytes(), "build is not deterministic")

        img = parse_image(data)
        hdr = img["header"]
        inodes = img["inodes"]
        dentries = img["dentries"]
        paths = img["paths"]

        # --- Canonical layout and segment sizes ---
        # 9 file entries + 4 synthesized dirs (tests, scripts, a, b) + root.
        check(len(inodes) == 14, f"expected 14 inodes, got {len(inodes)}")
        check(len(dentries) == 13, f"expected 13 dentries, got {len(dentries)}")

        exp_inode_off = 128
        exp_inode_size = 14 * 48
        exp_dentry_off = align_up(exp_inode_off + exp_inode_size)
        exp_dentry_size = 13 * 16
        exp_name_off = align_up(exp_dentry_off + exp_dentry_size)
        names_expected = [
            b"kernel.elf", b"tests", b"scripts", b"a", b"empty.txt",
            b"custom.bin", b"zero.txt", b"uhello", b"smoke.txt",
            b"root_only.txt", b"b", b"d.txt", b"c.txt",
        ]
        exp_name_size = sum(len(n) + 1 for n in names_expected)
        exp_data_off = align_up(exp_name_off + exp_name_size)
        data_expected = (
            files["kernel.elf"] + files["uhello"] + files["smoke.txt"] +
            files["root_only.txt"] + files["c.txt"] + files["d.txt"] +
            files["empty.txt"] + files["custom.bin"] + files["zero.txt"]
        )
        check(hdr["inode_table_off"] == exp_inode_off, "inode_table_off")
        check(hdr["inode_table_size"] == exp_inode_size, "inode_table_size")
        check(hdr["dentry_table_off"] == exp_dentry_off, "dentry_table_off")
        check(hdr["dentry_table_size"] == exp_dentry_size, "dentry_table_size")
        check(hdr["name_seg_off"] == exp_name_off, "name_seg_off")
        check(hdr["name_seg_size"] == exp_name_size, "name_seg_size")
        check(hdr["data_seg_off"] == exp_data_off, "data_seg_off")
        check(hdr["data_seg_size"] == len(data_expected), "data_seg_size")
        check(hdr["image_size"] == exp_data_off + len(data_expected),
              "image_size")
        check(data[exp_data_off:] == data_expected, "data segment bytes")

        # Padding bytes must be zero.
        def check_zero(a, b, what):
            check(all(x == 0 for x in data[a:b]), f"non-zero padding: {what}")

        check_zero(exp_inode_off + exp_inode_size, exp_dentry_off,
                   "inode->dentry")
        check_zero(exp_dentry_off + exp_dentry_size, exp_name_off,
                   "dentry->name")
        check_zero(exp_name_off + exp_name_size, exp_data_off, "name->data")

        # --- Deterministic inode allocation order ---
        expected_modes_full = [
            S_IFDIR | 0o755, S_IFREG | 0o644, S_IFDIR | 0o755,
            S_IFREG | 0o755, S_IFDIR | 0o755, S_IFREG | 0o644,
            S_IFREG | 0o600, S_IFDIR | 0o755, S_IFDIR | 0o755,
            S_IFREG | 0o644, S_IFREG | 0o644, S_IFREG | 0o644,
            S_IFREG | 0o4755, S_IFREG | 0o000,
        ]
        for i, mode in enumerate(expected_modes_full):
            check(inodes[i]["mode"] == mode,
                  f"inode {i} mode {oct(inodes[i]['mode'])} != {oct(mode)}")
            if inodes[i]["type"] == S_IFDIR:
                check(inodes[i]["uid"] == 0 and inodes[i]["gid"] == 0,
                      f"dir inode {i} not 0:0")

        # Default file metadata and explicit metadata.
        check(inodes[1]["uid"] == 0 and inodes[1]["gid"] == 0, "default uid/gid")
        check(inodes[12]["uid"] == 4000000000, "custom uid")
        check(inodes[12]["gid"] == 4294967295, "custom gid")
        for idx in (1, 3, 5, 6, 9, 10, 11, 12, 13):
            check(inodes[idx]["uid"] in (0, 4000000000), "unexpected uid")
            check(inodes[idx]["gid"] in (0, 4294967295), "unexpected gid")

        # --- Dentry grouping, creation order and absolute name offsets ---
        expected_dentry_names = [
            b"kernel.elf", b"tests", b"scripts", b"a", b"empty.txt",
            b"custom.bin", b"zero.txt", b"uhello", b"smoke.txt",
            b"root_only.txt", b"b", b"d.txt", b"c.txt",
        ]
        check([d["name"] for d in dentries] == expected_dentry_names,
              "dentry ordering mismatch")
        check([inodes[i]["child_first"] for i in range(len(inodes))
               if inodes[i]["type"] == S_IFDIR] == [0, 7, 8, 10, 12],
              "child_first ordering mismatch")
        name_cursor = exp_name_off
        for d, exp_name in zip(dentries, expected_dentry_names):
            check(d["name_off"] == name_cursor, "name_off not absolute/canonical")
            name_cursor += len(exp_name) + 1
        check(name_cursor == exp_name_off + exp_name_size, "name cursor mismatch")
        for ino in inodes:
            if ino["type"] == S_IFREG:
                check(ino["data_off"] >= exp_data_off,
                      "file data_off is not absolute from image base")

        # --- Tree traversal via parsed paths ---
        check(paths["/"]["inode"]["index"] == 0, "root path")
        check(paths["/kernel.elf"]["data"] == files["kernel.elf"], "kernel data")
        check(paths["/tests/uhello"]["data"] == files["uhello"], "uhello data")
        check(paths["/tests/uhello"]["inode"]["mode"] == S_IFREG | 0o755,
              "uhello mode")
        check(paths["/scripts/root_only.txt"]["data"] == files["root_only.txt"],
              "root_only data")
        check(paths["/scripts/root_only.txt"]["inode"]["mode"] ==
              S_IFREG | 0o600, "root_only mode")
        check(paths["/a/b/c.txt"]["data"] == b"c", "nested c")
        check(paths["/a/d.txt"]["data"] == b"d", "nested d")
        check(paths["/a"]["inode"]["mode"] == S_IFDIR | 0o755, "/a dir")
        check(paths["/a/b"]["inode"]["mode"] == S_IFDIR | 0o755, "/a/b dir")
        check(paths["/empty.txt"]["data"] == b"", "empty file")
        check(paths["/empty.txt"]["inode"]["size"] == 0, "empty file size")
        check(paths["/custom.bin"]["data"] == files["custom.bin"], "custom data")
        check(paths["/custom.bin"]["inode"]["uid"] == 4000000000, "path uid")
        check(paths["/zero.txt"]["inode"]["mode"] == S_IFREG | 0o000,
              "zero mode")

        # --- Empty files array -> root-only image ---
        empty_cfg = tmp / "empty.json"
        write_config(empty_cfg, {"files": []})
        empty_out = tmp / "empty.img"
        res = run_builder(builder, empty_cfg, root, empty_out)
        check(res.returncode == 0, f"empty files build failed: {res.stderr}")
        empty_img = parse_image(empty_out.read_bytes())
        ehdr = empty_img["header"]
        check(ehdr["inode_count"] == 1, "empty image inode_count")
        check(ehdr["dentry_count"] == 0, "empty image dentry_count")
        check(ehdr["name_seg_size"] == 0, "empty image name size")
        check(ehdr["data_seg_size"] == 0, "empty image data size")
        check(ehdr["inode_table_off"] == 128, "empty inode off")
        check(ehdr["dentry_table_off"] == 128 + 48, "empty dentry off")
        check(ehdr["name_seg_off"] == 128 + 48, "empty name off")
        check(ehdr["data_seg_off"] == 128 + 48, "empty data off")
        check(ehdr["image_size"] == 128 + 48, "empty image size")
        eroot = empty_img["inodes"][0]
        check(eroot["type"] == S_IFDIR, "empty root type")
        check(eroot["mode"] == S_IFDIR | 0o755, "empty root mode")
        check(eroot["uid"] == 0 and eroot["gid"] == 0, "empty root ids")
        check(eroot["child_count"] == 0, "empty root child_count")

        # --- dirs[] recursively imports a directory tree ---
        tree = root / "tree"
        (tree / "sub" / "empty_dir").mkdir(parents=True)
        (tree / "empty_top").mkdir(parents=True)
        (tree / "only_empty" / "nested").mkdir(parents=True)
        (tree / "a.txt").write_bytes(b"tree-a")
        (tree / "sub" / "b.txt").write_bytes(b"tree-b")
        (tree / "z.txt").write_bytes(b"tree-z")

        root_tree = root / "roottree"
        root_tree.mkdir(parents=True)
        (root_tree / "root_import.txt").write_bytes(b"root-import")

        dir_cfg = {
            "dirs": [
                {
                    "dest_path": "/imported",
                    "src": "${PROJECT_ROOT}/tree",
                    "permission": "0750",
                    "uid": 12,
                    "gid": 34,
                },
                {
                    "dest_path": "/",
                    "src": "${PROJECT_ROOT}/roottree",
                    "permission": "0755",
                },
            ],
        }
        dir_cfg_path = tmp / "dirs.json"
        write_config(dir_cfg_path, dir_cfg)
        dir_out = tmp / "dirs.img"
        res = run_builder(builder, dir_cfg_path, root, dir_out)
        check(res.returncode == 0,
              f"dirs build failed: {res.stdout}\n{res.stderr}")
        dir_bytes = dir_out.read_bytes()
        dir_out2 = tmp / "dirs2.img"
        res = run_builder(builder, dir_cfg_path, root, dir_out2)
        check(res.returncode == 0, f"dirs second build failed: {res.stderr}")
        check(dir_bytes == dir_out2.read_bytes(), "dirs build nondeterministic")
        dimg = parse_image(dir_bytes)
        dinodes = dimg["inodes"]
        dpaths = dimg["paths"]

        # root, imported, a.txt, sub, b.txt, z.txt, root_import.txt
        check(len(dinodes) == 7, f"dirs expected 7 inodes, got {len(dinodes)}")
        check(dpaths["/imported"]["inode"]["type"] == S_IFDIR, "imported dir")
        check(dpaths["/imported"]["inode"]["mode"] == S_IFDIR | 0o750,
              "imported dir mode")
        check(dpaths["/imported"]["inode"]["uid"] == 12, "imported dir uid")
        check(dpaths["/imported"]["inode"]["gid"] == 34, "imported dir gid")
        check(dpaths["/imported/a.txt"]["data"] == b"tree-a", "a data")
        check(dpaths["/imported/a.txt"]["inode"]["mode"] == S_IFREG | 0o750,
              "a mode")
        check(dpaths["/imported/a.txt"]["inode"]["uid"] == 12, "a uid")
        check(dpaths["/imported/a.txt"]["inode"]["gid"] == 34, "a gid")
        check(dpaths["/imported/sub"]["inode"]["mode"] == S_IFDIR | 0o750,
              "sub dir mode")
        check(dpaths["/imported/sub"]["inode"]["uid"] == 12, "sub dir uid")
        check(dpaths["/imported/sub/b.txt"]["data"] == b"tree-b", "b data")
        check(dpaths["/imported/z.txt"]["data"] == b"tree-z", "z data")
        check("/imported/empty_top" not in dpaths, "empty_top not skipped")
        check("/imported/sub/empty_dir" not in dpaths,
              "nested empty dir not skipped")
        check("/imported/only_empty" not in dpaths,
              "only-empty subtree not skipped")
        # Deterministic pre-order: sorted names, dirs before their children.
        check([i["mode"] for i in dinodes[:6]] == [
            S_IFDIR | 0o755, S_IFDIR | 0o750, S_IFREG | 0o750,
            S_IFDIR | 0o750, S_IFREG | 0o750, S_IFREG | 0o750,
        ], "dirs inode order mismatch")
        check(dpaths["/root_import.txt"]["data"] == b"root-import",
              "root import data")
        check(dpaths["/root_import.txt"]["inode"]["mode"] ==
              S_IFREG | 0o755, "root import file mode")
        check(dpaths["/"]["inode"]["mode"] == S_IFDIR | 0o755,
              "root metadata unchanged")

        # --- Checksum: tamper any single byte must fail validation ---
        small_bytes = empty_out.read_bytes()  # header + one inode, compact
        check(fnv1a64(bytes([0])) == (FNV_OFFSET ^ 0) * FNV_PRIME &
              0xFFFFFFFFFFFFFFFF, "fnv sanity")
        for i in range(len(small_bytes)):
            tampered = bytearray(small_bytes)
            tampered[i] ^= 0x01
            try:
                parse_image(bytes(tampered))
            except ValidationError:
                pass
            else:
                raise AssertionError(f"tamper at byte {i} was not rejected")

        # Also tamper a data byte in the full image.
        tampered_full = bytearray(data)
        tampered_full[exp_data_off] ^= 0xFF
        try:
            parse_image(bytes(tampered_full))
        except ValidationError:
            pass
        else:
            raise AssertionError("tampered data byte was not rejected")

        # --- Negative configuration cases ---
        good_src = "${PROJECT_ROOT}/src/smoke.txt"
        empty_src_dir = root / "empty_src_dir"
        empty_src_dir.mkdir()
        only_empty_dir = root / "only_empty_dir"
        (only_empty_dir / "inner_empty").mkdir(parents=True)
        symlink_file_tree = root / "symlink_file_tree"
        symlink_file_tree.mkdir()
        (symlink_file_tree / "link.txt").symlink_to(root / "src" / "smoke.txt")
        symlink_dir_tree = root / "symlink_dir_tree"
        symlink_dir_tree.mkdir()
        (symlink_dir_tree / "linkdir").symlink_to(tree)
        symlink_root = root / "symlink_root"
        symlink_root.symlink_to(tree)

        neg_cases = {
            "dup_path": {"files": [
                {"dest_path": "/a.txt", "src": good_src},
                {"dest_path": "/a.txt", "src": good_src},
            ]},
            "file_then_child": {"files": [
                {"dest_path": "/a", "src": good_src},
                {"dest_path": "/a/b", "src": good_src},
            ]},
            "dir_then_file": {"files": [
                {"dest_path": "/a/b", "src": good_src},
                {"dest_path": "/a", "src": good_src},
            ]},
            "unknown_top_key": {"files": [], "extra": 1},
            "unknown_entry_key": {"files": [
                {"dest_path": "/a.txt", "src": good_src, "permision": "0644"},
            ]},
            "unknown_mode_key": {"files": [
                {"dest_path": "/a.txt", "src": good_src, "mode": "0644"},
            ]},
            "missing_files": {},
            "files_not_array": {"files": {}},
            "root_not_object": [],
            "entry_not_object": {"files": [1]},
            "missing_dest_path": {"files": [{"src": good_src}]},
            "missing_src": {"files": [{"dest_path": "/a.txt"}]},
            "dest_not_string": {"files": [{"dest_path": 3, "src": good_src}]},
            "src_not_string": {"files": [{"dest_path": "/a", "src": 3}]},
            "perm_number": {"files": [
                {"dest_path": "/a", "src": good_src, "permission": 755},
            ]},
            "perm_nonoctal": {"files": [
                {"dest_path": "/a", "src": good_src, "permission": "0648"},
            ]},
            "perm_too_long": {"files": [
                {"dest_path": "/a", "src": good_src, "permission": "0100755"},
            ]},
            "perm_five_digits": {"files": [
                {"dest_path": "/a", "src": good_src, "permission": "07555"},
            ]},
            "perm_too_short": {"files": [
                {"dest_path": "/a", "src": good_src, "permission": "77"},
            ]},
            "perm_empty": {"files": [
                {"dest_path": "/a", "src": good_src, "permission": ""},
            ]},
            "perm_minus": {"files": [
                {"dest_path": "/a", "src": good_src, "permission": "-644"},
            ]},
            "uid_negative": {"files": [
                {"dest_path": "/a", "src": good_src, "uid": -1},
            ]},
            "uid_overflow": {"files": [
                {"dest_path": "/a", "src": good_src, "uid": 4294967296},
            ]},
            "gid_negative": {"files": [
                {"dest_path": "/a", "src": good_src, "gid": -1},
            ]},
            "gid_overflow": {"files": [
                {"dest_path": "/a", "src": good_src, "gid": 4294967296},
            ]},
            "uid_string": {"files": [
                {"dest_path": "/a", "src": good_src, "uid": "0"},
            ]},
            "uid_float": {"files": [
                {"dest_path": "/a", "src": good_src, "uid": 1.5},
            ]},
            "gid_bool": {"files": [
                {"dest_path": "/a", "src": good_src, "gid": True},
            ]},
            "dest_root": {"files": [{"dest_path": "/", "src": good_src}]},
            "dest_empty": {"files": [{"dest_path": "", "src": good_src}]},
            "dest_relative": {"files": [{"dest_path": "a.txt", "src": good_src}]},
            "dest_trailing_slash": {"files": [
                {"dest_path": "/a/", "src": good_src},
            ]},
            "dest_double_slash": {"files": [
                {"dest_path": "//a", "src": good_src},
            ]},
            "dest_inner_double_slash": {"files": [
                {"dest_path": "/a//b", "src": good_src},
            ]},
            "dest_dot": {"files": [
                {"dest_path": "/a/./b", "src": good_src},
            ]},
            "dest_dotdot": {"files": [
                {"dest_path": "/a/../b", "src": good_src},
            ]},
            "dest_dot_segment": {"files": [
                {"dest_path": "/.", "src": good_src},
            ]},
            "dest_seg_too_long": {"files": [
                {"dest_path": "/" + "x" * 256, "src": good_src},
            ]},
            "dest_nul": {"files": [
                {"dest_path": "/a\x00b", "src": good_src},
            ]},
            "src_relative": {"files": [
                {"dest_path": "/a", "src": "root/src/smoke.txt"},
            ]},
            "src_unresolved_var": {"files": [
                {"dest_path": "/a", "src": "${OTHER}/x"},
            ]},
            "src_unclosed_var": {"files": [
                {"dest_path": "/a", "src": "${PROJECT_ROOT/src/smoke.txt"},
            ]},
            "src_missing_file": {"files": [
                {"dest_path": "/a", "src": "${PROJECT_ROOT}/src/nope.txt"},
            ]},
            "src_nul": {"files": [
                {"dest_path": "/a", "src": "${PROJECT_ROOT}/src/smoke.txt\x00x"},
            ]},
            "dirs_not_array": {"files": [], "dirs": {}},
            "dirs_entry_not_object": {"dirs": [1]},
            "dirs_unknown_key": {"dirs": [
                {"dest_path": "/x", "src": "${PROJECT_ROOT}/tree",
                 "exclude": ["a.txt"]},
            ]},
            "dirs_missing_dest_path": {"dirs": [
                {"src": "${PROJECT_ROOT}/tree"},
            ]},
            "dirs_missing_src": {"dirs": [
                {"dest_path": "/x"},
            ]},
            "dirs_src_file": {"dirs": [
                {"dest_path": "/x", "src": good_src},
            ]},
            "dirs_src_missing": {"dirs": [
                {"dest_path": "/x", "src": "${PROJECT_ROOT}/nope_dir"},
            ]},
            "dirs_src_empty": {"dirs": [
                {"dest_path": "/x", "src": "${PROJECT_ROOT}/empty_src_dir"},
            ]},
            "dirs_src_only_empty_subdirs": {"dirs": [
                {"dest_path": "/x", "src": "${PROJECT_ROOT}/only_empty_dir"},
            ]},
            "dirs_src_symlink_root": {"dirs": [
                {"dest_path": "/x", "src": "${PROJECT_ROOT}/symlink_root"},
            ]},
            "dirs_symlink_file": {"dirs": [
                {"dest_path": "/x",
                 "src": "${PROJECT_ROOT}/symlink_file_tree"},
            ]},
            "dirs_symlink_dir": {"dirs": [
                {"dest_path": "/x",
                 "src": "${PROJECT_ROOT}/symlink_dir_tree"},
            ]},
            "files_src_is_dir": {"files": [
                {"dest_path": "/x", "src": "${PROJECT_ROOT}/tree"},
            ]},
            "dirs_conflict_with_file": {
                "files": [
                    {"dest_path": "/x", "src": good_src},
                ],
                "dirs": [
                    {"dest_path": "/x", "src": "${PROJECT_ROOT}/tree"},
                ],
            },
            "dirs_duplicate_file": {
                "files": [
                    {"dest_path": "/x/a.txt", "src": good_src},
                ],
                "dirs": [
                    {"dest_path": "/x", "src": "${PROJECT_ROOT}/tree",
                     "permission": "0755"},
                ],
            },
            "dirs_dir_metadata_conflict": {
                "files": [
                    {"dest_path": "/x/a.txt", "src": good_src},
                ],
                "dirs": [
                    {"dest_path": "/x", "src": "${PROJECT_ROOT}/tree",
                     "permission": "0700"},
                ],
            },
            "dirs_merge_metadata_conflict": {
                "dirs": [
                    {"dest_path": "/m", "src": "${PROJECT_ROOT}/tree",
                     "permission": "0755"},
                    {"dest_path": "/m", "src": "${PROJECT_ROOT}/roottree",
                     "permission": "0750"},
                ],
            },
            "dirs_root_metadata_conflict": {
                "dirs": [
                    {"dest_path": "/", "src": "${PROJECT_ROOT}/roottree",
                     "permission": "0700"},
                ],
            },
            "dirs_dest_trailing_slash": {"dirs": [
                {"dest_path": "/x/", "src": "${PROJECT_ROOT}/tree"},
            ]},
            "dirs_dest_dotdot": {"dirs": [
                {"dest_path": "/x/../y", "src": "${PROJECT_ROOT}/tree"},
            ]},
            "dirs_dest_nul": {"dirs": [
                {"dest_path": "/x\x00y", "src": "${PROJECT_ROOT}/tree"},
            ]},
            "invalid_json": "{ not json",
        }
        for name, bad_cfg in neg_cases.items():
            assert_fails(builder, tmp, name, bad_cfg, root)

        # --- CLI contract checks ---
        cfg_abs = tmp / "config.json"
        out_relative = subprocess.run(
            [str(builder), "--config", str(cfg_abs), "--root", str(root),
             "--out", "relative.img"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        check(out_relative.returncode != 0, "relative --out accepted")
        missing_out = subprocess.run(
            [str(builder), "--config", str(cfg_abs), "--root", str(root)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        check(missing_out.returncode != 0, "missing --out accepted")
        extra_pos = subprocess.run(
            [str(builder), "--config", str(cfg_abs), "--root", str(root),
             "--out", str(tmp / "x.img"), "positional"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        check(extra_pos.returncode != 0, "positional arg accepted")
        help_res = subprocess.run(
            [str(builder), "--help"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        check(help_res.returncode == 0, "--help failed")

        # Non-existent output parent directory should be created.
        nested_out = tmp / "new_parent" / "sub" / "image.img"
        res = run_builder(builder, cfg_abs, root, nested_out)
        check(res.returncode == 0, f"nested parent build failed: {res.stderr}")
        check(nested_out.read_bytes() == data, "nested output mismatch")

    print("ALL TESTS PASSED")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValidationError, AssertionError) as e:
        print(f"TEST FAILED: {e}", file=sys.stderr)
        sys.exit(1)
