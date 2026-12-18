#!/usr/bin/env python3
# ════════════════════════════════════════════════════════════════
# kshell_ci_driver.py —— kshell_v2「魔法断点 + gdb」宿主驱动（STOP 事件驱动）
#
# 配对 guest 侧前端 include/shell/kshell_v2_ci.h：
#   · 共享信箱【指针】g_kshell_v2_ci_mailbox（gdb 读符号得指针，再按结构体偏移访问）
#     ↳ 该符号现在是指针，不再是信箱对象：信箱由 guest 在 CI 前端获选时才分配。
#       指针为 0 = 信箱未分配 → 明确报错，绝不按偏移读 0 地址。
#   · 魔法断点 = guest 写 outb(0xDB, 0x80) → 打过补丁的 QEMU vm_stop(RUN_STATE_DEBUG)
#   · 故【不再是】在某符号上下断点 —— 而是监听 gdb 的 STOP 事件（vm_stop 会让 gdb 停）
#
# 用法（宿主，建议 QEMU 用 -s -S 起，先停再由此脚本放行）：
#   gdb -q \
#     -ex "target remote :1234" \
#     -ex "add-symbol-file <kernel.elf> 0xFFFF800000000000" \
#     -ex "source dev_tools/kshell-ci/kshell_ci_driver.py"
#   命令来源：环境变量 KSHELL_CI_CMDS 指向"每行一条命令"的文件；缺省 ["help"]。
#   危险命令确认策略：环境变量 KSHELL_CI_CONFIRM = yes|no（缺省 no，安全优先）。
#
# 每次 STOP 的动作（读 req_kind 区分两类请求）：
#   · 先读走上一轮输出（out_ready）
#   · req_kind==CONFIRM(1) → 回写 "yes"/"no"（按 KSHELL_CI_CONFIRM）—— 危险命令问询
#   · req_kind==INPUT(0)   → 写下一条队列命令；没命令了则写 in_abort
#   · 自动继续
#
# ⚠️ 骨架/未端到端验证。STOP 检测走 gdb 事件（若某 QEMU/accel 下 gdb 收不到 vm_stop，
#    备选是走 QMP 的 STOP 事件，见 dev_tools/tcg-trace/qmp-wait-stop.py 的路子）。
# ════════════════════════════════════════════════════════════════
import gdb
import struct
import os
import sys
import socket
import time

LINE_MAX = 512
_MB_SYM = "g_kshell_v2_ci_mailbox"
_MB_STRUCT = "kshell_v2_ci_mailbox"

# 与 guest kshell_v2_ci.h 的 KSHELL_CI_REQ_* 一致
REQ_INPUT = 0
REQ_CONFIRM = 1


class MailboxUnavailable(RuntimeError):
    """信箱指针不可用（符号读不到 / 为 0 = guest 尚未分配）。"""


