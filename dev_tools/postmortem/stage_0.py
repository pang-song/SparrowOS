#!/usr/bin/env python3
"""stage 0 —— 转储自证 + 镜像身份（判据见 Docs/Postmortem §3.0 / §4）

吃 pm-dump 写出的 facts.json，只做**判读**，不再碰转储本体：
  · 自洽检查逐条落账（fail 一条就不算"完成"）；
  · 镜像身份按 2×2 矩阵给结论（不压成一个布尔）；
  · 给出两层 gate（A 不依赖符号 / B 依赖符号）该不该跑后面的阶段。

产物：<out>/stages/stage0.json
    {"stage":0,"status":"ok|partial|failed","verdict":{...},
     "gates":{"A":"run","B":"run|refuse|run_watermarked"},
     "counters":{...},"reasons":[...]}

纪律：
  · 这个脚本**不读** dump、不读 elf —— 一切原始值都在 facts.json 里，
    报告要能只靠 facts.json 复核；
  · 身份未知不是失败，是"降级：身份未知"（老 dump 走这条路）。
"""
import argparse
import json
import os
import sys

EXIT_OK = 0
EXIT_USAGE = 2


def load(path):
    with open(path, "r", encoding="utf-8") as fp:
        return json.load(fp)


def build_verdict(facts):
    ident = facts.get("identity") or {}
    note = facts.get("note") or {}
    elf = facts.get("elf") or None
    return {
        "verdict": ident.get("verdict", "unknown"),
        "source": ident.get("verdict_source", "none"),
        "detail": ident.get("detail", ""),
        "note_usable": bool(ident.get("note_usable")),
        "note_build_id": ident.get("note_build_id", ""),
        "note_image_bytes": ident.get("note_image_bytes", 0),
        "elf_build_id": (elf or {}).get("build_id", ""),
        "elf_path": (elf or {}).get("path", ""),
        "note_descsz": note.get("descsz", 0),
        "note_version": note.get("version", ""),
    }


def main(argv):
    ap = argparse.ArgumentParser(description="postmortem stage 0：自证 + 镜像身份")
    ap.add_argument("facts", help="pm-dump 写出的 facts.json")
    ap.add_argument("--out", required=True, help="stages/stage0.json 的路径")
    ap.add_argument("--allow-mismatch", action="store_true",
                    help="镜像身份为 different/tampered/unknown 时仍放行 gate B（打水印）")
    args = ap.parse_args(argv)

    facts = load(args.facts)
    checks = facts.get("checks") or []
    failed = [c for c in checks if c.get("grade") == "fail"]
    warned = [c for c in checks if c.get("grade") == "warn"]

    is_ours = next((c for c in checks if c.get("id") == "dump.is_sparrowos"), None)
    complete = next((c for c in checks if c.get("id") == "note.complete"), None)

    verdict = build_verdict(facts)
    reasons = []

    # ── status：三态，且一个阶段失败不许"看起来像成功" ──
    if is_ours is None or is_ours.get("grade") == "fail":
        status = "failed"
        reasons.append("不是 SparrowOS 全量内存转储（ELF/note 层判据不成立）")
    elif complete is None or complete.get("grade") == "fail":
        status = "failed"
        reasons.append("note 未完成（dump_end == 0）：中途掉电或被截断，不能当完整现场")
    elif failed:
        status = "failed"
        reasons.append("自洽检查有 %d 条 fail：%s" % (
            len(failed), ", ".join(c.get("id", "?") for c in failed)))
    elif verdict["verdict"] == "unknown":
        status = "partial"
        reasons.append("身份未知（%s）——gate A 照跑，gate B 需 --allow-mismatch"
                       % (verdict["detail"] or "无候选 elf"))
    elif verdict["verdict"] in ("different", "tampered"):
        status = "partial"
        reasons.append("镜像不符（%s）：现场事实可读，但符号化链路不可用"
                       % verdict["detail"])
    else:
        status = "ok"

    # ── gate：A 永不拒跑；B 只在身份可信时跑 ──
    gate_a = "run"
    mismatch = verdict["verdict"] in ("different", "tampered", "unknown")
    if not mismatch:
        gate_b = "run"
    elif args.allow_mismatch:
        gate_b = "run_watermarked"
        reasons.append("镜像未验明仍按 --allow-mismatch 放行 gate B：每条符号化结论须打水印")
    else:
        gate_b = "refuse"
        reasons.append("gate B 拒跑：镜像未验明时按错 elf 符号化比没有结论更有害")

    counters = {
        "checks_total": len(checks),
        "checks_fail": len(failed),
        "checks_warn": len(warned),
        "loads": len(facts.get("loads") or []),
    }

    out = {
        "stage": 0,
        "status": status,
        "verdict": verdict,
        "gates": {"A": gate_a, "B": gate_b},
        "counters": counters,
        "reasons": reasons,
        "input": (facts.get("input") or {}),
        "facts_path": os.path.abspath(args.facts),
    }

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as fp:
        json.dump(out, fp, ensure_ascii=False, indent=2)
        fp.write("\n")

    print("stage0: status=%s identity=%s gateA=%s gateB=%s"
          % (status, verdict["verdict"], gate_a, gate_b))
    return EXIT_OK


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
