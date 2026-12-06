#!/usr/bin/env python3
"""Survey /bin ELF executables for fork/exec/spawn/system dependencies.

Usage:
    ./elf_fork_exec_survey.py [/bin]

No external dependencies. Parses ELF symbol tables directly.

Categories:
  direct    fork/vfork/exec*/forkpty (symbol), or a raw fork/execve syscall pattern
  spawn     posix_spawn / posix_spawnp (the spawn-style API)
  indirect  system / popen / wordexp (libc implements these with fork+exec)
  clone     clone / clone3 symbol (could be threads, not necessarily fork)
  raw       syscall / __syscall symbol (unknown which syscall)

Caveat: symbol presence is an ABI dependency, not proof of runtime use.
"""
import argparse
import collections
import os
import struct

SHT_SYMTAB, SHT_DYNSYM, SHF_EXECINSTR = 2, 11, 0x4

FORK = {"fork", "__libc_fork", "_Fork", "vfork", "__vfork"}
EXEC = {"execve", "execv", "execvp", "execvpe", "execle", "execl", "execlp",
        "fexecve", "execveat", "__execve", "__execv", "__execvp"}
FORKPTY = {"forkpty"}
SPAWN = {"posix_spawn", "posix_spawnp", "__posix_spawn", "__posix_spawnp"}
INDIRECT = {"system", "__libc_system", "popen", "_IO_popen", "pclose",
            "wordexp", "wordfree"}
CLONE = {"clone", "__clone", "clone3", "__clone3"}
RAW = {"syscall", "__syscall"}

# Raw syscall instruction patterns (x86-64): mov eax/rax, nr; syscall
PAT_FORK = [
    b"\xb8\x38\x00\x00\x00\x0f\x05", b"\x48\xc7\xc0\x38\x00\x00\x00\x0f\x05",  # clone
    b"\xb8\x39\x00\x00\x00\x0f\x05", b"\x48\xc7\xc0\x39\x00\x00\x00\x0f\x05",  # fork
    b"\xb8\x3a\x00\x00\x00\x0f\x05", b"\x48\xc7\xc0\x3a\x00\x00\x00\x0f\x05",  # vfork
]
PAT_EXEC = [
    b"\xb8\x3b\x00\x00\x00\x0f\x05", b"\x48\xc7\xc0\x3b\x00\x00\x00\x0f\x05",  # execve
    b"\x48\xb8\x3b\x00\x00\x00\x00\x00\x00\x00\x0f\x05",
]


