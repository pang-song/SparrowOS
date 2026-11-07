#!/usr/bin/env python3
"""
m1_parse.py — rfs_trimmed M1/M2 黑盒用例清单的「命令生成 + 断言判定」工具。

清单格式（.cmds，由 rfs_m1_blackbox.sh 使用）：

    # 注释（不发给 guest）
    @case M1-A1  干净启动枚举
    @cmd  rfs_trimmed list
    @has  win=nvme4n1 whole lbs=4096 lbas=2097152 mounted=-
    @not  some text that must not appear
    @regex   rfs_trimmed mount: ok letter=A .*lbs=4096
    @notregex mounted=[A-Z]
    @volcount 3                 # 最后一个 "rfs_trimmed vol: mounts=N"
    @volrows  3                 # "rfs_trimmed vol: X win=..." 行数
    @pin      5 1               # 最后一次 nvme list 里 ctrl=5 的 pin 列
    @state    5 READY           # 最后一次 nvme list 里 ctrl=5 的 state 列
    @snapshotpin 5              # 记住当前 pin（后续 @pinsame 比较）
    @pinsame  5                 # pin 与最近一次 snapshot 相同（零副作用断言）

判定只读 gdb.log 里 `----- kshell run output (N recs) -----` 块；块按驱动打印的
`>>> <cmd>` 顺序归属到命令，再按 @case 里 @cmd 的顺序合并成该用例的输出。
"""

import argparse
import os
import re
import sys

CASE_RE = re.compile(r"^@case\s+(\S+)\s*(.*)$")
# 真实 `nvme list` 行带 klog 前缀（且当前实现打印了双层 [INFO]）：
#   [INFO] 4    0000:00:06.0  READY         7/7   1   1    0xc000008000  0xffff...
# 字段：idx BDF state sq/cq ns pin bar0(pa) bar0(va)
NVME_ROW_RE = re.compile(
    r"^\s*(?:\[[A-Z]+\]\s*)*(\d+)\s+"
    r"[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-9a-fA-F]"
    r"\s+(\S+)\s+\d+/\s*\d+\s+\d+\s+(\d+)\s+0x")
VOLCOUNT_RE = re.compile(r"rfs_trimmed vol: mounts=(\d+)")
VOLROW_RE = re.compile(r"rfs_trimmed vol: [A-Z] win=")


class Case:
    def __init__(self, cid, desc):
        self.cid = cid
        self.desc = desc
        self.cmds = []
        self.asserts = []      # (kind, arg)


def load_manifest(path):
    cases = []
    cur = None
    with open(path, "r", encoding="utf-8") as f:
        for raw in f:
            line = raw.rstrip("\n")
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            m = CASE_RE.match(s)
            if m:
                cur = Case(m.group(1), m.group(2).strip())
                cases.append(cur)
                continue
            if cur is None:
                raise SystemExit("%s: 首个有效行必须是 @case：%s" % (path, s))
            if s.startswith("@cmd "):
                cur.cmds.append(s[5:].strip())
            elif s.startswith("@"):
                parts = s[1:].split(None, 1)
                cur.asserts.append((parts[0], parts[1].strip() if len(parts) > 1 else ""))
            else:
                raise SystemExit("%s: 无法解析的行：%s" % (path, s))
    if not cases:
        raise SystemExit("%s: 没有 @case" % path)
    for c in cases:
        if not c.cmds:
            raise SystemExit("%s: %s 没有 @cmd" % (path, c.cid))
    return cases


def gen_driver(cases, path):
    n = 0
    with open(path, "w", encoding="utf-8") as f:
        for c in cases:
            for cmd in c.cmds:
                f.write(cmd + "\n")
                n += 1
        f.write("exit\n")
    return n


def parse_blocks(log_path):
    """返回 blocks[i] = 第 i 条真实命令（驱动 >>> 行顺序）的输出文本。"""
    blocks = []
    cur = -1
    inblock = False
    buf = []

    def flush():
        nonlocal inblock, buf
        if inblock and cur >= 0:
            blocks[cur] += "\n".join(buf)
            if blocks[cur] and not blocks[cur].endswith("\n"):
                blocks[cur] += "\n"
        inblock = False
        buf = []

    with open(log_path, "r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\n")
            if line.startswith("----- kshell run output"):
                flush()
                inblock = True
                continue
            if line.startswith(">>> "):
                flush()
                tok = line[4:].strip()
                if tok.startswith("<") or tok.startswith("["):
                    continue          # <confirm> / <abort> / [monitor] 不是 guest 命令
                cur = len(blocks)
                blocks.append("")
                continue
            if inblock:
                buf.append(line)
    flush()
    return blocks


def nvme_rows(text):
    rows = {}
    for line in text.splitlines():
        m = NVME_ROW_RE.match(line)
        if m:
            rows[int(m.group(1))] = (m.group(2), int(m.group(3)))
    return rows


def related_lines(text, needle):
    """失败时挑几行可能相关的输出，便于报告里给「实际观测行」。"""
    words = sorted((w for w in re.split(r"[^A-Za-z0-9_:.=%-]+", needle) if len(w) >= 4),
                   key=len, reverse=True)
    picked = []
    for line in text.splitlines():
        if not line.strip():
            continue
        if any(w in line for w in words[:3]):
            picked.append(line)
        if len(picked) >= 3:
            break
    return picked


