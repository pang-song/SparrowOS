#!/usr/bin/env python3
"""stage 1 —— 虚拟视角（判据见 Docs/Postmortem §3.2）

把物理转储 + note 的四段 v->p 变成一份 gdb 能读的稀疏 core：
  · 根 = kspace_up_half（硬件正在用的那张扁平 PDPTE 表，唯一翻译权威）；
  · 页表项解析出的物理帧不在 dump 的 RAM 段内 → 只报告不落盘（不盲写）；
  · note 原样搬进 core（私有 type，gdb 忽略）。

gate B 纪律（§4.3）：镜像未验明时不跑 —— 用错 elf 的符号地址去定位
kspace_up_half，只会产出一份"看着像、地址全错"的 core。

产物：<out>/core.virtual + <out>/stages/stage1.json
"""
import argparse
import json
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def load(p):
    with open(p, "r", encoding="utf-8") as fp:
        return json.load(fp)


def core_loads(path):
    """读自造 core 的 PT_LOAD 的 (vaddr, filesz)，用于验证覆盖。"""
    with open(path, "rb") as fp:
        eh = fp.read(64)
    if eh[:4] != b"\x7fELF":
        return []
    e_phoff = struct.unpack_from("<Q", eh, 0x20)[0]
    e_phnum = struct.unpack_from("<H", eh, 0x38)[0]
    out = []
    with open(path, "rb") as fp:
        for i in range(e_phnum):
            fp.seek(e_phoff + i * 56)
            t, _fl, _off, vaddr, _paddr, filesz, _memsz, _al = struct.unpack(
                "<IIQQQQQQ", fp.read(56))
            if t == 1:
                out.append((vaddr, filesz))
    return out


def covered(loads, va):
    for v, n in loads:
        if v <= va < v + n:
            return True
    return False


def main(argv):
    ap = argparse.ArgumentParser(description="postmortem stage 1：虚拟视角")
    ap.add_argument("--facts", required=True)
    ap.add_argument("--stage0", required=True)
    ap.add_argument("--elf", default=None)
    ap.add_argument("--out-dir", required=True)
    args = ap.parse_args(argv)

    facts = load(args.facts)
    s0 = load(args.stage0)
    note = facts.get("note") or {}
    out_core = os.path.join(args.out_dir, "core.virtual")
    out_json = os.path.join(args.out_dir, "stages", "stage1.json")

    def emit(status, reasons, extra=None):
        doc = {
            "stage": 1,
            "status": status,
            "core": out_core if status == "ok" else None,
            "reasons": reasons,
            "identity_verdict": (facts.get("identity") or {}).get("verdict", "unknown"),
        }
        if extra:
            doc.update(extra)
        if status != "ok":
            doc["core"] = None
        os.makedirs(os.path.dirname(os.path.abspath(out_json)), exist_ok=True)
        with open(out_json, "w", encoding="utf-8") as fp:
            json.dump(doc, fp, ensure_ascii=False, indent=2)
            fp.write("\n")
        print("stage1: status=%s %s" % (status, "；".join(reasons)))
        return 0

    if not note:
        return emit("unavailable", ["没有 note：不知道内核四段在哪，无法定位 kspace_up_half"])
    gate_b = (s0.get("gates") or {}).get("B", "refuse")
    if gate_b == "refuse":
        return emit("unavailable", [
            "gate B 拒跑（镜像未验明）：用错 elf 的符号地址定位 kspace_up_half，"
            "只会得到一份地址全错的 core。需要 --allow-mismatch 才放行"])
    if not args.elf:
        return emit("unavailable", ["没有 --elf：kspace_up_half 需要符号地址"])

    cmd = [sys.executable, os.path.join(HERE, "pm-mkcore.py"), facts["input"]["path"],
           "--elf", args.elf, "--out", out_core]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        return emit("failed", ["pm-mkcore 失败（退出码 %d）：%s"
                               % (proc.returncode, (proc.stderr or proc.stdout).strip()[-400:])])

    loads = core_loads(out_core)
    missing = []
    for k in note.get("kintervals", []):
        if not covered(loads, k.get("vbase", 0)):
            missing.append(k.get("name"))
    extra = {"loads": len(loads), "core_bytes": os.path.getsize(out_core),
             "mkcore_log": proc.stdout.strip().splitlines()[-4:]}
    if missing:
        extra["not_covered"] = missing
        return emit("partial", ["core 未覆盖这些段的虚拟地址：%s（页表里没有映射，"
                                "或该段只在物理视图里）" % ",".join(str(m) for m in missing)],
                    extra)
    return emit("ok", ["core 已生成；四段虚拟地址全部可读"], extra)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