def parse_elf(path):
    with open(path, "rb") as f:
        h = f.read(64)
        if len(h) < 52 or h[:4] != b"\x7fELF" or h[5] != 1:
            return None
        cls = h[4]
        if cls == 2:
            ehfmt, shfmt, symfmt, ehsize = "<HHIQQQIHHHHHH", "<IIQQQQIIQQ", "<IBBHQQ", 64
        elif cls == 1:
            ehfmt, shfmt, symfmt, ehsize = "<HHIIIIIHHHHHH", "<IIIIIIIIII", "<IIIBBH", 52
        else:
            return None
        if len(h) < ehsize:
            return None
        vals = struct.unpack_from(ehfmt, h, 16)
        (e_type, _mach, _ver, e_entry, e_phoff, e_shoff, _flags, _ehsize,
         e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = vals

        phfmt = "<IIQQQQQQ" if cls == 2 else "<IIIIIIII"
        phsize = struct.calcsize(phfmt)
        interp = False
        if e_phnum and e_phentsize == phsize:
            f.seek(e_phoff)
            ph = f.read(e_phnum * phsize)
            for i in range(e_phnum):
                if len(ph) < (i + 1) * phsize:
                    break
                if cls == 2:
                    p_type = struct.unpack_from(phfmt, ph, i * phsize)[0]
                else:
                    p_type = struct.unpack_from(phfmt, ph, i * phsize)[0]
                if p_type == 3:  # PT_INTERP
                    interp = True

        secs = []
        if e_shoff and e_shnum and e_shentsize == struct.calcsize(shfmt):
            f.seek(e_shoff)
            sh = f.read(e_shnum * e_shentsize)
            for i in range(e_shnum):
                if len(sh) < (i + 1) * e_shentsize:
                    break
                secs.append(struct.unpack_from(shfmt, sh, i * e_shentsize))

        imported, defined, blob = set(), set(), b""
        symsize = struct.calcsize(symfmt)
        for s in secs:
            sh_type, sh_flags, sh_offset, sh_size = s[1], s[2], s[4], s[5]
            if sh_type in (SHT_SYMTAB, SHT_DYNSYM):
                sh_link, sh_entsize = s[6], s[9]
                if sh_link >= len(secs):
                    continue
                str_off, str_size = secs[sh_link][4], secs[sh_link][5]
                f.seek(str_off)
                strtab = f.read(str_size)
                if sh_entsize and sh_entsize != symsize:
                    continue
                f.seek(sh_offset)
                sb = f.read(sh_size)
                for i in range(0, len(sb) - symsize + 1, symsize):
                    if cls == 2:
                        st_name, _info, _other, st_shndx, _val, _sz = \
                            struct.unpack_from(symfmt, sb, i)
                    else:
                        st_name, _val, _sz, _info, _other, st_shndx = \
                            struct.unpack_from(symfmt, sb, i)
                    if st_name >= len(strtab):
                        continue
                    end = strtab.find(b"\0", st_name)
                    if end < 0:
                        end = len(strtab)
                    name = strtab[st_name:end].decode("utf-8", "replace")
                    if not name:
                        continue
                    (imported if st_shndx == 0 else defined).add(name)
            if sh_type == 1 and (sh_flags & SHF_EXECINSTR) and sh_size:
                f.seek(sh_offset)
                blob += f.read(sh_size)

        return dict(e_type=e_type, entry=e_entry, interp=interp,
                    imported=imported, defined=defined, blob=blob)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("root", nargs="?", default="/bin")
    args = ap.parse_args()

    files, seen = [], set()
    scripts, shebangs = 0, collections.Counter()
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
        try:
            with open(entry.path, "rb") as f:
                head = f.read(128)
        except OSError:
            continue
        if head[:2] == b"#!":
            scripts += 1
            line = head.split(b"\n", 1)[0].decode("utf-8", "replace")
            parts = line[2:].split()
            shebangs[parts[0] if parts else "?"] += 1
            continue
        if head[:4] != b"\x7fELF":
            continue
        info = parse_elf(entry.path)
        if info:
            files.append((entry.name, info))

    exe = [(n, p) for n, p in files
           if p["e_type"] == 2 or (p["e_type"] == 3 and p["entry"] != 0)]
    n = len(exe)

    def has(syms, p):
        return bool((p["imported"] | p["defined"]) & syms)

    def pat(p, pats):
        return any(x in p["blob"] for x in pats)

    def fork(p):
        return has(FORK | FORKPTY, p) or pat(p, PAT_FORK)

    def execc(p):
        return has(EXEC, p) or pat(p, PAT_EXEC)

    def direct(p):
        return fork(p) or execc(p)

    cat = {
        "direct fork/exec": direct,
        "  fork/vfork": fork,
        "  exec*": execc,
        "spawn (posix_spawn*)": lambda p: has(SPAWN, p),
        "indirect (system/popen)": lambda p: has(INDIRECT, p),
        "direct|spawn|indirect": lambda p: direct(p) or has(SPAWN, p) or has(INDIRECT, p),
        "clone sym (maybe threads)": lambda p: has(CLONE, p),
        "raw syscall sym": lambda p: has(RAW, p),
        "any incl clone/raw": lambda p: direct(p) or has(SPAWN, p) or has(INDIRECT, p)
                                       or has(CLONE, p) or has(RAW, p),
    }

    print(f"root={args.root} executable ELF={n} "
          f"static={sum(1 for _, p in exe if not p['interp'])} "
          f"dynamic={sum(1 for _, p in exe if p['interp'])} scripts={scripts}")
    for label, fn in cat.items():
        c = sum(1 for _, p in exe if fn(p))
        print(f"  {label:28s}: {c:5d}/{n} = {c / n * 100:6.2f}%")

    print("\n  fork-only / exec-only / both:",
          sum(1 for _, p in exe if fork(p) and not execc(p)),
          sum(1 for _, p in exe if execc(p) and not fork(p)),
          sum(1 for _, p in exe if fork(p) and execc(p)))
    print("  spawn-only:", sum(1 for _, p in exe if has(SPAWN, p) and not direct(p)))
    print("  indirect-only:",
          sum(1 for _, p in exe if has(INDIRECT, p) and not direct(p)))
    print("  direct-only:",
          sum(1 for _, p in exe if direct(p) and not has(SPAWN, p)
              and not has(INDIRECT, p)))

    print("\n  static detail:")
    for name, p in exe:
        if not p["interp"]:
            print(f"    {name:30s} fork={fork(p)} exec={execc(p)} "
                  f"spawn={has(SPAWN, p)} indirect={has(INDIRECT, p)}")

    if scripts:
        print("\n  scripts by interpreter:")
        for k, v in shebangs.most_common(10):
            print(f"    {k:28s} {v}")


if __name__ == "__main__":
    main()
