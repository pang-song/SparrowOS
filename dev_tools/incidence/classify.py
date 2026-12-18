#!/usr/bin/env python3
"""对一轮 tcg-trace / kvm-run 样本做「是否命中 iret 竞态 bug」分类。

判据优先级（用户提醒：kshell> 提示符不入串口，锚点只能是硬编码 ##KSH_READY##）：
  GREEN      串口出现 ##KSH_READY##（到达 kshell，本轮 bug 未发作）
  BUG_*      未到 kshell 且现场指向调度器交接撕裂（见下）
  OTHER_*    未到 kshell 但现场不像本 bug（另类 panic / 异常）
  HANG       超时无异常（需人工复查，可能是野 RIP 静默跑飞）

BUG_* 细分：
  BUG_wf_freeze     串口出现 #WF#（异常入口取证冻结钩子）
  BUG_atomic_load   首个异常 IP 落在 task::atomic_load_from（撕裂 ctx 指针）
  BUG_wild_rip      首个异常 IP 非规范/无符号（野跳转，撕裂 iret 帧典型产物）
  BUG_sched_other   首个异常 IP 落在调度器交接段（sched / handoff 邻域）

判据依据与回验样本: Docs/Debug/BUG_ap_bringup_iret_race_incidence.md §2.3\n用法: classify.py <serial> [trace]
输出: 一行 TSV: CLASS \t detail
"""
import re
import subprocess
import sys
import os

# 符号化用本仓库的 kernel.elf（worktree 友好：脚本在 dev_tools/incidence/ 下）
_REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
KERNEL_ELF = os.environ.get("KERNEL_ELF", os.path.join(_REPO_ROOT, "kernel.elf"))

# 撕裂 ctx 的首个异常 IP 命中面：task::atomic_load_from 是文档 §2.1 的精确现场，
# 调度器交接段（sched/kthread save）是 §6 的嫌疑邻域。
BUG_FUNC_PAT = re.compile(
    r"task::atomic_load_from|kthread_common_save|per_processor_scheduler::sched|"
    r"::sched\b|handoff"
)

# dump 行里的异常入口 IP：紧跟 check_exception 的 `  NNN: v=.. IP=0008:xxxx`
# 或寄存器 dump 的 `RIP=xxxx`
DUMP_IP_RE = re.compile(r"(?:^RIP=|IP=0008:)([0-9a-f]+)")
# 命中面②：调度器交接段（路径含 src/scheduler/ 或落地函数名）
HIT_FACE_PAT = re.compile(r"sched|task\.cpp|context|idt_style|fred_pctx")
PANIC_CAUSE_RE = re.compile(r"will: kernel_context cause (#\w+\([^)]*\))")
PANIC_RIP_RE = re.compile(r"\[panic\] cpu=\d+ \w+[^\n]*?rip=(0x[0-9a-f]+)")


def fuzzy_has(text, needle, gap=16):
    """容撕裂的子串判定：KVM 下运行时串口是 UDP 式、多核交错，##KSH_READY##
    中间可能被别的核的输出插入字符。允许相邻目标字符之间夹 <=gap 个杂字符。
    首字符可在全文任意位置起跳（否则只会在文件头 16 字节里找）。"""
    n = len(text)
    if not needle:
        return False
    start = 0
    while True:
        k = text.find(needle[0], start)
        if k < 0:
            return False
        i = k + 1
        for ch in needle[1:]:
            j = text.find(ch, i, min(n, i + gap + 1))
            if j < 0:
                break
            i = j + 1
        else:
            return True
        start = k + 1


def read_text(path):
    try:
        with open(path, "rb") as f:
            return f.read().decode("utf-8", "replace")
    except OSError:
        return ""


def first_exception(trace_text):
    """兼容多种 dump 布局的首个异常 IP 提取。见 exceptions()。"""
    excs = exceptions(trace_text)
    return excs[0] if excs else (None, None)


def exceptions(trace_text):
    """提取所有 check_exception 的 (向量, IP)。

    trace 是 6 个 vCPU 共写一个 -D 文件，dump 布局有三种，必须都认：
      a) `check_exception ... new 0xd` 之后紧跟 `  NNN: v=0d ... IP=0008:xxxx`
      b) `  NNN: v=e2 ... IP=0008:xxxx` 打在 check_exception 【之前】，
         之后是寄存器 dump，IP 要从 `RIP=xxxx` 行取
      c) 交错：check_exception 之后先来别的核的反汇编，dump 在更远处
    ⚠️ 不能用 `v=xx ... IP=0008:` 全文通配（`-d int` 的中断注入日志同款格式）。
    """
    lines = trace_text.splitlines()
    out = []
    i = 0
    while i < len(lines):
        if lines[i].startswith("check_exception"):
            mv = re.search(r"new 0x([0-9a-f]+)", lines[i])
            vec = mv.group(1) if mv else "?"
            ip = None
            j = i + 1
            limit = min(len(lines), i + 300)
            while j < limit:
                if lines[j].startswith("check_exception"):
                    break          # 中间插进下一个异常 → 本次 dump 缺失，别跨界抓
                m = DUMP_IP_RE.search(lines[j])
                if m:
                    ip = int(m.group(1), 16)
                    break
                j += 1
            out.append((vec, ip))
        i += 1
    return out


