#!/usr/bin/env python3
# ════════════════════════════════════════════════════════════════════════════
# mmio_asm_assert.py —— MMIO 写序列的「反汇编断言」
#
# 为什么需要它（Docs/Debug/BUG_mmio_optimized_away_draft.md §4.5 / §5.1）：
#   `-O1` 起编译器可以把 MMIO 写当普通内存写做死存储消除（DSE）、合并、重排。
#   这类错误不会让构建失败、也不会让 TCG 一定挂——单元测试抓不到，只有机器码
#   能证明。所以对关键驱动直接对 `objdump -d` 的输出断言：写还在、顺序没变、
#   循环没被折叠。跨优化档可复用（O0/O1/O2/O3 都吃同一份断言）。
#
# 用法：
#   dev_tools/mmio-asm-assert/mmio_asm_assert.py <elf-or-obj> [more...]
#       默认对每个产物跑全部断言；任一失败 → 退出码 1。
#   --skip-nvme        跳过 NVMe doorbell 断言（只测 ioapic 单 TU .o 时用）
#   --objdump PATH     指定 objdump（默认 objdump）
#   -v                 打印每条检查的命中指令
#
# 断言清单：
#   [ioapic.set_rte_raw]
#     1. 至少 2 次 window 写（mov reg,0x10(base)）与 2 次 select 写（mov reg,(base)）；
#     2. 事件序列必须是 S,W,S,W（select 先于 window，两对都在）；
#     3. 第一次 window 写之前出现 `shr $0x20`（先算/先写高 32 位）。
#   [ioapic.irq_regist]
#     4. 若函数体含 MMIO 写：同样要求 S,W,S,W；否则必须能在函数体里找到
#        set_rte_raw 的地址（委托调用路径）——找不到就失败，不静默通过。
#   [ioapic.ctor]
#     5. 至少 1 次 mask 写 `movl $0x10000,0x10(base)`；
#     6. mask 写之后存在回跳到 mask 写及其之前的 backward branch（循环未折叠）；
#     7. 循环里 select 写先于 mask 写。
#   [nvme.doorbell]（--skip-nvme 可跳过）
#     8. sq_dorbell_write 含 scale-4 的 store，且其后有 mfence。
#
# 说明：符号被内联/改名时不会静默通过——脚本按符号名找不到函数就 FAIL 并打印
# 「symbol not found」，需要人判断是改名还是被优化没了。
# ════════════════════════════════════════════════════════════════════════════
import argparse
import re
import subprocess
import sys

FUNC_HEADER = re.compile(r"^([0-9a-f]+) <(.+)>:$")
INSN = re.compile(r"^\s*([0-9a-f]+):\s+(.*)$")
RELOC = re.compile(r"^\s*([0-9a-f]+):\s+(R_X86_64_\S+)\s+(.*)$")

# 只认寄存器源（排除立即数 $0x..）：MMIO 数据来自计算，不是常量
STORE_REG = r"(?:%[a-z0-9]+)"
WIN_RE = re.compile(r"^mov[lq]?\s+" + STORE_REG + r",\s*0x10\(%([a-z0-9]+)\)$")
SEL_RE = re.compile(r"^mov[lq]?\s+" + STORE_REG + r",\s*(?:0x0)?\(%([a-z0-9]+)\)$")
MASK_RE = re.compile(r"^movl?\s+\$0x10000,\s*0x10\(%([a-z0-9]+)\)$")
SHR20_RE = re.compile(r"^shr\s+\$0x20,\s*")
BRANCH_RE = re.compile(r"^(jne|jb|jbe|ja|jae|jl|jle|jg|jge|jmp)\s+([0-9a-f]+)")
CALLISH_RE = re.compile(r"^(call|jmp)\s")

FAIL = []
PASS = []


def ok(msg, verbose_detail=""):
    PASS.append(msg)
    print("  PASS  " + msg)
    if verbose_detail:
        print("        " + verbose_detail)


def bad(msg):
    FAIL.append(msg)
    print("  FAIL  " + msg)


def disassemble(objdump, path):
    out = subprocess.run([objdump, "-d", "-C", "-r", "--no-show-raw-insn", path],
                         capture_output=True, text=True)
    if out.returncode != 0:
        sys.stderr.write(out.stderr)
        raise SystemExit("objdump failed for %s" % path)
    return out.stdout


