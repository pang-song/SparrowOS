#!/usr/bin/env python3
"""Survey PT_LOAD alignment of ELF files in a directory.

Usage:
    ./elf_ptload_survey.py [/bin] [--page 4096]

Dedupes symlinks by (st_dev, st_ino). Only ELF32/ELF64 little-endian.
No external dependencies.
"""
import argparse
import collections
import os
import struct

PT_LOAD = 1
PT_INTERP = 3


def parse_elf(path, page):
    with open(path, "rb") as f:
        hdr = f.read(64)
        if len(hdr) < 52 or hdr[:4] != b"\x7fELF":
            return None
        cls, data = hdr[4], hdr[5]
        if data != 1:  # big-endian: skip
            return None
        if cls == 2:
            fmt, phfmt, ehsize = "<HHIQQQIHHHHHH", "<IIQQQQQQ", 64
        elif cls == 1:
            fmt, phfmt, ehsize = "<HHIIIIIHHHHHH", "<IIIIIIII", 52
        else:
            return None
        if len(hdr) < ehsize:
            return None
        vals = struct.unpack_from(fmt, hdr, 16)
        (e_type, _e_machine, _e_version, _e_entry, e_phoff, _e_shoff,
         _e_flags, _e_ehsize, e_phentsize, e_phnum, _e_shentsize,
         _e_shnum, _e_shstrndx) = vals
        phsize = struct.calcsize(phfmt)
        if e_phnum == 0 or e_phentsize != phsize:
            return None
        f.seek(e_phoff)
        ph = f.read(e_phnum * e_phentsize)
        if len(ph) != e_phnum * e_phentsize:
            return None
        loads, interp = [], False
        for i in range(e_phnum):
            if cls == 2:
                p_type, p_flags, p_off, p_vaddr, _p_paddr, p_fs, p_ms, p_align = \
                    struct.unpack_from(phfmt, ph, i * phsize)
            else:
                p_type, p_off, p_vaddr, _p_paddr, p_fs, p_ms, p_flags, p_align = \
                    struct.unpack_from(phfmt, ph, i * phsize)
            if p_type == PT_LOAD:
                loads.append(dict(off=p_off, v=p_vaddr, fs=p_fs, ms=p_ms,
                                  align=p_align, flags=p_flags))
            elif p_type == PT_INTERP:
                interp = True
        return dict(cls=cls, type=e_type, loads=loads, interp=interp)


def aligned(seg, page):
    return seg["v"] % page == 0 and seg["off"] % page == 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("root", nargs="?", default="/bin")
    ap.add_argument("--page", type=int, default=4096)
    args = ap.parse_args()
    page = args.page

    files, seen = [], set()
    for entry in os.scandir(args.root):
        try:
            st = os.stat(entry.path)
        except OSError:
            continue
        if not os.path.isfile(entry.path):
            continue
        key = (st.st_dev, st.st_ino)
        if key in seen:
            continue
        seen.add(key)
        elf = parse_elf(entry.path, page)
        if elf:
            files.append((entry.name, elf))

    n = len(files)
    if not n:
        print("no ELF files found")
        return

    def pct(c):
        return f"{c:5d}/{n} = {c / n * 100:6.2f}%"

    all_v = sum(1 for _, e in files if all(s["v"] % page == 0 for s in e["loads"]))
    all_off = sum(1 for _, e in files if all(s["off"] % page == 0 for s in e["loads"]))
    all_fs = sum(1 for _, e in files if all(s["fs"] % page == 0 for s in e["loads"]))
    all_ms = sum(1 for _, e in files if all(s["ms"] % page == 0 for s in e["loads"]))
    all_align = sum(1 for _, e in files
                    if all(s["align"] >= page and (s["align"] & (s["align"] - 1)) == 0
                           for s in e["loads"]))
    strict = sum(1 for _, e in files
                 if all(s["v"] % page == 0 and s["off"] % page == 0
                        and s["fs"] % page == 0 and s["ms"] % page == 0
                        for s in e["loads"]))
    except_last = sum(1 for _, e in files
                      if all(aligned(s, page) for s in e["loads"][:-1]))
    first_ok = sum(1 for _, e in files if aligned(e["loads"][0], page))

    print(f"root={args.root} page={page} unique ELF={n}")
    print(f"  ELF64={sum(1 for _, e in files if e['cls'] == 2)} "
          f"ELF32={sum(1 for _, e in files if e['cls'] == 1)} "
          f"static={sum(1 for _, e in files if not e['interp'])}")
    print()
    print(f"  {'p_vaddr % page == 0 (all)':34s} {pct(all_v)}")
    print(f"  {'p_offset % page == 0 (all)':34s} {pct(all_off)}")
    print(f"  {'p_filesz % page == 0 (all)':34s} {pct(all_fs)}")
    print(f"  {'p_memsz % page == 0 (all)':34s} {pct(all_ms)}")
    print(f"  {'p_align >= page, pow2 (all)':34s} {pct(all_align)}")
    print(f"  {'all four aligned':34s} {pct(strict)}")
    print(f"  {'all v/off aligned except last':34s} {pct(except_last)}")
    print(f"  {'first PT_LOAD v/off aligned':34s} {pct(first_ok)}")

    dist = collections.Counter(
        sum(1 for s in e["loads"] if not aligned(s, page)) for _, e in files)
    print("\n  non-aligned LOAD count per file:",
          ", ".join(f"{k}:{v}" for k, v in sorted(dist.items())))

    strict_names = [nm for nm, e in files
                    if all(s["v"] % page == 0 and s["off"] % page == 0
                           and s["fs"] % page == 0 and s["ms"] % page == 0
                           for s in e["loads"])]
    print("\n  strict files:", strict_names[:50] if strict_names else "(none)")


if __name__ == "__main__":
    main()
