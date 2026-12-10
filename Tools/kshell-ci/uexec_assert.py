#!/usr/bin/env python3
# ════════════════════════════════════════════════════════════════
# uexec_assert.py —— 解码 uexec 的串口 hex 记录，判用户态验收输出
#
# 背景：uexec 不直接把用户字节写串口，而是每条 desc 打成
#        [uexec]   seq= / t_us= / len= / fd= / flags= / hex len=:
#        <off>  xx xx ...  |ascii...|
#   （src/user/uexec.cpp:emit_desc）。SCRIPT 前端（UART）还会给每条
#   记录行加 [NOTICE] 之类的级别前缀。直接 grep 文本会被 16 字节/行
#   切碎，所以本工具按 hex 列重组字节，再在解码后的文本上做断言。
#
# 用法：
#   python3 Tools/kshell-ci/uexec_assert.py <serial> --profile pc
#   python3 Tools/kshell-ci/uexec_assert.py <serial> --profile smoke
#   python3 Tools/kshell-ci/uexec_assert.py --selftest
#
# 退出码：0 = PASS，1 = FAIL（断言不满足），2 = 不可读 / 无记录
# ════════════════════════════════════════════════════════════════
import argparse
import io
import os
import re
import sys
import tempfile

# 级别前缀：SCRIPT 前端 sink_record_body 会写 "[NOTICE] " / "[INFO] " ...
LEVEL_PREFIX_RE = re.compile(r"^\[[A-Z]+\] ")

# desc 头字段行（去掉级别前缀后）
SEQ_RE    = re.compile(r"^\[uexec\]\s+seq=(\d+)$")
T_US_RE   = re.compile(r"^\[uexec\]\s+t_us=(\d+)$")
LEN_RE    = re.compile(r"^\[uexec\]\s+len=(\d+)$")
FD_RE     = re.compile(r"^\[uexec\]\s+fd=(\d+)$")
FLAGS_RE  = re.compile(r"^\[uexec\]\s+flags=0x([0-9a-fA-F]+)$")
HEXHDR_RE = re.compile(r"^\[uexec\]\s+hex len=(\d+):$")

# hex dump 行：4 位偏移 + 2 空格 + 16×3 列（"xx " 或 "   "）+ " |" + 16 ascii + "|"
HEX_LINE_RE = re.compile(r"^([0-9a-fA-F]{4})  (.{48}) \|(.{16})\|$")


class Desc:
    def __init__(self, seq):
        self.seq = seq
        self.t_us = None
        self.len = None
        self.fd = None
        self.flags = None
        self.hex_len = None
        self.data = bytearray()

    def complete(self):
        return self.len is not None and len(self.data) >= self.len


def strip_level_prefix(line):
    """去掉可选级别前缀（[NOTICE] 等）；无前缀原样返回。"""
    return LEVEL_PREFIX_RE.sub("", line, count=1)


def parse_hex_line(s):
    """解析一条 dump 行 → (offset, bytes)；不合格式返回 None。"""
    m = HEX_LINE_RE.match(s)
    if not m:
        return None
    off = int(m.group(1), 16)
    zone = m.group(2)
    out = bytearray()
    for i in range(16):
        # 每列 3 字符：两个 hex 字节 + 空格；尾部补位是 3 空格
        tok = zone[i * 3:i * 3 + 2]
        if re.fullmatch(r"[0-9a-fA-F]{2}", tok):
            out.append(int(tok, 16))
        else:
            break
    return off, bytes(out)


