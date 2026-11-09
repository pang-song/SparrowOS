#!/usr/bin/env python3
"""stage 4 —— Intel PT：先 triage，再决定要不要全解（判据见 Docs/Postmortem §3.5）

triage 是**便宜且可能一票否决**的：先回答"这次开机到底开没开 PT"。
没开就整段判死，省掉后面所有工作 —— 这比"解不出来再猜为什么"省一个数量级。

全解（libipt）当前不可用：宿主没装 libipt。这里如实写 unavailable，
不假装"解过了"。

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
    ap = argparse.ArgumentParser(description="postmortem stage 4：PT triage")
    ap.add_argument("facts")
    ap.add_argument("--out", required=True)
    args = ap.parse_args(argv)

    facts = load(args.facts)
    if facts.get("symbols_trusted") is False:
        pass  # 水印在下面 emit 里统一加
    pt = facts.get("pt") or {}
    reasons = []
    rows = []

    def emit(status, extra=None):
        doc = {
            "stage": 4,
            "status": status,
            "triage": extra or {},
            "reasons": reasons,
            "full_decode": {
                "status": "unavailable",
                "reason": "宿主没有 libipt（头/库）——全解要等 libipt 装好再接进来；"
                          "本阶段目前只回答\"开没开、环在哪、配了什么\"",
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
                   "它回答\"panic 被哪条指令序列打出来\"，不回答\"几分钟前为什么停\""
                   % running)
    extra = dict(triage)
    if ratios:
        extra["ring_bytes_seen"] = sorted(set(ratios))
    return emit("ok", extra)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