def symbols(objdump, path):
    text = disassemble(objdump, path)
    table = {}
    for line in text.splitlines():
        m = FUNC_HEADER.match(line)
        if m:
            table.setdefault(m.group(2), int(m.group(1), 16))
    return table


def functions(objdump, path):
    """demangled name → [(addr, insn_text), ...]"""
    text = disassemble(objdump, path)
    funcs = {}
    cur = None
    for line in text.splitlines():
        m = FUNC_HEADER.match(line)
        if m:
            cur = []
            funcs[m.group(2)] = cur
            continue
        if cur is None:
            continue
        m = RELOC.match(line)
        if m:
            # 可重定位 .o 里的跨函数调用目标在指令上是 0，真名在重定位表里；
            # 把重定位当作一条伪指令挂进函数体，供「委托路径」检查使用。
            cur.append((int(m.group(1), 16),
                        "RELOC %s %s" % (m.group(2), m.group(3).strip())))
            continue
        m = INSN.match(line)
        if m:
            cur.append((int(m.group(1), 16), m.group(2).strip()))
    return funcs


def find_func(funcs, needle):
    for name, body in funcs.items():
        if needle in name:
            return name, body
    return None, None


def mmio_events(body):
    """把函数体压成 S/W 事件序列（顺序即机器码顺序）。"""
    events = []
    for addr, insn in body:
        if WIN_RE.match(insn):
            events.append(("W", addr, insn))
        elif SEL_RE.match(insn):
            events.append(("S", addr, insn))
    return events


def check_sw_sequence(label, body, verbose):
    events = mmio_events(body)
    sels = [e for e in events if e[0] == "S"]
    wins = [e for e in events if e[0] == "W"]
    if len(wins) < 2 or len(sels) < 2:
        bad("%s: 期望 ≥2 次 select + ≥2 次 window 写，实际 S=%d W=%d"
            % (label, len(sels), len(wins)))
        return False
    ok("%s: 两次 select + 两次 window 写俱在（S=%d W=%d）"
       % (label, len(sels), len(wins)))
    kinds = "".join(e[0] for e in events)
    # 允许循环/前导引起的重复，但必须包含子序列 SWSW 且没有 W 先于任何 S
    if "SWSW" not in kinds:
        bad("%s: 写序列不是 S,W,S,W（实际 %s）" % (label, kinds))
        return False
    if kinds.find("W") < kinds.find("S"):
        bad("%s: 第一个 window 写出现在 select 之前" % label)
        return False
    ok("%s: select → window 顺序保持（序列 %s）" % (label, kinds))
    if verbose:
        for e in events:
            print("        %s %016x  %s" % e)
    return True


def check_high_first(label, body):
    events = mmio_events(body)
    first_win = next((e for e in events if e[0] == "W"), None)
    if first_win is None:
        bad("%s: 找不到 window 写，无法判定 high 在前" % label)
        return
    shifted = any(SHR20_RE.match(insn) and addr < first_win[1] for addr, insn in body)
    if not shifted:
        bad("%s: 第一次 window 写之前没有 `shr $0x20`（高 32 位没有先算）" % label)
        return
    ok("%s: 第一次 window 写之前先算高 32 位（shr $0x20）" % label)


def check_irq_regist(funcs, set_rte_addr, verbose):
    name, body = find_func(funcs, "ioapic_driver::irq_regist")
    if body is None:
        bad("ioapic_driver::irq_regist: symbol not found（改名或被优化掉了？）")
        return
    events = mmio_events(body)
    if len([e for e in events if e[0] == "W"]) >= 2:
        check_sw_sequence("ioapic_driver::irq_regist", body, verbose)
        return
    # 未内联：必须能看到对 set_rte_raw 的调用/跳转目标
    if set_rte_addr is None:
        bad("ioapic_driver::irq_regist: 未内联，但 set_rte_raw 地址未知，无法验证委托路径")
        return
    needle = "0x%x" % set_rte_addr
    referenced = any(needle in insn for _addr, insn in body)
    # 可重定位 .o：目标地址是 0，符号名在 R_X86_64_* 重定位里
    reloc_ref = any(insn.startswith("RELOC") and "set_rte_raw" in insn
                    for _addr, insn in body)
    if referenced or reloc_ref:
        ok("ioapic_driver::irq_regist: 委托 set_rte_raw（%s）"
           % ("地址 " + needle if referenced else "重定位引用"))
    else:
        bad("ioapic_driver::irq_regist: 既没有内联 MMIO 写，也找不到 set_rte_raw(%s) 引用"
            % needle)


