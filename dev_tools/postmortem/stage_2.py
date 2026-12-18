#!/usr/bin/env python3
"""stage 2 —— 谁吹过哨（判据见 Docs/Postmortem §3.1）

吃 pm-dump 的 facts.json，把四条独立证据链摊开、逐条对照：
  bbs.will                        最后一个写遗言的人
  bbs.whistle_blowser_x2apic_id   发起核（x2APIC id）
  g_panic_owner                   胜负源（原子，值 = 赢家 pid + 1）
  g_panic_slots[i].flags          HALTED / FILLED / GATED（单调 OR）

纪律：
  · flags 是单调 OR 位掩码：HALTED 是"安全"判据、FILLED 是"可读"判据，**不可混用**；
  · 多个 FILLED 不硬选一个 —— 那是布局/竞态异常，单列一节；
  · 槽位读不到（无 elf / 镜像不符 / 早期 panic）不是失败，退化为"只信 bbs.will"。

产物：<out>/stages/stage2.json
"""
import argparse
import json
import os
import sys

HALTED = 1 << 0
FILLED = 1 << 1
GATED = 1 << 2


def load(path):
    with open(path, "r", encoding="utf-8") as fp:
        return json.load(fp)


def main(argv):
    ap = argparse.ArgumentParser(description="postmortem stage 2：谁吹过哨")
    ap.add_argument("facts")
    ap.add_argument("--out", required=True)
    args = ap.parse_args(argv)

    facts = load(args.facts)
    bbs = facts.get("bbs") or {}
    panic = facts.get("panic") or {}
    note = facts.get("note") or {}
    ident = facts.get("identity") or {}

    reasons = []
    cross = []          # 每条 = {"id","grade","text"}
    slots_out = []
    counts = {"filled": 0, "gated": 0, "halted_only": 0}

    def add(id_, grade, text):
        cross.append({"id": id_, "grade": grade, "text": text})

    # ── 证据链 A：bbs（不依赖符号，永远可读） ──
    if not bbs.get("found"):
        out = {
            "stage": 2,
            "status": "unavailable",
            "who": None,
            "cross_checks": [],
            "reasons": ["bbs 页不在 dump 里 / magic 不成立："
                        "这一份转储无法回答\"谁吹的哨\"（早期 init 侧转储可能没有 bbs）"],
            "input": facts.get("input") or {},
        }
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8") as fp:
            json.dump(out, fp, ensure_ascii=False, indent=2)
            fp.write("\n")
        print("stage2: status=unavailable（bbs 未找到）")
        return 0

    will = bbs.get("will", "")
    whistle = bbs.get("whistle_x2apic_id", 0)
    executor = note.get("executor_x2apic_id", 0)
    add("bbs.will", "ok" if will else "warn",
        "遗言：%s" % (will if will else "（空 —— 早期 panic 可能没写）"))
    add("bbs.whistle", "ok" if whistle not in (0, 0xFFFFFFFF) else "warn",
        "吹哨核 x2APIC=0x%x" % whistle)
    if note:
        same = (whistle == executor)
        add("note.executor", "ok" if same else "warn",
            "执行转储的 x2APIC=0x%x（%s）" %
            (executor, "与吹哨核一致" if same else "与吹哨核不一致 —— 要么吹哨核没赢，"
                                                  "要么 note 交接的是别的核"))

    # ── 证据链 B：逐核槽位（需要符号，gate B） ──
    if not panic.get("available"):
        reasons.append("槽位不可读（%s）—— 退化为只信 bbs 单源"
                       % (panic.get("why") or "原因未知"))
    else:
        ncpu = panic.get("ncpu", 0)
        owner_raw = panic.get("owner_raw", 0)
        slots = panic.get("slots") or []
        add("panic.owner", "ok" if owner_raw != 0 else "warn",
            "g_panic_owner=%d（%s）" %
            (owner_raw, "赢家 pid=%d" % (owner_raw - 1) if owner_raw
                        else "0 = 没有赢家，但 dump 已产出 —— 矛盾，单列"))
        for s in slots:
            f = s.get("flags", 0)
            item = {
                "index": s.get("index"),
                "flags": f,
                "halted": bool(f & HALTED),
                "filled": bool(f & FILLED),
                "gated": bool(f & GATED),
                "will": s.get("will", ""),
                "call_pc": s.get("call_pc", 0),
                "call_rsp": s.get("call_rsp", 0),
                "rip": s.get("rip", 0),
                "rsp": s.get("rsp", 0),
                "cr2": s.get("cr2", 0),
            }
            slots_out.append(item)
            if f & FILLED:
                counts["filled"] += 1
            elif f & GATED:
                counts["gated"] += 1
            elif f & HALTED:
                counts["halted_only"] += 1

        filled = [s for s in slots_out if s["filled"]]
        if len(filled) == 1:
            add("slots.filled", "ok",
                "恰好 1 个 FILLED：processor_id=%d（slot 索引，不是 x2APIC id —— "
                "两者在本机之外的机器上不保证相等）" % filled[0]["index"])
        elif len(filled) == 0:
            add("slots.filled", "warn", "没有 FILLED 槽：遗言可能没写完就二次异常")
        else:
            add("slots.filled", "warn",
                "多个 FILLED（%d 个）：布局/竞态异常，不硬选一个，单列一节" % len(filled))
        if counts["halted_only"]:
            add("slots.losers", "ok",
                "%d 个 HALTED 但无 FILLED/GATED —— 败犬（写遗言途中二次异常），是证据不是噪音"
                % counts["halted_only"])
        if counts["gated"]:
            add("slots.gated", "ok", "%d 个 GATED —— 被叫停的旁观核" % counts["gated"])
        add("slots.ncpu", "ok" if ncpu else "warn",
            "g_panic_ncpu=%d（槽数组长度）" % ncpu)

    # ── status ──
    hard = [c for c in cross if c["grade"] == "warn"]
    have_slots = bool(panic.get("available") and panic.get("slots"))
    if hard:
        status = "partial"
    elif not have_slots:
        status = "partial"
    else:
        status = "ok"

    out = {
        "stage": 2,
        "status": status,
        "who": {
            "will": will,
            "whistle_x2apic_id": whistle,
            "executor_x2apic_id": executor,
            "owner_raw": panic.get("owner_raw", 0),
            "owner_pid": (panic.get("owner_raw", 0) - 1) if panic.get("owner_raw") else None,
            "bbs_version": bbs.get("version"),
            "bbs_pa": bbs.get("pa"),
            "slots_available": have_slots,
        },
        "counts": counts,
        "slots": slots_out,
        "cross_checks": cross,
        "reasons": reasons,
        "identity_verdict": ident.get("verdict", "unknown"),
        "input": facts.get("input") or {},
    }

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as fp:
        json.dump(out, fp, ensure_ascii=False, indent=2)
        fp.write("\n")

    print("stage2: status=%s whistle=0x%x owner=%s slots=%s"
          % (status, whistle, panic.get("owner_raw", 0),
             "yes" if have_slots else "no"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