def addr2line(addrs):
    if not addrs:
        return []
    cmd = ["addr2line", "-f", "-C", "-e", KERNEL_ELF] + [hex(a) for a in addrs]
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, check=False).stdout
    except OSError:
        return ["??"] * len(addrs)
    lines = [l.strip() for l in out.splitlines()]
    # 每个地址两行: 函数名 / 文件:行
    res = []
    for i in range(0, len(lines) - 1, 2):
        res.append(f"{lines[i]}@{lines[i+1]}")
    return res


def canonical(addr):
    """x86-64 规范地址（本内核只用 0xffff... 高半区 / 0 低端）。"""
    top = addr >> 48
    return top == 0xFFFF or addr < (1 << 48)


def main():
    if len(sys.argv) < 2:
        print("usage: classify.py <serial> [trace]", file=sys.stderr)
        sys.exit(2)
    serial = read_text(sys.argv[1])
    trace = read_text(sys.argv[2]) if len(sys.argv) > 2 else ""

    # ① 到达 kshell = bug 未发作（无论之前有什么噪声日志）
    #    锚点用硬编码的 ##KSH_READY##（kshell> 提示符只画屏幕、不入串口），
    #    且用容撕裂匹配（KVM 多核串口交错）。
    if fuzzy_has(serial, "KSH_READY"):
        print("GREEN\treached_kshell")
        return

    # ② 取证冻结钩子 #WF#：异常入口打印后 outb(0x80,0xDB) + cli;hlt
    if "#WF#" in serial or fuzzy_has(serial, "WF#", gap=12):
        v, ip = first_exception(trace)
        sym = addr2line([ip])[0] if ip else "?"
        print(f"BUG_wf_freeze\tv={v} ip={hex(ip) if ip else '?'} {sym}")
        return

    # ③④ 合并判定：候选 IP = 异常入口（trace，按发生顺序）∪ panic 打印的各核 rip
    #    命中面优先（src/scheduler/ 交接段），其次野地址，最后才判 OTHER。
    excs = exceptions(trace)
    causes = PANIC_CAUSE_RE.findall(serial)
    rips = [int(x, 16) for x in PANIC_RIP_RE.findall(serial)]

    cands = [("exc", vec, ip) for vec, ip in excs if ip is not None]
    cands += [("panic", "?", r) for r in rips]
    if cands:
        syms = addr2line([ip for _, _, ip in cands])
        ev, face, wild = [], None, None
        for (origin, vec, ip), sym in zip(cands, syms):
            ev.append(f"{'v=' + vec if origin == 'exc' else 'panic'} "
                      f"ip={hex(ip)} {sym}")
            if face is None:
                if BUG_FUNC_PAT.search(sym):
                    face = "BUG_atomic_load"
                elif HIT_FACE_PAT.search(sym):
                    face = "BUG_sched_other"
            if wild is None:
                # 野地址：非规范 / 执行到栈或无符号数据（仅信 trace 的异常入口；
                # panic rip 只认非规范或低端地址 —— panic.elf/栈地址会 addr2line 出 ??，
                # 那是「停在 panic 处理器里」，不是野跳转）
                if not canonical(ip) or ip < 0x10000 or (
                        origin == "exc" and sym.startswith("??")):
                    wild = ip
        cause = causes[0] if causes else "?"
        if face:
            print(f"{face}\t{ev[0]}"
                  + (f" | alt: {' ; '.join(ev[1:3])}" if len(ev) > 1 else "")
                  + f" cause={cause}")
            return
        if wild is not None:
            print(f"BUG_wild_rip\t{ev[0]} cause={cause}")
            return
        print(f"OTHER_exc\t{ev[0]} cause={cause} nexc={len(excs)}")
        return

    # ⑤ 没有 IP 证据但 panic 了（格式变化）/ 什么都没有 → 留人工
    last = ""
    for line in reversed(serial.splitlines()):
        if line.strip():
            last = line[:160]
            break
    if causes:
        print(f"OTHER_panic\tcause={causes[0]} last={last}")
        return
    print(f"HANG\tlast={last}")


if __name__ == "__main__":
    main()
