#!/usr/bin/env python3
"""verify_bdev_audit.py — S5 guest audit 串口验收核对（good / mutated 共用）

用法：
  verify_bdev_audit.py --serial <run-script serial> --host-out <host audit 输出>
                       [--expect-exit 0|1] [--allow-user-fault] [--quiet]

核对项（脚本按新命令面 run/wait 解析；同时兼容旧串口里的 [uexec] 行）：
  1) SCRIPT_DONE status=OK failed=0 unknown=0 parse_err=0；
  2) 无 PANIC（默认也要求无 USER-FAULT）；
  3) run 启动 marker（[run] launched tid=...）与 wait 收尸 exit /
     termination status == expect_exit（[wait] reaped / [wait] termination）；
  4) 串口 [wait] stdout 块的 [AUDIT] 行（去掉 dump_std_file 的 [NOTICE] 记录前缀）
     与 host audit 输出的 [AUDIT] 行逐项一致（路径标签统一归一化为 <DEV>）；
  5) 只读/懒加载证据（bdevstat）：
     dirty_chunks=0、writeback_attempts/pages/bytes=0、msync_calls=0、
     fsync_calls=0；readpage_requests 远小于设备总页数
     （dev_bytes/4096，来自 [AUDIT][GEO]）。
"""
import argparse
import re
import sys


