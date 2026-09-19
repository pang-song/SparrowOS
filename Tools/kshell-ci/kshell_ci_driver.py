#!/usr/bin/env python3
# ════════════════════════════════════════════════════════════════
# kshell_ci_driver.py —— 以「魔法断点 + gdb」驱动 kshell_v2 的宿主侧脚本（骨架）
#
# 配对 guest 侧前端 include/util/kshell_v2_ci.h：
#   · 共享信箱 g_kshell_v2_ci_mailbox（符号，gdb 直接寻址）
#   · 断点锚点 kshell_v2_ci_magic_point（guest 每次取输入前命中）
#
# 用法（宿主）：
#   gdb -q \
#     -ex "target remote :1234" \
#     -ex "add-symbol-file <kernel.elf> <KImgvbase>" \
#     -ex "source Tools/kshell-ci/kshell_ci_driver.py"
#   命令来源：环境变量 KSHELL_CI_CMDS 指向一个每行一条命令的文件；缺省 ["help"]。
#
# 协议（每次 gdb stop = 一次往返）：
#   命中 magic_point → 若 out_ready 读走 out_area 并清位 → 写 in_line+in_ready
#                    （没命令了则写 in_abort）→ 自动继续。
#
# ⚠️ 骨架，未在真机/QEMU 端到端验证；字段偏移从 gdb 类型表推导（不手抄 layout）。
# ════════════════════════════════════════════════════════════════
import gdb
import struct
import os
import sys

LINE_MAX = 512
OUT_MAX  = 16384

_MB_SYM = "g_kshell_v2_ci_mailbox"
_BP_SYM = "kshell_v2_ci_magic_point"


def _type_offsets(typename):
    t = gdb.lookup_type(typename)
    off = {}
    for f in t.fields():
        if f.name:
            off[f.name] = f.bitpos // 8
    return off


class Driver:
    def __init__(self, commands):
        self.commands = list(commands)
        self.idx = 0
        self.base = int(gdb.parse_and_eval("&%s" % _MB_SYM))
        self.off = _type_offsets("kshell_v2_ci_mailbox")
        self.inf = gdb.selected_inferior()

    def rd_u32(self, name):
        raw = self.inf.read_memory(self.base + self.off[name], 4).tobytes()
        return struct.unpack("<I", raw)[0]

    def wr_u32(self, name, val):
        self.inf.write_memory(self.base + self.off[name], struct.pack("<I", val))

    def rd_bytes(self, name, n):
        return self.inf.read_memory(self.base + self.off[name], n).tobytes()

    def wr_bytes(self, name, data):
        self.inf.write_memory(self.base + self.off[name], data)

    def deliver(self):
        """一次 stop 的动作：读上一轮输出 + 写下一条输入（或 abort）。"""
        if self.rd_u32("out_ready"):
            n = self.rd_u32("out_bytes")
            cnt = self.rd_u32("out_count")
            data = self.rd_bytes("out_area", n).decode("utf-8", "replace")
            sys.stdout.write("----- kshell run output (%d recs) -----\n" % cnt)
            sys.stdout.write(data)
            if not data.endswith("\n"):
                sys.stdout.write("\n")
            sys.stdout.flush()
            self.wr_u32("out_ready", 0)

        if self.idx < len(self.commands):
            cmd = self.commands[self.idx]
            self.idx += 1
            line = cmd.encode("utf-8")[: LINE_MAX - 1] + b"\x00"
            self.wr_bytes("in_line", line)
            self.wr_u32("in_ready", 1)
            sys.stdout.write(">>> %s\n" % cmd)
        else:
            self.wr_u32("in_abort", 1)
            sys.stdout.write(">>> <abort>\n")
        sys.stdout.flush()


class CiStop(gdb.Breakpoint):
    def __init__(self, drv):
        super().__init__(_BP_SYM, internal=True)
        self.drv = drv

    def stop(self):
        self.drv.deliver()
        return False   # 不停给用户；自动继续


def _read_cmds(path):
    if not path or not os.path.exists(path):
        return []
    with open(path, "r", encoding="utf-8") as f:
        return [ln.rstrip("\n") for ln in f if ln.strip()]


def kshell_ci_start(commands=None):
    if commands is None:
        commands = _read_cmds(os.environ.get("KSHELL_CI_CMDS", ""))
    if not commands:
        commands = ["help"]
    CiStop(Driver(commands))
    gdb.write("[kshell-ci] breakpoint armed at %s; continuing.\n" % _BP_SYM)
    gdb.execute("continue")


# 被 gdb `source` 时直接开跑
kshell_ci_start()
