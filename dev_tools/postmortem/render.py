#!/usr/bin/env python3
"""render.py —— facts.json + stages/*.json → report.md 骨架

纪律（Docs/Postmortem §1）：
  · 工具只产出**事实 + 指纹**，不产出因果结论 —— 结论区永远是空表头；
  · 每个数字都要能被人拿原始命令复核，所以附「复核入口」而不是只给结论；
  · 未知字段一律忽略（facts.json 只增不改，§2 纪律）。
"""
import argparse
import datetime
import glob
import json
import os
import sys


def utc(posix_s, ns=0):
    try:
        t = datetime.datetime.fromtimestamp(int(posix_s), datetime.timezone.utc)
        return t.strftime("%Y-%m-%d %H:%M:%S") + (".%09d" % int(ns)) + " UTC"
    except (OverflowError, OSError, ValueError):
        return str(posix_s)


def fmt_bytes(n):
    n = int(n)
    for unit in ("B", "KiB", "MiB", "GiB"):
        if n < 1024 or unit == "GiB":
            return ("%d %s" % (n, unit)) if unit == "B" else ("%.2f %s" % (n, unit))
        n /= 1024.0


def load(path):
    with open(path, "r", encoding="utf-8") as fp:
        return json.load(fp)


def table(headers, rows):
    out = ["| " + " | ".join(headers) + " |",
           "|" + "|".join("---" for _ in headers) + "|"]
    for r in rows:
        out.append("| " + " | ".join(str(c) for c in r) + " |")
    return "\n".join(out)