def parse_serial(text):
    """逐行状态机，抽出所有完整 desc。返回 (descs, warnings)。"""
    descs = []
    warnings = []
    cur = None
    in_hex = False

    def finalize():
        nonlocal cur, in_hex
        if cur is not None:
            if cur.len is None:
                warnings.append("desc seq=%s 缺 len，丢弃" % cur.seq)
            elif len(cur.data) < cur.len:
                warnings.append(
                    "desc seq=%s fd=%s 数据不完整（%d/%d 字节），丢弃"
                    % (cur.seq, cur.fd, len(cur.data), cur.len))
            elif len(cur.data) > cur.len:
                warnings.append(
                    "desc seq=%s fd=%s 数据超长（%d>%d），按 len 截断"
                    % (cur.seq, cur.fd, len(cur.data), cur.len))
                del cur.data[cur.len:]
            if cur.len is not None and len(cur.data) >= cur.len:
                descs.append(cur)
        cur = None
        in_hex = False

    for raw in text.splitlines():
        line = strip_level_prefix(raw.rstrip("\r"))

        m = SEQ_RE.match(line)
        if m:
            finalize()
            cur = Desc(int(m.group(1)))
            in_hex = False
            continue

        if cur is None:
            continue

        if not in_hex:
            m = T_US_RE.match(line)
            if m:
                cur.t_us = int(m.group(1)); continue
            m = LEN_RE.match(line)
            if m:
                cur.len = int(m.group(1)); continue
            m = FD_RE.match(line)
            if m:
                cur.fd = int(m.group(1)); continue
            m = FLAGS_RE.match(line)
            if m:
                cur.flags = int(m.group(1), 16); continue
            m = HEXHDR_RE.match(line)
            if m:
                cur.hex_len = int(m.group(1)); in_hex = True
                if cur.len == 0:
                    finalize()
                continue
            # 头字段之间出现别的东西：忽略（保持状态）
            continue

        # in_hex
        parsed = parse_hex_line(line)
        if parsed is None:
            # 遇到下一条非 dump 行：本 desc 结束（后续行会另起状态）
            finalize()
            continue
        off, chunk = parsed
        if off > len(cur.data):
            warnings.append(
                "desc seq=%s 偏移跳变（off=%d, have=%d）" % (cur.seq, off, len(cur.data)))
            # 用空格填充以保持偏移语义（不可见的空洞仍会让断言失败）
            cur.data.extend(b"\x00" * (off - len(cur.data)))
        cur.data.extend(chunk)
        if cur.len is not None and len(cur.data) >= cur.len:
            finalize()

    finalize()
    return descs, warnings


def reconstruct(descs):
    """按 fd 分组，**按到达顺序**拼接（drain 顺序 == 环内写入顺序）。

    假设：同一 fd 的 desc 在串口里出现的先后，就是该环的写入顺序
    （uexec 单消费者逐条打印，一条 desc 的所有 dump 行连续）。不按 seq
    重排——多进程/多轮 uexec 时 seq 会归零，重排反而串味。
    """
    streams = {}
    for d in descs:
        if d.fd is None:
            continue
        streams.setdefault(d.fd, []).append(d)
    return streams


def decode(stream):
    """把某一 fd 的 desc 列表拼成文本（latin-1，逐字节保真）。"""
    raw = b"".join(bytes(d.data[:d.len]) for d in stream)
    return raw.decode("latin-1")


def find_lines(text, anchor_re):
    return [ln for ln in text.splitlines() if anchor_re.match(ln)]


# ────────────────────────────── profiles ──────────────────────────────