def _type_offsets(typename):
    t = gdb.lookup_type(typename)
    return {f.name: f.bitpos // 8 for f in t.fields() if f.name}


class Driver:
    def __init__(self, commands):
        self.commands = list(commands)
        self.idx = 0
        # 注意：不再缓存基址。符号是指针，且 guest 可能在本驱动 source 之后才分配，
        # 故每次 STOP 都经 _refresh_base() 重新读一次指针值。
        self.base = None
        self.off = _type_offsets(_MB_STRUCT)
        self.inf = gdb.selected_inferior()
        # 危险命令确认策略（缺省 no，安全优先）
        self.confirm_ans = (os.environ.get("KSHELL_CI_CONFIRM", "no").strip().lower() or "no")

    def _refresh_base(self):
        """读 g_kshell_v2_ci_mailbox（指针）当前值，作为本轮信箱基址。

        符号类型是 `kshell_v2_ci_mailbox *`；parse_and_eval 直接求符号值即指针值，
        再 cast 成整数地址。为 0 表示 guest 尚未分配信箱（CI 前端未获选 / 分配失败），
        此时必须报错，而不是拿 0 当地址去读结构体字段。
        """
        try:
            val = gdb.parse_and_eval(_MB_SYM)
        except gdb.error as e:
            raise MailboxUnavailable("cannot evaluate %s: %s" % (_MB_SYM, e)) from e
        try:
            base = int(val.cast(gdb.lookup_type("unsigned long long")))
        except gdb.error as e:
            raise MailboxUnavailable("cannot convert %s to an address: %s"
                                     % (_MB_SYM, e)) from e
        if base == 0:
            raise MailboxUnavailable(
                "%s == 0: mailbox not allocated (CI frontend not selected / alloc failed)"
                % _MB_SYM)
        self.base = base

    def rd_u32(self, name):
        return struct.unpack("<I", self.inf.read_memory(self.base + self.off[name], 4).tobytes())[0]

    def wr_u32(self, name, val):
        self.inf.write_memory(self.base + self.off[name], struct.pack("<I", val))

    def rd_bytes(self, name, n):
        # ⚠️ n==0 时必须兜底：gdb 的 read_memory(addr, 0) 会抛
        #    ValueError("Argument 'count' should be greater than zero")，
        #    在 STOP 处理里一抛就掀翻整个驱动会话。
        #    空切片（out_bytes==0）会出现在：被拒的 DANGEROUS 命令、未知命令——
        #    guest 的 emit_one_run 对空 run 也照样置 out_ready=1。
        if n <= 0:
            return b""
        return self.inf.read_memory(self.base + self.off[name], n).tobytes()

    def wr_bytes(self, name, data):
        self.inf.write_memory(self.base + self.off[name], data)

    def _monitor_send(self, line):
        """向 QEMU monitor(unix socket, HMP) 发一条命令（如 sendkey a）。
        仅发不等回复（sendall 小数据即刻返回）；monitor 侧异步执行。
        路径：环境变量 KSHELL_CI_MONITOR（缺省 $KSHELL_CI_WORK/qmp.sock）。"""
        path = os.environ.get("KSHELL_CI_MONITOR")
        if not path:
            work = os.environ.get("KSHELL_CI_WORK", "/tmp/kshell-ci")
            path = os.path.join(work, "qmp.sock")
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(2.0)
        try:
            s.connect(path)
            s.sendall((line + "\n").encode("utf-8"))
        finally:
            s.close()

    def _put_line(self, s):
        self.wr_bytes("in_line", s.encode("utf-8")[: LINE_MAX - 1] + b"\x00")
        self.wr_u32("in_ready", 1)

    def deliver(self):
        """一次 STOP 的动作：读上一轮输出 + 按 req_kind 回写（命令 / 确认 / abort）。"""
        self._refresh_base()   # 先解析指针；为空直接抛 MailboxUnavailable
        req = self.rd_u32("req_kind")

        # 1) 读走上一轮输出（若有）
        if self.rd_u32("out_ready"):
            n = self.rd_u32("out_bytes")
            cnt = self.rd_u32("out_count")
            data = self.rd_bytes("out_area", n).decode("utf-8", "replace")
            sys.stdout.write("----- kshell run output (%d recs) -----\n" % cnt)
            sys.stdout.write(data)
            if not data.endswith("\n"):
                sys.stdout.write("\n")
            self.wr_u32("out_ready", 0)

        # 2) 按请求类型回写
        if req == REQ_CONFIRM:
            self._put_line(self.confirm_ans)          # 危险命令：只答 yes/no
            sys.stdout.write(">>> <confirm> %s\n" % self.confirm_ans)
        else:
            # 先消费所有宿主侧效果行（@sendkey ... 等），再投下一条真命令
            while self.idx < len(self.commands) and self.commands[self.idx].startswith("@"):
                mon = self.commands[self.idx][1:].strip()
                self.idx += 1
                try:
                    self._monitor_send(mon)
                    sys.stdout.write(">>> [monitor] %s\n" % mon)
                except Exception as e:  # noqa: BLE001
                    sys.stdout.write(">>> [monitor] FAILED %s: %s\n" % (mon, e))
                sys.stdout.flush()
                time.sleep(0.2)
            if self.idx < len(self.commands):
                cmd = self.commands[self.idx]
                self.idx += 1
                self._put_line(cmd)                    # 普通取行：投下一条命令
                sys.stdout.write(">>> %s\n" % cmd)
            else:
                self.wr_u32("in_abort", 1)             # 队列空 → 请求终止
                sys.stdout.write(">>> <abort>\n")
        sys.stdout.flush()


def _read_cmds(path):
    if not path or not os.path.exists(path):
        return []
    with open(path, "r", encoding="utf-8") as f:
        return [ln.rstrip("\n") for ln in f if ln.strip()]


_DRV = None


def _on_stop(event):
    if _DRV is None:
        return
    try:
        _DRV.deliver()
    except MailboxUnavailable as e:
        # 不静默读 0、也不继续空转：把 STOP 留给人工处理。
        gdb.write("[kshell-ci] ERROR: %s\n"
                  "  -> guest stopped; NOT continuing. Check kshell.frontend / "
                  "CI frontend selection, then inspect manually.\n" % e)
        return
    gdb.post_event(lambda: gdb.execute("continue"))   # 自动继续


def kshell_ci_start(commands=None):
    global _DRV
    if commands is None:
        commands = _read_cmds(os.environ.get("KSHELL_CI_CMDS", ""))
    if not commands:
        commands = ["help"]
    _DRV = Driver(commands)
    gdb.events.stop.connect(_on_stop)
    gdb.write("[kshell-ci] armed (STOP-event driven), confirm=%s; continuing.\n"
              % _DRV.confirm_ans)
    gdb.execute("continue")


# 被 gdb `source` 时直接开跑
kshell_ci_start()