def check_ctor(funcs, verbose):
    name, body = find_func(funcs, "ioapic_driver::ioapic_driver")
    if body is None:
        bad("ioapic_driver::ioapic_driver: symbol not found（改名或被优化掉了？）")
        return
    masks = [(addr, insn) for addr, insn in body if MASK_RE.match(insn)]
    if not masks:
        bad("ioapic_driver::ioapic_driver: 找不到 mask 写 `movl $0x10000,0x10(base)`")
        return
    ok("ioapic_driver::ioapic_driver: 存在 mask 写 %d 处" % len(masks))
    mask_addr = masks[0][0]
    looped = False
    for addr, insn in body:
        m = BRANCH_RE.match(insn)
        if not m:
            continue
        target = int(m.group(2), 16)
        if addr > mask_addr and target <= mask_addr:
            looped = True
            if verbose:
                print("        loop: %016x %s → %016x" % (addr, insn, target))
            break
    if not looped:
        bad("ioapic_driver::ioapic_driver: mask 写之后没有回跳到它的 backward branch"
            "（逐引脚屏蔽循环疑似被折叠）")
        return
    ok("ioapic_driver::ioapic_driver: 逐引脚屏蔽循环保留（backward branch 覆盖 mask 写）")
    # 循环体内 select 必须先于 mask 写
    start = masks[0][0]
    sels_before = [addr for addr, insn in body
                   if SEL_RE.match(insn) and addr < start]
    if not sels_before:
        bad("ioapic_driver::ioapic_driver: mask 写之前找不到 select 写")
        return
    ok("ioapic_driver::ioapic_driver: select 写先于 mask 写")


def check_nvme(funcs):
    name, body = find_func(funcs, "NVMe_Controller::sq_dorbell_write")
    if body is None:
        bad("NVMe_Controller::sq_dorbell_write: symbol not found（改名或被优化掉了？）")
        return
    store_idx = None
    for i, (addr, insn) in enumerate(body):
        # -O2 用 scale-4 寻址；-O0 先把偏移算进寄存器，只剩 (%rdx)
        if re.match(r"^mov[lq]?\s+%[a-z0-9]+,\(%[a-z0-9]+(?:,%[a-z0-9]+,[1248])?\)$",
                    insn):
            store_idx = i
            break
    if store_idx is None:
        bad("NVMe_Controller::sq_dorbell_write: 找不到 scale-4 的 doorbell store")
        return
    if not any(insn.startswith("mfence") for _a, insn in body[store_idx + 1:]):
        bad("NVMe_Controller::sq_dorbell_write: doorbell store 之后没有 mfence")
        return
    ok("NVMe_Controller::sq_dorbell_write: doorbell store + mfence 均在")


def run_one(path, objdump, skip_nvme, verbose):
    print("== %s" % path)
    funcs = functions(objdump, path)
    syms = symbols(objdump, path)

    set_name, set_body = find_func(funcs, "ioapic_driver::set_rte_raw")
    set_addr = syms.get(set_name) if set_name else None
    if set_body is None:
        bad("ioapic_driver::set_rte_raw: symbol not found（改名或被优化掉了？）")
    else:
        if check_sw_sequence("ioapic_driver::set_rte_raw", set_body, verbose):
            check_high_first("ioapic_driver::set_rte_raw", set_body)

    check_irq_regist(funcs, set_addr, verbose)
    check_ctor(funcs, verbose)
    if not skip_nvme:
        check_nvme(funcs)


def main():
    ap = argparse.ArgumentParser(description="MMIO 写序列反汇编断言")
    ap.add_argument("elfs", nargs="+", help="kernel.elf / panic.elf / 单个 .o")
    ap.add_argument("--skip-nvme", action="store_true",
                    help="跳过 NVMe doorbell 断言（只测 ioapic 单 TU .o 时用）")
    ap.add_argument("--objdump", default="objdump")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    for path in args.elfs:
        run_one(path, args.objdump, args.skip_nvme, args.verbose)

    print("\n%d passed, %d failed" % (len(PASS), len(FAIL)))
    if FAIL:
        for msg in FAIL:
            print("  FAILED: " + msg)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