def assert_profile_pc(streams, warnings):
    reasons = []
    stdout_text = decode(streams.get(1, []))          # 用户 stdout
    stderr_text = decode(streams.get(2, []))          # 用户 stderr（仅供参考）

    if 1 not in streams:
        return False, ["没有 fd=1（stdout）记录，无法判 PC"]

    start  = find_lines(stdout_text, re.compile(r"^PC_START(\s|$)"))
    summ   = find_lines(stdout_text, re.compile(r"^PC_SUMMARY(\s|$)"))
    passed = find_lines(stdout_text, re.compile(r"^PC_PASS(\s|$)"))
    failed = find_lines(stdout_text, re.compile(r"^PC_FAIL(\s|$)"))
    full_w = find_lines(stdout_text, re.compile(r"^PC_FULL_WAIT(\s|$)"))
    empty_w = find_lines(stdout_text, re.compile(r"^PC_EMPTY_WAIT(\s|$)"))

    if len(start) != 1:
        reasons.append("PC_START 出现 %d 次（要求 1）" % len(start))
    if len(summ) != 1:
        reasons.append("PC_SUMMARY 出现 %d 次（要求 1）" % len(summ))
    if len(passed) != 1:
        reasons.append("PC_PASS 出现 %d 次（要求 1）" % len(passed))
    if failed:
        reasons.append("出现 PC_FAIL：%s" % failed[0].strip())
    if not full_w:
        reasons.append("缺 PC_FULL_WAIT（full 同步路径未走到）")
    if not empty_w:
        reasons.append("缺 PC_EMPTY_WAIT（empty 同步路径未走到）")

    if len(summ) == 1:
        fields = {}
        for key in ("produced", "consumed", "remaining", "full_waits", "empty_waits"):
            m = re.search(r"\b%s=(\d+)\b" % key, summ[0])
            if m is None:
                reasons.append("PC_SUMMARY 缺 %s=" % key)
            else:
                fields[key] = int(m.group(1))
        if len(fields) == 5:
            # PC_SUMMARY 自身字段
            if fields["produced"] - fields["consumed"] != fields["remaining"]:
                reasons.append(
                    "produced-consumed(%d) != remaining(%d)"
                    % (fields["produced"] - fields["consumed"], fields["remaining"]))
            if not (0 <= fields["remaining"] <= 5):
                reasons.append("remaining=%d 越界（要求 0..5）" % fields["remaining"])
            if fields["full_waits"] < 1:
                reasons.append("SUMMARY.full_waits=%d（要求 >=1）" % fields["full_waits"])
            if fields["empty_waits"] < 1:
                reasons.append("SUMMARY.empty_waits=%d（要求 >=1）" % fields["empty_waits"])

    # PC_C 行：seq 严格 +1、无缺口
    pc_c = find_lines(stdout_text, re.compile(r"^PC_C(\s|$)"))
    seqs = []
    for ln in pc_c:
        m = re.search(r"\bseq=(-?\d+)\b", ln)
        if m is None:
            reasons.append("PC_C 行缺 seq=：%s" % ln.strip())
            seqs = None
            break
        seqs.append(int(m.group(1)))
    if pc_c and seqs is not None:
        for prev, cur in zip(seqs, seqs[1:]):
            if cur != prev + 1:
                reasons.append("PC_C seq 不连续：%d → %d（要求 +1）" % (prev, cur))
                break
    if not pc_c:
        reasons.append("没有 PC_C 行（消费者未取到产品）")

    info = ["stdout=%dB stderr=%dB PC_C=%d" %
            (len(stdout_text), len(stderr_text), len(pc_c))]
    if not reasons:
        info.append("PC_SUMMARY %s" % (summ[0].strip() if summ else "?"))
    return (len(reasons) == 0), reasons, info


def assert_profile_smoke(streams, warnings):
    reasons = []
    stdout_text = decode(streams.get(1, []))
    if 1 not in streams:
        return False, ["没有 fd=1（stdout）记录，无法判 smoke"], []

    if re.search(r"^FS_FAIL(\s|$)", stdout_text, re.MULTILINE):
        reasons.append("出现 FS_FAIL")
    if not re.search(r"^FS_PASS(\s|$)", stdout_text, re.MULTILINE):
        reasons.append("缺 FS_PASS")

    case_re = re.compile(r"^FS_CASE\s+(\d+)\s+(PASS|FAIL)\s*$")
    seen = {}
    for ln in stdout_text.splitlines():
        m = case_re.match(ln)
        if m:
            seen.setdefault(int(m.group(1)), []).append(m.group(2))

    for n in range(1, 10):
        got = seen.get(n)
        if not got:
            reasons.append("缺 FS_CASE %d" % n)
        elif "FAIL" in got:
            reasons.append("FS_CASE %d FAIL" % n)
        elif "PASS" not in got:
            reasons.append("FS_CASE %d 非 PASS：%s" % (n, ",".join(got)))

    info = ["stdout=%dB FS_CASE 命中=%s"
            % (len(stdout_text), ",".join(str(k) for k in sorted(seen)) or "-")]
    return (len(reasons) == 0), reasons, info