def eval_case(case, text, boot_state, outdir):
    fails = []
    rows = {}

    def observed(ctrl):
        r = nvme_rows(text)
        if ctrl not in r:
            return None
        return r[ctrl]

    for kind, arg in case.asserts:
        if kind == "has":
            if arg not in text:
                fails.append("@has 未出现：%r" % arg)
        elif kind == "not":
            if arg in text:
                fails.append("@not 却出现了：%r" % arg)
        elif kind == "regex":
            if not re.search(arg, text):
                fails.append("@regex 未匹配：%r" % arg)
        elif kind == "notregex":
            if re.search(arg, text):
                fails.append("@notregex 却匹配：%r" % arg)
        elif kind == "volcount":
            vals = VOLCOUNT_RE.findall(text)
            got = int(vals[-1]) if vals else None
            if got != int(arg):
                fails.append("@volcount 期望 %s，实际 %s" % (arg, got))
        elif kind == "volrows":
            got = len(VOLROW_RE.findall(text))
            if got != int(arg):
                fails.append("@volrows 期望 %s，实际 %s" % (arg, got))
        elif kind in ("pin", "state"):
            if len(arg.split()) != 2:
                fails.append("@%s 参数须为 '<ctrl> <value>'" % kind)
                continue
            ctrl_s, want = arg.split()
            ctrl = int(ctrl_s)
            r = observed(ctrl)
            if r is None:
                fails.append("找不到 nvme list 里 ctrl=%d 的行" % ctrl)
                continue
            state, pin = r
            boot_state.setdefault("pin", {})[ctrl] = pin
            boot_state.setdefault("state", {})[ctrl] = state
            if kind == "pin":
                if pin != int(want):
                    fails.append("ctrl=%d pin 期望 %s，实际 %d" % (ctrl, want, pin))
            else:
                if state != want:
                    fails.append("ctrl=%d state 期望 %s，实际 %s" % (ctrl, want, state))
        elif kind == "snapshotpin":
            ctrl = int(arg)
            r = observed(ctrl)
            if r is None:
                fails.append("snapshotpin：找不到 ctrl=%d 行" % ctrl)
                continue
            boot_state.setdefault("pin", {})[ctrl] = r[1]
            boot_state.setdefault("snap", {})[ctrl] = r[1]
        elif kind == "pinsame":
            ctrl = int(arg)
            r = observed(ctrl)
            if r is None:
                fails.append("pinsame：找不到 ctrl=%d 行" % ctrl)
                continue
            if ctrl not in boot_state.get("snap", {}):
                fails.append("pinsame：ctrl=%d 没有 snapshot" % ctrl)
                continue
            if r[1] != boot_state["snap"][ctrl]:
                fails.append("ctrl=%d pin 变化：snapshot=%d，现在 %d"
                             % (ctrl, boot_state["snap"][ctrl], r[1]))
            boot_state["pin"][ctrl] = r[1]
        else:
            fails.append("未知断言 @%s" % kind)
            continue

        # pin/state 每个用例都刷新一次，供后续 snapshot 使用
        for ctrl, (state, pin) in nvme_rows(text).items():
            boot_state.setdefault("pin", {})[ctrl] = pin
            boot_state.setdefault("state", {})[ctrl] = state

    return fails


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gen-driver", nargs=2, metavar=("MANIFEST", "OUT"))
    ap.add_argument("--check", nargs=3, metavar=("MANIFEST", "GDB_LOG", "OUTDIR"))
    a = ap.parse_args()

    if a.gen_driver:
        cases = load_manifest(a.gen_driver[0])
        n = gen_driver(cases, a.gen_driver[1])
        print("[parse] %d 条命令 -> %s" % (n, a.gen_driver[1]))
        return 0

    if not a.check:
        ap.error("需要 --gen-driver 或 --check")

    manifest, log_path, outdir = a.check
    cases = load_manifest(manifest)
    blocks = parse_blocks(log_path)

    boot_state = {}
    results = []
    idx = 0
    for c in cases:
        ids = list(range(idx, idx + len(c.cmds)))
        idx += len(c.cmds)
        parts = []
        missing = [i for i in ids if i >= len(blocks)]
        for i in ids:
            if i < len(blocks):
                parts.append(blocks[i])
        text = "".join(parts)

        outfile = os.path.join(outdir, "case-%s.out" % c.cid)
        with open(outfile, "w", encoding="utf-8") as f:
            f.write(text)

        if missing:
            fails = ["缺少输出：命令 #%s 没有产生 kshell 输出块（启动失败/提前终止？）"
                     % ",".join(str(i) for i in missing)]
            # 缺失的块不能参与后续断言，避免误判为「值变了」
            results.append((c.cid, c.desc, fails, text, outfile))
            continue

        fails = eval_case(c, text, boot_state, outdir)
        results.append((c.cid, c.desc, fails, text, outfile))

    npass = 0
    for cid, desc, fails, text, outfile in results:
        if fails:
            first = fails[0]
            extra = (" (+%d more)" % (len(fails) - 1)) if len(fails) > 1 else ""
            hint = related_lines(text, first)
            hint_s = (" | 相关行: " + " || ".join(h.strip() for h in hint)) if hint else ""
            print("FAIL %s %s\n     断言: %s%s\n     详情: %s%s"
                  % (cid, desc, first, extra, outfile, hint_s))
        else:
            npass += 1
            print("PASS %s %s" % (cid, desc))

    print("RFS PASS %d/%d" % (npass, len(results)))
    return 0 if npass == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