def norm_audit(lines):
    out = []
    for ln in lines:
        ln = ln.rstrip("\r")
        ln = re.sub(
            r"^(\[AUDIT\]\[I\]\[BOOT\] === RavenFS v2\.0 audit \(independent\) :) .* (===)$",
            r"\1 <DEV> \2",
            ln,
        )
        out.append(ln)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial", required=True)
    ap.add_argument("--host-out", required=True)
    ap.add_argument("--expect-exit", type=int, default=0)
    ap.add_argument("--allow-user-fault", action="store_true")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()

    raw = open(a.serial, "rb").read().decode("utf-8", "replace")
    raw = raw.replace("\r\n", "\n").replace("\r", "\n")
    host = open(a.host_out, "r", encoding="utf-8", errors="replace").read()
    fail = []
    if "\nPANIC" in raw or "PANIC:" in raw or "] PANIC" in raw:
        fail.append("PANIC present in serial")

    m = re.search(r"##SCRIPT_DONE##[^\n]*", raw)
    if not m:
        fail.append("missing ##SCRIPT_DONE##")
    else:
        done = m.group(0)
        for tok in ("status=OK", "failed=0", "unknown=0", "parse_err=0"):
            if tok not in done:
                fail.append(f"SCRIPT_DONE missing {tok}: {done}")

    # run 启动 marker：新命令面优先，兼容旧 [uexec] 串口。
    launched = re.search(r"\[run\] launched tid=(\d+)", raw)
    if launched is None:
        launched = re.search(r"\[uexec\] launched tid=(\d+)", raw)

    # 取第一次 wait stdout 块（命令执行回显；review 尾部会重复一份）。
    # 串口记录可能带 "[NOTICE] " 级别前缀，因此按无前缀正文检索并保留
    # 原有逐行去前缀逻辑。
    m_stdout = re.search(
        r"(?:\[(?:INFO|NOTICE|WARNING|ERROR)\] )?\[wait\] stdout:\r?\n", raw)
    if m_stdout is None:
        m_stdout = re.search(
            r"(?:\[(?:INFO|NOTICE|WARNING|ERROR)\] )?\[uexec\] stdout:\r?\n", raw)
    if m_stdout is None:
        fail.append("missing [wait] stdout block")
        guest_lines = []
    else:
        pos = m_stdout.end()
        out = []
        for ln in raw[pos:].splitlines():
            ln2 = ln.rstrip("\r")
            if re.match(
                r"^\[(INFO|NOTICE|WARNING|ERROR)\] "
                r"(\[wait\] (stderr:|time_bank|termination|obs|thread|reaped)|"
                r"WAIT (done|timeout)|\[run\]|\[uexec\] (stderr:|time_bank|reaped)|"
                r"\[script\]|\[cmd\])",
                ln2,
            ) \
               or re.match(r"^(\[wait\] (stderr:|time_bank|termination|obs|thread|reaped)|"
                           r"WAIT (done|timeout)|\[run\]|\[uexec\] )", ln2) \
               or ln2.startswith("=== script review") \
               or ln2.startswith("##SCRIPT_DONE##"):
                break
            if ln2.startswith("[NOTICE] "):
                ln2 = ln2[len("[NOTICE] "):]
            elif ln2.startswith("[INFO] "):
                ln2 = ln2[len("[INFO] "):]
            out.append(ln2)
        guest_lines = [ln for ln in out if ln.startswith("[AUDIT]")]

    host_lines = [ln.rstrip("\r") for ln in host.splitlines() if ln.startswith("[AUDIT]")]
    if norm_audit(host_lines) != norm_audit(guest_lines):
        fail.append("host/guest [AUDIT] lines differ")
        if not a.quiet:
            import difflib
            print("\n".join(difflib.unified_diff(
                norm_audit(host_lines), norm_audit(guest_lines),
                fromfile="host", tofile="guest")))

    if not a.allow_user_fault and "USER-FAULT" in raw:
        fail.append("USER-FAULT present in audit serial")

    if launched is None:
        fail.append("missing [run] launched tid=... line")

    reaped = re.search(r"\[wait\] reaped tid=\d+ leader=\d+ exit=(\d+)", raw)
    if reaped is None:
        reaped = re.search(r"\[uexec\] reaped tid=\d+ exit=(\d+)", raw)
    if not reaped:
        fail.append("missing [wait] reaped line")
    elif int(reaped.group(1)) != a.expect_exit:
        fail.append(f"wait exit={reaped.group(1)} want {a.expect_exit}")
    term = re.search(r"\[wait\] termination tid=\d+ kind=exited status=(\d+)", raw)
    if term is None:
        term = re.search(r"\[uexec\] termination tid=\d+ kind=exited status=(\d+)", raw)
    if not term:
        fail.append("missing [wait] termination kind=exited")
    elif int(term.group(1)) != a.expect_exit:
        fail.append(f"termination status={term.group(1)} want {a.expect_exit}")

    # bdevstat：取 wait reaped 之后的下一块快照
    counters = {}
    if reaped:
        blk = raw[reaped.start():]
        mm = re.search(r"bdevstat registered_devices=\d+(?:\n(?:\[[A-Z]+\] )?bdevstat [^\n]+)+", blk)
        if not mm:
            fail.append("missing bdevstat block after audit wait")
        else:
            counters = dict(re.findall(r"bdevstat (\w+)=(\d+)", mm.group(0)))
    for k in ("dirty_chunks", "writeback_attempts", "writeback_pages",
              "writeback_bytes", "writeback_failures", "msync_calls", "fsync_calls"):
        if counters.get(k) != "0":
            fail.append(f"bdevstat {k}={counters.get(k)} (want 0: read-only audit)")

    dev_pages = None
    mgeo = re.search(r"\[AUDIT\]\[GEO\][^\n]*dev_bytes=(\d+)", raw)
    if mgeo:
        dev_pages = (int(mgeo.group(1)) + 4095) // 4096
        rp = int(counters.get("readpage_requests", "0"))
        if dev_pages and rp >= dev_pages:
            fail.append(f"readpage_requests={rp} not << device pages={dev_pages}")
        elif dev_pages and not a.quiet:
            print(f"  lazy: readpage_requests={rp} / device_pages={dev_pages} "
                  f"({rp * 100.0 / dev_pages:.2f}%) loads={counters.get('load_requests')} "
                  f"hits={counters.get('cache_hits')} misses={counters.get('cache_misses')}")

    if fail:
        for x in fail:
            print(f"FAIL: {x}", file=sys.stderr)
        return 1
    if not a.quiet:
        print(f"OK: audit serial match host; exit={a.expect_exit}; "
              f"audit_lines={len(guest_lines)}; read_only counters clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