PROFILES = {
    "pc": assert_profile_pc,
    "smoke": assert_profile_smoke,
}


# ────────────────────────────── driver ──────────────────────────────

def run_assert(text, profile, stream=sys.stdout):
    descs, warnings = parse_serial(text)
    print("[uexec_assert] profile=%s descs=%d" % (profile, len(descs)), file=stream)
    for w in warnings:
        print("[uexec_assert] warn: %s" % w, file=stream)

    if not descs:
        print("[uexec_assert] FAIL 没有解析到任何 [uexec] 记录", file=stream)
        return 2

    streams = reconstruct(descs)
    if not streams:
        print("[uexec_assert] FAIL 记录里没有合法 fd", file=stream)
        return 2

    for fd in sorted(streams):
        ds = streams[fd]
        print("[uexec_assert] fd=%d descs=%d bytes=%d seq=%d..%d"
              % (fd, len(ds), sum(d.len for d in ds),
                 ds[0].seq, ds[-1].seq), file=stream)
        # seq 在到达顺序上倒退 = 串口/环顺序异常（不做重排，只报错）
        prev = None
        for d in ds:
            if prev is not None and d.seq < prev:
                warnings.append("fd=%d seq 倒退：%d → %d" % (fd, prev, d.seq))
            prev = d.seq

    t_us = [d.t_us for d in descs if d.t_us is not None]
    if t_us:
        print("[uexec_assert] t_us span=%d..%d (%.3f ms)"
              % (min(t_us), max(t_us), (max(t_us) - min(t_us)) / 1000.0), file=stream)

    ok, reasons, info = PROFILES[profile](streams, warnings)
    for line in info:
        print("[uexec_assert] info: %s" % line, file=stream)
    if ok:
        print("RESULT=PASS", file=stream)
        return 0
    for r in reasons:
        print("[uexec_assert] FAIL reason: %s" % r, file=stream)
    print("RESULT=FAIL", file=stream)
    return 1


# ────────────────────────────── selftest ──────────────────────────────

def _emit_line(level, body):
    return "[%s] %s" % (level, body)


def build_desc_lines(seq, t_us, fd, flags, payload):
    """严格复刻 src/user/uexec.cpp:emit_desc 的行格式。"""
    lines = [
        _emit_line("NOTICE", "[uexec]   seq=%d" % seq),
        _emit_line("NOTICE", "[uexec]   t_us=%d" % t_us),
        _emit_line("NOTICE", "[uexec]   len=%d" % len(payload)),
        _emit_line("NOTICE", "[uexec]   fd=%d" % fd),
        _emit_line("NOTICE", "[uexec]   flags=0x%04x" % flags),
        _emit_line("NOTICE", "[uexec]   hex len=%d:" % len(payload)),
    ]
    for off in range(0, len(payload), 16):
        row = "%04x  " % off
        for i in range(16):
            if off + i < len(payload):
                row += "%02x " % payload[off + i]
            else:
                row += "   "
        row += " |"
        for i in range(16):
            if off + i < len(payload):
                b = payload[off + i]
                row += chr(b) if 0x20 <= b < 0x7f else "."
            else:
                row += " "
        row += "|"
        lines.append(_emit_line("NOTICE", row))
    return lines


def _pc_lines():
    body = [
        "PC_START buf=5 prod_ms=100 cons_ms=150 run_ms=3000",
        "PC_C seq=13 id=42 buf=[A13 A14 A15 A16] count=4/5",
        "PC_C seq=14 id=43 buf=[A14 A15 A16] count=3/5",
        "PC_FULL_WAIT count=5/5",
        "PC_C seq=15 id=44 buf=[A15 A16 A17] count=3/5",
        "PC_EMPTY_WAIT count=0/5",
        "PC_C seq=16 id=45 buf=[A16 A17] count=2/5",
        "PC_SUMMARY produced=12 consumed=8 remaining=4 full_waits=1 empty_waits=2",
        "PC_PASS",
    ]
    return ("\n".join(body) + "\n").encode("ascii")