def main(argv):
    ap = argparse.ArgumentParser(description="postmortem 报告骨架渲染")
    ap.add_argument("--out-dir", required=True, help="每份 dump 的输出目录")
    args = ap.parse_args(argv)

    facts_path = os.path.join(args.out_dir, "facts.json")
    if not os.path.isfile(facts_path):
        print("render: 缺少 %s（先跑 pm-dump）" % facts_path, file=sys.stderr)
        return 2
    facts = load(facts_path)
    note = facts.get("note") or {}
    ident = facts.get("identity") or {}
    elf = facts.get("elf") or {}

    stages = {}
    for p in sorted(glob.glob(os.path.join(args.out_dir, "stages", "*.json"))):
        s = load(p)
        stages[s.get("stage", os.path.basename(p))] = s

    L = []
    L.append("# 转储事后分析报告（自动生成骨架）\n")
    L.append("> 由 `dev_tools/postmortem/render.py` 生成。**结论区留空由人填** ——")
    L.append("> 工具只产出事实与指纹（`Docs/Postmortem/postmortem_automation_draft.md` §1）。")
    L.append("> 复核口径：本文每个数字都应能用 §6 的命令原样重算。\n")

    L.append("## 0. 输入\n")
    L.append(table(["项", "值"], [
        ["转储", facts.get("input", {}).get("path", "?")],
        ["大小", fmt_bytes(facts.get("input", {}).get("bytes", 0))],
        ["候选 kernel.elf", elf.get("path", "（未提供）")],
        ["工具", "%s %s" % (facts.get("tool", {}).get("name", "?"),
                            facts.get("tool", {}).get("version", "?"))],
    ]))
    L.append("")

    if note:
        L.append("## 1. 时间窗口（note）\n")
        L.append(table(["项", "值"], [
            ["note 版本", "%s（descsz=%s）" % (note.get("version", "?"),
                                              note.get("descsz", "?"))],
            ["t0（数据段开写前）", utc(note.get("t0", 0), note.get("t0_ns", 0))],
            ["t1（最后一段落盘后）", utc(note.get("t1", 0), note.get("t1_ns", 0))],
            ["dump 耗时", "%.3f s" % ((note.get("t1", 0) - note.get("t0", 0))
                                      + (note.get("t1_ns", 0) - note.get("t0_ns", 0)) / 1e9)],
            ["载荷总量", fmt_bytes(note.get("all_dump_bytes", 0))],
            ["逻辑核数", note.get("logical_processor_count", "?")],
            ["执行转储的 x2APIC", "0x%x" % note.get("executor_x2apic_id", 0)],
            ["GS 复合体 PA", "0x%x" % note.get("gs_complex_base", 0)],
        ]))
        L.append("")
        L.append("### 内核四段（kintervals，PA 视图）\n")
        L.append(table(["段", "vbase", "pbase", "字节"],
                       [["`%s`" % k.get("name", "?"),
                         "0x%x" % k.get("vbase", 0),
                         "0x%x" % k.get("pbase", 0),
                         fmt_bytes(k.get("bytes", 0))]
                        for k in note.get("kintervals", [])]))
        L.append("")

    vm = facts.get("vm_intervals") or {}
    if vm:
        L.append("### 内核 VM 区间（kspace_vm_table，名字锚点）\n")
        if not vm.get("available"):
            L.append("不可读：%s\n" % (vm.get("why") or "未知"))
        else:
            rows = []
            for v in vm.get("intervals") or []:
                rows.append([
                    "`%s`" % (v.get("name") if v.get("name_read") else "（无名）"),
                    "0x%x" % v.get("vaddr", 0),
                    "0x%x" % v.get("paddr", 0),
                    fmt_bytes(v.get("bytes", 0)),
                    "Y" if v.get("is_pinterval_alloced") else "N",
                    "Y" if v.get("committed_full") else "N",
                ])
            L.append(table(["name", "vaddr", "paddr", "bytes", "palloc", "full"], rows))
            if vm.get("truncated"):
                L.append("\n> 截断：节点数达到上限，仅列出已读到的区间。")
            L.append("\n> 区间名是内核 `kernel_vm_desc.interval_name` 指向的堆字符串；"
                     "读不出名字时标 `（无名）`，不影响区间本身。\n")
        L.append("")

    L.append("## 2. 镜像身份（stage 0 核心）\n")
    L.append(table(["指纹", "证什么", "值"], [
        ["build_id（note）", "是同一份文件", ident.get("note_build_id") or "（无）"],
        ["build_id（elf）", "是同一份文件", elf.get("build_id") or "（无）"],
        ["seg_fnv64（note）", "init 真把这些字节搬进内存",
         "`%s`" % ",".join("0x%x" % v for v in ident.get("note_seg_fnv64", []))],
        ["seg_fnv64（elf）", "候选文件的段源字节",
         "`%s`" % ",".join("0x%x" % v for v in elf.get("seg_fnv64", []))],
        ["seg_fnv64（dump）", "内存里现在这些字节（v1 兜底口径）",
         "`%s`" % ",".join("0x%x" % v for v in ident.get("dump_seg_fnv64", []))],
    ]))
    L.append("")
    L.append("**判读：`%s`（来源 %s）** —— %s\n"
             % (ident.get("verdict", "unknown"), ident.get("verdict_source", "none"),
                ident.get("detail", "")))

    bbs = facts.get("bbs") or {}
    panic = facts.get("panic") or {}
    if bbs.get("found") or panic.get("available"):
        L.append("## 3. 谁吹的哨（stage 2）\n")
        rows = [["吹哨核 x2APIC", "0x%x" % bbs.get("whistle_x2apic_id", 0)],
                ["执行转储的核", "0x%x" % note.get("executor_x2apic_id", 0)],
                ["bbs 版本 / PA", "%s / 0x%x" % (bbs.get("version", "?"),
                                                bbs.get("pa", 0))],
                ["遗言", bbs.get("will") or "（空）"]]
        if panic.get("available"):
            rows.append(["g_panic_owner", "%s（赢家 pid=%s）" % (
                panic.get("owner_raw", 0),
                panic.get("owner_pid") if panic.get("owner_raw") else "—")])
            rows.append(["g_panic_ncpu", str(panic.get("ncpu", 0))])
        else:
            rows.append(["逐核槽位", "不可读：%s" % (panic.get("why") or "未知")])
        L.append(table(["项", "值"], rows))
        L.append("")
        slots = panic.get("slots") or []
        if slots:
            L.append("### 逐核槽位（flags 单调 OR）\n")
            L.append(table(["pid", "flags", "HALTED", "FILLED", "GATED", "rip", "遗言"],
                           [[s.get("index"), "0x%x" % s.get("flags", 0),
                             "Y" if s.get("flags", 0) & 1 else "",
                             "Y" if s.get("flags", 0) & 2 else "",
                             "Y" if s.get("flags", 0) & 4 else "",
                             "0x%x" % s.get("rip", 0),
                             (s.get("will") or "")[:40]] for s in slots]))
            L.append("")

    checks = facts.get("checks") or []
    if checks:
        L.append("## 4. 自洽检查\n")
        icon = {"ok": "OK", "warn": "WARN", "fail": "FAIL"}
        L.append(table(["", "id", "说明"],
                       [[icon.get(c.get("grade"), "?"), "`%s`" % c.get("id"),
                         c.get("text", "")] for c in checks]))
        L.append("")

    if stages:
        L.append("## 5. 阶段结论\n")
        rows = []
        for num in sorted(stages, key=lambda x: (str(x).isdigit(), x)):
            s = stages[num]
            gates = s.get("gates") or {}
            gate_s = ("gateA=%s gateB=%s" % (gates.get("A"), gates.get("B"))
                      if gates else "")
            rows.append([s.get("stage", num), s.get("status", "?"), gate_s,
                         "；".join(s.get("reasons") or [])])
        L.append(table(["stage", "status", "gate", "理由"], rows))
        L.append("")
        # stage 3 A 路：每核正在跑的 task（名字是内核堆字符串锚点）
        s3 = stages.get(3)
        cores = (s3 or {}).get("cores") or []
        if cores:
            L.append("### 每核在跑线程（stage 3 A 路）\n")
            L.append(table(
                ["pid", "task", "name", "stack", "rsp", "rip"],
                [["%s" % c.get("pid"),
                  ("0x%x" % c.get("task_va", 0)) if c.get("has_task") else "—",
                  ("`%s`" % c.get("name")) if c.get("name_read") else "（无名）",
                  ("0x%x/%s 页" % (c.get("stack_base", 0), c.get("stack_pages", 0))),
                  "0x%x" % c.get("rsp", 0),
                  "0x%x" % c.get("rip", 0)] for c in cores]))
            L.append("")

    L.append("## 6. 结论（待填）\n")
    L.append("```")
    L.append("直接原因：")
    L.append("为什么不是别的：")
    L.append("证据链（引用上面哪几行原始值）：")
    L.append("反证 / 已知边界：")
    L.append("```\n")

    L.append("## 7. 复核入口\n")
    L.append("```sh")
    L.append("# 事实（本文所有数字的来源）")
    L.append("python3 -m json.tool %s" % os.path.join(args.out_dir, "facts.json"))
    L.append("")
    L.append("# 自洽检查：原始工具（不依赖本工具链）")
    L.append("./build-vmcore-inspect/vmcore-inspect <dump>")
    L.append("")
    L.append("# 镜像身份：候选 elf 的 build_id 与段指纹")
    L.append("readelf -n <kernel.elf> | grep -A1 'Build ID'")
    L.append("```")

    out = os.path.join(args.out_dir, "report.md")
    with open(out, "w", encoding="utf-8") as fp:
        fp.write("\n".join(L) + "\n")
    print("render: %s" % out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
