#!/usr/bin/env python3
"""stage 3 —— 线程世代与栈（判据见 Docs/Postmortem §3.3）

三路枚举里目前落地两路，第三路如实标"未支持"：
  A. each_cpu_sched_cmplx::running —— 每核**正在跑**的 task
     （符号 g_each_cpu_sched_cmplx 是指针：解引用拿数组基址 + offsetof 求字段，
       再走页表读 task；收归跳 1 起取代原 g_cpu_running[]）
  C. GS 复合体 stacks_ptr   —— 每核 rsp0 / IST1-3 / idle 栈 + guard 页
  B. task_pool 的 RB 树     —— **未支持**：树节点是 Ktemplats 内部布局，
                               没有稳定 ABI 快照；硬读等于把实现细节写成契约。

阶段判据不是布尔，是一张表（§3.3）：
  g_panic_ncpu == 0                     → EARLY（槽都没分配）
  g_panic_ncpu > 0 && !aps_launched     → AP_BRINGUP（SIPI 在飞）
  其余                                   → SCHED_UP

产物：<out>/stages/stage3.json
"""
import argparse
import json
import os
import sys


def load(p):
    with open(p, "r", encoding="utf-8") as fp:
        return json.load(fp)


def main(argv):
    ap = argparse.ArgumentParser(description="postmortem stage 3：线程与栈")
    ap.add_argument("facts")
    ap.add_argument("--out", required=True)
    args = ap.parse_args(argv)

    facts = load(args.facts)
    if facts.get("symbols_trusted") is False:
        pass  # 水印在下面 emit 里统一加
    th = facts.get("threads") or {}
    reasons = []
    checks = []

    def add(id_, grade, text):
        checks.append({"id": id_, "grade": grade, "text": text})

    def emit(status, phase=None):
        doc = {
            "stage": 3,
            "status": status,
            "phase": phase,
            "checks": checks,
            "reasons": reasons,
            "route_b": {
                "status": "unavailable",
                "reason": "task_pool 的 RB 树是 Ktemplats 内部布局，没有稳定 ABI 快照；"
                          "硬读等于把实现细节写成契约。等树节点有了导出布局再接。",
            },
            "cores": (th.get("cores") or []),
            "input": facts.get("input") or {},
        }
        if facts.get("symbols_trusted") is False:
            doc["watermark"] = ("镜像未验明（%s）：符号化结论不可当作事实 —— 只用于"
                                "排查符号地址是否对上" % (facts.get("identity") or {}).get(
                                    "verdict", "unknown"))
            doc["reasons"].insert(0, doc["watermark"])
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8") as fp:
            json.dump(doc, fp, ensure_ascii=False, indent=2)
            fp.write("\n")
        print("stage3: status=%s phase=%s %s" % (status, phase, "；".join(reasons)))
        return 0

    if not th.get("available"):
        reasons.append(th.get("why") or "线程表读不出来")
        return emit("unavailable")

    ncpu = th.get("ncpu", 0)
    aps = bool(th.get("aps_launched"))
    cores = th.get("cores") or []

    if ncpu == 0:
        phase = "EARLY"
    elif not aps:
        phase = "AP_BRINGUP"
    else:
        phase = "SCHED_UP"
    add("phase", "ok", "引导阶段判据 → %s（ncpu=%d, aps_launched=%s）"
        % (phase, ncpu, aps))

    if phase != "SCHED_UP":
        warnings = [c for c in cores if c.get("rsp_below_base")]
        add("phase.note", "warn" if warnings else "ok",
            "%s 阶段：调度器未必已接管，C 路（硬件栈）比 A 路可信" % phase)

    running = [c for c in cores if c.get("has_task")]
    if not running:
        add("route_a", "warn", "每核 running 全空：没有核登记在跑任务")
    for c in running:
        pid = c.get("pid")
        if not c.get("task_read"):
            add("task[%s].read" % pid, "warn",
                "pid %s 的 task 结构读不出来（页表无映射或地址不对）" % pid)
            continue
        if c.get("name_read"):
            add("task[%s].name" % pid, "ok",
                "pid %s 线程名=%s（task::name 堆字符串）" % (pid, c.get("name")))
        else:
            add("task[%s].name" % pid, "warn",
                "pid %s 线程名读不出来（name 指针为空 / 字符串越界 / 非可见 ASCII）" % pid)
        if c.get("rsp_below_base"):
            add("task[%s].stack_overflow" % pid, "fail",
                "pid %s 的 rsp=0x%x 低于登记栈底 0x%x —— guard 页已被越过"
                % (pid, c.get("rsp", 0), c.get("stack_base", 0)))
        elif not c.get("rsp_in_stack"):
            add("task[%s].rsp_outside" % pid, "warn",
                "pid %s 的 rsp=0x%x 不在登记的 [0x%x, +0x%x) 内"
                % (pid, c.get("rsp", 0), c.get("stack_base", 0),
                   (c.get("stack_pages") or 0) * 4096))
        else:
            add("task[%s].rsp_in_stack" % pid, "ok",
                "pid %s 的 rsp 落在登记栈内（0x%x）" % (pid, c.get("rsp", 0)))
        if c.get("stack_scan_ok"):
            n = c.get("noncanon_in_stack", 0)
            add("task[%s].noncanon" % pid, "warn" if n else "ok",
                "pid %s 栈顶 256 B 内非规范值 %d 个" % (pid, n))
        if c.get("hw_stacks_read"):
            add("task[%s].hw_stacks" % pid, "ok",
                "pid %s 硬件栈区（GS 复合体）在 0x%x"
                % (pid, c.get("hw_stacks_va", 0)))
        else:
            add("task[%s].hw_stacks" % pid, "warn",
                "pid %s 的 GS 复合体里 stacks_ptr 为 0 / 读不到" % pid)

    bad = [c for c in checks if c["grade"] == "fail"]
    warn = [c for c in checks if c["grade"] == "warn"]
    status = "failed" if bad else ("partial" if warn else "ok")
    if phase != "SCHED_UP":
        reasons.append("引导阶段=%s：本阶段只做「每核在跑谁 + 栈体检」，"
                       "任务树（B 路）未支持" % phase)
    return emit(status, phase)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