def _smoke_lines():
    body = ["FS_CASE %d PASS" % n for n in range(1, 10)] + ["FS_PASS"]
    return ("\n".join(body) + "\n").encode("ascii")


def _make_serial(payload, extra_stderr=False):
    """造一份串口文本：把 payload 切成两条 desc（跨行切断）验证拼接。"""
    half = payload.find(b"\n") + 1
    a, b = payload[:half], payload[half:]
    out = []
    out += build_desc_lines(seq=0, t_us=1000, fd=1, flags=0, payload=a)
    if extra_stderr:
        # 干扰项：fd=2 上放一条看起来像 PC_FAIL 的文本，断言必须忽略它
        out += build_desc_lines(seq=0, t_us=1005, fd=2, flags=0,
                                payload=b"PC_FAIL this-is-stderr-and-must-be-ignored\n")
    out += build_desc_lines(seq=1, t_us=2000, fd=1, flags=0, payload=b)
    return "\n".join(out) + "\n"


def selftest():
    failures = []
    tmp = os.path.join(tempfile.gettempdir(), "uexec_assert_selftest.serial")

    cases = [
        ("pc",   _make_serial(_pc_lines(), extra_stderr=True), 0),
        ("smoke", _make_serial(_smoke_lines()), 0),
    ]
    # 负例：破坏 PC_C seq 连续性 → 必须 FAIL(1)
    bad_pc = _pc_lines().replace(b"PC_C seq=14", b"PC_C seq=99")
    cases.append(("pc", _make_serial(bad_pc, extra_stderr=True), 1))
    # 负例：漏一个 FS_CASE → 必须 FAIL(1)
    bad_smoke = _smoke_lines().replace(b"FS_CASE 7 PASS\n", b"")
    cases.append(("smoke", _make_serial(bad_smoke), 1))

    all_ok = True
    for i, (profile, text, expect) in enumerate(cases):
        # case 0 落到 /tmp 再读回，验证「文件 → 解析」整条链路；
        # 其余负例直接喂内存字符串，省 I/O。
        if i == 0:
            with open(tmp, "w", encoding="latin-1") as f:
                f.write(text)
            with open(tmp, "r", encoding="latin-1", errors="replace") as f:
                text = f.read()
        buf = io.StringIO()
        rc = run_assert(text, profile, stream=buf)
        ok = (rc == expect)
        all_ok &= ok
        print("[selftest] case %d profile=%s expect=%d got=%d %s"
              % (i, profile, expect, rc, "OK" if ok else "MISMATCH"))
        if not ok:
            failures.append(buf.getvalue())

    print("[selftest] synthetic serial: %s" % tmp)
    if all_ok:
        print("SELFTEST=PASS")
        return 0
    for f in failures:
        print(f)
    print("SELFTEST=FAIL")
    return 1


def main(argv):
    ap = argparse.ArgumentParser(
        description="解码 uexec 串口记录并判用户态验收输出")
    ap.add_argument("serial", nargs="?", help="串口日志文件")
    ap.add_argument("--profile", choices=sorted(PROFILES), default=None,
                    help="断言档位：pc（futex 主验收）或 smoke（ufutex_smoke）")
    ap.add_argument("--selftest", action="store_true",
                    help="用 /tmp 里自造的串口文本自检，退出 0 表示工具正常")
    args = ap.parse_args(argv)

    if args.selftest:
        return selftest()

    if not args.serial or not args.profile:
        ap.error("需要 <serial> 与 --profile（或使用 --selftest）")

    try:
        with open(args.serial, "r", encoding="latin-1", errors="replace") as f:
            text = f.read()
    except OSError as e:
        print("[uexec_assert] 无法读取 %s: %s" % (args.serial, e), file=sys.stderr)
        return 2

    return run_assert(text, args.profile)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
