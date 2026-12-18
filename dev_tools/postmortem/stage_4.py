#!/usr/bin/env python3
"""stage 4 —— Intel PT：先 triage，再决定要不要全解（判据见 Docs/Postmortem §3.5）

triage 是**便宜且可能一票否决**的：先回答"这次开机到底开没开 PT"。
没开就整段判死，省掉后面所有工作 —— 这比"解不出来再猜为什么"省一个数量级。

全解走 `pm-pt`（包级解码，libipt）。libipt 不在发行版里（pacman / AUR 都没有），
要自己构建，**构建目录的绝对路径不进仓库**：配置时用
`-DLIBIPT_ROOT=<libipt 构建目录>` 或环境变量 `LIBIPT_ROOT` 指过去；没给就不构建
pm-pt，本阶段如实写 unavailable，不假装"解过了"。

产物：<out>/stages/stage4.json
"""
import argparse
import json
import os
import sys

STATE_NAMES = {0: "not_prepared", 1: "prepared", 2: "running"}


def load(p):
    with open(p, "r", encoding="utf-8") as fp:
        return json.load(fp)


def main(argv):
    ap = argparse.ArgumentParser(description="postmortem stage 4：PT triage + 全解")
    ap.add_argument("facts")
    ap.add_argument("--out", required=True, help="stages/stage4.json")
    ap.add_argument("--no-decode", action="store_true", help="只做 triage，不跑 pm-pt")
    ap.add_argument("--pm-pt", default=None, help="pm-pt 二进制路径（默认找同级构建目录）")
    ap.add_argument("--max-rings", type=int, default=8, help="最多解几个环")
    args = ap.parse_args(argv)

    out_dir = os.path.dirname(os.path.dirname(os.path.abspath(args.out)))

    facts = load(args.facts)
    if facts.get("symbols_trusted") is False:
        pass  # 水印在下面 emit 里统一加
    pt = facts.get("pt") or {}
    reasons = []
    rows = []

    def run_decode(triage):
        """包级全解：把每个环交给 pm-pt，读回 pt/summary.json。"""
        import subprocess
        pm_pt = args.pm_pt
        if pm_pt is None:
            for cand in (os.path.join(out_dir, "..", "build-postmortem", "pm-pt"),
                         os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                      "..", "..", "build-postmortem", "pm-pt")):
                if os.path.isfile(cand) and os.access(cand, os.X_OK):
                    pm_pt = cand
                    break
        if pm_pt is None:
            return {"status": "unavailable",
                    "reason": "pm-pt 没构建（缺 libipt）：配置时给 "
                              "-DLIBIPT_ROOT=<libipt 构建目录>，或用 --no-decode 只做 triage"}
        if not facts.get("input", {}).get("path"):
            return {"status": "unavailable", "reason": "facts.json 里没有输入路径"}
        elf = (facts.get("elf") or {}).get("path")
        boxes = [b for b in (triage.get("boxes") or []) if b.get("ring_bytes")]
        if not boxes:
            return {"status": "unavailable", "reason": "没有带环的 box"}
        cmd = [pm_pt, facts["input"]["path"], "--out-dir", out_dir]
        if elf:
            cmd += ["--elf", elf]
        for b in boxes[:args.max_rings]:
            cmd += ["--ring", "%#x:%#x:%d:cpu%d" % (b["ring_pbase"], b["ring_bytes"],
                                                   b["tail_offset"], b["index"])]
        proc = subprocess.run(cmd, capture_output=True, text=True)
        summary_path = os.path.join(out_dir, "pt", "summary.json")
        if not os.path.isfile(summary_path):
            return {"status": "failed",
                    "reason": "pm-pt 没产出 summary.json（退出码 %d）：%s"
                              % (proc.returncode, (proc.stderr or proc.stdout).strip()[-400:])}
        with open(summary_path, encoding="utf-8") as fp:
            summary = json.load(fp)
        ok = any(r.get("packets", 0) > 0 for r in summary.get("rings", []))
        summary["status"] = "ok" if ok else "failed"
        if not ok:
            summary["reason"] = "所有环解出来的包数都是 0（环内容可能不在 dump 里）"
        summary["log"] = proc.stdout.strip().splitlines()[-8:]
        return summary

    def emit(status, extra=None, decode=None):
        doc = {
            "stage": 4,
            "status": status,
            "triage": extra or {},
            "reasons": reasons,
            "full_decode": decode if decode is not None else {
                "status": "unavailable",
                "reason": "没跑（缺 --elf / 缺 pm-pt / 本阶段只 triage）",
            },
        }
        if facts.get("symbols_trusted") is False:
            doc["watermark"] = ("镜像未验明（%s）：PT 状态读自可疑地址 —— 只用于"
                                "排查符号地址是否对上" % (facts.get("identity") or {}).get(
                                    "verdict", "unknown"))
            doc["reasons"].insert(0, doc["watermark"])
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8") as fp:
            json.dump(doc, fp, ensure_ascii=False, indent=2)
            fp.write("\n")
        print("stage4: status=%s %s" % (status, "；".join(reasons)))
        return 0

    if not pt.get("available"):
        reasons.append(pt.get("why") or "PT 状态读不出来")
        return emit("unavailable", {"why": pt.get("why", "未知")})

    capable = pt.get("capable", 0)
    count = pt.get("count", 0)
    boxes = pt.get("boxes") or []

    if not capable:
        reasons.append("g_pt_capable == 0：这颗 CPU 没 PT（或没探测）——"
                       "整段判死，不再做任何解码")
        return emit("unavailable", {"capable": 0, "count": count})

    if count == 0:
        reasons.append("g_pt_capable != 0 但没有 blackbox：这次开机没分配环")
        return emit("unavailable", {"capable": capable, "count": 0})

    running = 0
    for b in boxes:
        st = STATE_NAMES.get(b.get("state", 255), "?")
        if b.get("trace_en"):
            running += 1
        rows.append({
            "index": b.get("index"),
            "state": st,
            "trace_en": bool(b.get("trace_en")),
            "os": bool(b.get("os")),
            "cr3_filter": bool(b.get("cr3_filter")),
            "mtc": bool(b.get("mtc")),
            "tsc": bool(b.get("tsc")),
            "ring_pbase": b.get("ring_pbase", 0),
            "ring_bytes": b.get("ring_bytes", 0),
            "tail_offset": b.get("tail_offset", 0),
            "verify_status": b.get("verify_status", 0),
        })

    triage = {"capable": capable, "count": count,
              "enabled_boxes": running, "boxes": rows}

    if running == 0:
        reasons.append("环都分配了但 TraceEn 全为 0：PT 没开（或已被停机清掉）")
        return emit("partial", triage)

    # 单环覆盖预期 —— 必须写死，否则下一轮还会有人拿 PT 解分钟级问题（§3.5）。
    ratios = [b["ring_bytes"] for b in rows if b["ring_bytes"]]
    reasons.append("PT 已使能 %d 个环；128 KiB 环 ≈ 几百 µs（真机实测）——"
                   "它回答\"panic 前最后几条指令在哪\"，不回答\"几分钟前为什么停\""
                   % running)
    extra = dict(triage)
    if ratios:
        extra["ring_bytes_seen"] = sorted(set(ratios))

    decode = None
    if args.no_decode:
        decode = {"status": "unavailable", "reason": "--no-decode（只做 triage）"}
    else:
        decode = run_decode(triage)
        if decode.get("status") == "ok":
            reasons.append("包级全解已出：%d 个环、共 %d 个包、%d 个 IP"
                           % (len(decode.get("rings", [])),
                              sum(r.get("packets", 0) for r in decode.get("rings", [])),
                              sum(r.get("ips", 0) for r in decode.get("rings", []))))
        else:
            reasons.append("全解未出：%s" % decode.get("reason", "未知"))

    status = "ok" if (decode or {}).get("status") == "ok" else "partial"
    return emit(status, extra, decode)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
