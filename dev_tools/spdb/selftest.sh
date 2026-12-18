#!/usr/bin/env bash
# =============================================================================
# selftest.sh —— spdbd + spdb-emu 自测（不需要内核 / root / 网卡）
#
# 拓扑（全部走 TCP loopback，daemon 用 qemu-listen 后端）：
#
#   spdb-emu --link qemu:127.0.0.1:PORT  <──L2──>  spdbd --link qemu-listen:...
#        （模拟 SUT）                                    │ JSON Lines
#                                                       └── spdb-run / spdb-status
#
# 覆盖（与 tester 草案 T1–T3 对应）：
#   1. 握手：hello → 回显 nonce → session ready
#   2. 一轮 5 条日志：run_begin → log × 3 帧 → run_end，对账 records/frames
#   3. 缺口注入：--drop-frame 2 → gap 上报；--strict 退出 6，非 strict 退出 0
#   4. busy 转发：SUT 回 busy → CLI 退出 5；之后仍可继续执行下一轮
#
# 用法：
#   dev_tools/spdb/selftest.sh
#   BIN_DIR=/tmp/build-spdb dev_tools/spdb/selftest.sh
#
# 末行：RESULT=PASS|FAIL
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ -z "${BIN_DIR:-}" ]; then
  for d in "$SELF_DIR/../../build-spdb" /tmp/build-spdb; do
    if [ -x "$d/spdbd" ]; then BIN_DIR="$d"; break; fi
  done
fi
BIN_DIR="${BIN_DIR:-/tmp/build-spdb}"

for t in spdbd spdb-run spdb-tail spdb-status spdb-emu; do
  [ -x "$BIN_DIR/$t" ] || {
    echo "missing $BIN_DIR/$t" >&2
    echo "先构建：cmake -S dev_tools/spdb -B /tmp/build-spdb && cmake --build /tmp/build-spdb -j" >&2
    exit 2
  }
done

TMP="$(mktemp -d /tmp/spdb-selftest.XXXXXX)"
PIDS=()
FAILED=0

cleanup() {
  for p in "${PIDS[@]:-}"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null
  done
  for p in "${PIDS[@]:-}"; do
    [ -n "$p" ] && wait "$p" 2>/dev/null
  done
  rm -rf "$TMP"
}
trap cleanup EXIT

fail() {
  echo "FAIL: $*" >&2
  echo "── artifacts in $TMP ──" >&2
  for f in "$TMP"/*.log; do
    [ -f "$f" ] || continue
    echo "--- $f ---" >&2
    tail -30 "$f" >&2
  done
  FAILED=1
  echo "RESULT=FAIL"
  exit 1
}

free_port() {
  python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()'
}

# start_phase <name> [emu args...] -> sets PORT SOCK DPID EPID
start_phase() {
  local name="$1"; shift
  PORT="$(free_port)"
  SOCK="$TMP/$name.sock"
  "$BIN_DIR/spdbd" --link "qemu-listen:127.0.0.1:$PORT" \
      --src-mac 52:54:00:00:00:02 --sock "$SOCK" \
      --accept-timeout-ms 1000 --accept-retries 2 \
      > "$TMP/$name.spdbd.log" 2>&1 &
  DPID=$!
  PIDS+=("$DPID")

  for _ in $(seq 1 100); do
    grep -q LISTENING "$TMP/$name.spdbd.log" 2>/dev/null && break
    sleep 0.05
  done
  grep -q LISTENING "$TMP/$name.spdbd.log" 2>/dev/null || fail "$name: daemon did not print LISTENING"

  "$BIN_DIR/spdb-emu" --link "qemu:127.0.0.1:$PORT" \
      --peer-mac 52:54:00:00:00:02 --mac 52:54:00:12:34:56 \
      --timeout 30 "$@" > "$TMP/$name.emu.log" 2>&1 &
  EPID=$!
  PIDS+=("$EPID")

  for _ in $(seq 1 200); do
    if "$BIN_DIR/spdb-status" --sock "$SOCK" --json 2>/dev/null | grep -q '"state":"ready"'; then
      return 0
    fi
    sleep 0.05
  done
  fail "$name: session did not become ready"
}

# ── 阶段 1：握手 + 一轮 5 条日志 ────────────────────────────────
echo "── phase 1: handshake + 5 records ──"
start_phase p1 --logs 5 --records-per-frame 2

"$BIN_DIR/spdb-run" --sock "$SOCK" --quiet meminfo \
    > "$TMP/p1.out" 2> "$TMP/p1.err"
RC=$?
[ "$RC" -eq 0 ] || fail "p1: spdb-run exit $RC, stderr: $(cat "$TMP/p1.err")"

LINES=$(wc -l < "$TMP/p1.out")
[ "$LINES" -eq 5 ] || fail "p1: expected 5 records, got $LINES"
awk -F'\t' 'NF != 4 { bad = 1 } END { exit bad }' "$TMP/p1.out" \
    || fail "p1: stdout is not 4 tab-separated columns"

# 第二轮：同一会话里直接再发一条（不重新握手），验证 daemon 会话常驻。
"$BIN_DIR/spdb-run" --sock "$SOCK" --quiet meminfo \
    > "$TMP/p1b.out" 2> "$TMP/p1b.err" \
    || fail "p1b: second run in same session failed"
[ "$(wc -l < "$TMP/p1b.out")" -eq 5 ] || fail "p1b: expected 5 records"

"$BIN_DIR/spdb-status" --sock "$SOCK" --json > "$TMP/p1.status"
grep -q '"state":"ready"' "$TMP/p1.status" || fail "p1: session not ready"
grep -q '"rx":0' "$TMP/p1.status" && fail "p1: daemon received no frames"

# ── 阶段 2：缺口注入 ────────────────────────────────────────────
echo "── phase 2: gap injection ──"
start_phase p2 --logs 5 --records-per-frame 2 --drop-frame 2

"$BIN_DIR/spdb-run" --sock "$SOCK" meminfo > "$TMP/p2.out" 2> "$TMP/p2.err"
RC=$?
[ "$RC" -eq 0 ] || fail "p2: non-strict gap should exit 0, got $RC"
grep -q 'gap:' "$TMP/p2.err" || fail "p2: stderr missing gap line"
grep -q 'missing_frames=2' "$TMP/p2.err" || fail "p2: gap did not report frame 2"
# 5 条记录按每帧 2 条打包：帧 1={0,1}、帧 2={2,3}、帧 3={4}。
# 丢掉帧 2 = 少 2 条记录，所以对账是 records=3/5。
grep -q 'records=3/5' "$TMP/p2.err" || fail "p2: record reconciliation wrong"
[ "$(wc -l < "$TMP/p2.out")" -eq 3 ] || fail "p2: expected 3 delivered records"

"$BIN_DIR/spdb-run" --sock "$SOCK" --strict meminfo \
    > "$TMP/p2b.out" 2> "$TMP/p2b.err"
RC=$?
[ "$RC" -eq 6 ] || fail "p2b: --strict gap should exit 6, got $RC"

# ── 阶段 3：busy 转发 ───────────────────────────────────────────
echo "── phase 3: busy forwarding ──"
start_phase p3 --logs 3 --records-per-frame 2 --busy-once

"$BIN_DIR/spdb-run" --sock "$SOCK" meminfo > "$TMP/p3.out" 2> "$TMP/p3.err"
RC=$?
[ "$RC" -eq 5 ] || fail "p3: busy should exit 5, got $RC"
grep -q 'busy' "$TMP/p3.err" || fail "p3: stderr missing busy"
[ "$(wc -l < "$TMP/p3.out")" -eq 0 ] || fail "p3: busy round printed records"

# busy 之后同一会话应能继续执行（daemon 回到 READY）。
"$BIN_DIR/spdb-run" --sock "$SOCK" --quiet meminfo \
    > "$TMP/p3b.out" 2> "$TMP/p3b.err"
RC=$?
[ "$RC" -eq 0 ] || fail "p3b: run after busy exit $RC"
[ "$(wc -l < "$TMP/p3b.out")" -eq 3 ] || fail "p3b: expected 3 records"

# ── 阶段 4：run_end.status != 0 → 退出 1 ────────────────────────
echo "── phase 4: run status passthrough ──"
start_phase p4 --logs 1 --run-status 1

"$BIN_DIR/spdb-run" --sock "$SOCK" meminfo > "$TMP/p4.out" 2> "$TMP/p4.err"
RC=$?
[ "$RC" -eq 1 ] || fail "p4: status!=0 should exit 1, got $RC"
grep -q 'status=unknown_cmd' "$TMP/p4.err" || fail "p4: summary missing status name"

# ── 阶段 5：confirm 仲裁 ───────────────────────────────────────
# SUT 发 confirm_req；--confirm=yes 时 daemon 直接批准；默认 ask + 非 tty
# 时 CLI 回 no（sudo 式），本轮以 confirm_denied(1) 退出。
echo "── phase 5: confirm arbitration ──"
start_phase p5 --logs 2 --records-per-frame 1 --confirm danger

"$BIN_DIR/spdb-run" --sock "$SOCK" --confirm=yes --quiet danger \
    > "$TMP/p5.out" 2> "$TMP/p5.err"
RC=$?
[ "$RC" -eq 0 ] || fail "p5: --confirm=yes should exit 0, got $RC"
grep -q 'confirm_rsp yes=1' "$TMP/p5.emu.log" || fail "p5: SUT did not receive yes=1"

"$BIN_DIR/spdb-run" --sock "$SOCK" --quiet danger \
    > "$TMP/p5b.out" 2> "$TMP/p5b.err"
RC=$?
[ "$RC" -eq 1 ] || fail "p5b: non-tty ask should be denied (exit 1), got $RC"
grep -q 'confirm_rsp yes=0' "$TMP/p5.emu.log" || fail "p5b: SUT did not receive yes=0"

# ── 阶段 6：bye 是正常收摊，不是本轮错误（草案 §6）───────────────
# kshell 的 exit 是主循环内建，break 在 execute 之前：SUT 不会发 run_begin /
# run_end，只发 bye。spdb-run 必须退出 0，而不是 error=sut_bye(7)。
echo "── phase 6a: bye during run (exit builtin) ──"
start_phase p6 --bye-on-cmd

"$BIN_DIR/spdb-run" --sock "$SOCK" quit > "$TMP/p6.out" 2> "$TMP/p6.err"
RC=$?
[ "$RC" -eq 0 ] || fail "p6: bye during run should exit 0, got $RC: $(cat "$TMP/p6.err")"
grep -q 'bye reason=exit' "$TMP/p6.err" || fail "p6: stderr missing bye reason"
[ "$(wc -l < "$TMP/p6.out")" -eq 0 ] || fail "p6: exit round printed records"
grep -q '"state":"listen"' <("$BIN_DIR/spdb-status" --sock "$SOCK" --json) \
    || fail "p6: daemon did not return to LISTEN after bye"

echo "── phase 6b: bye after a normal run_end ──"
start_phase p6b --logs 3 --records-per-frame 1 --bye-after-end

"$BIN_DIR/spdb-run" --sock "$SOCK" --quiet meminfo \
    > "$TMP/p6b.out" 2> "$TMP/p6b.err"
RC=$?
[ "$RC" -eq 0 ] || fail "p6b: run before bye exit $RC"
[ "$(wc -l < "$TMP/p6b.out")" -eq 3 ] || fail "p6b: expected 3 records before bye"

# ── 阶段 7：观察者 spdb-tail（草案 §5.2）──────────────────────────
# 默认看全部轮次 / 全部级别；不占执行位、不参与 confirm：执行者两轮都必须
# 照常 0 退出、各 5 条记录。--run-seq 过滤只影响观察者自己的 stdout。
echo "── phase 7: observer tail ──"
start_phase p7 --logs 5 --records-per-frame 2 --levels 1,3,4

"$BIN_DIR/spdb-tail" --sock "$SOCK" > "$TMP/p7.tail" 2> "$TMP/p7.tail.err" &
TPID=$!
PIDS+=("$TPID")
sleep 0.3

"$BIN_DIR/spdb-run" --sock "$SOCK" --quiet meminfo \
    > "$TMP/p7a.out" 2> "$TMP/p7a.err" || fail "p7: run 1 with observer attached failed"
[ "$(wc -l < "$TMP/p7a.out")" -eq 5 ] || fail "p7: observer disturbed run 1"

# 只看第二轮（run_seq=2）；启动得比第二轮早，所以能完整覆盖它。
"$BIN_DIR/spdb-tail" --sock "$SOCK" --run-seq 2 > "$TMP/p7f.out" 2> "$TMP/p7f.err" &
FPID=$!
PIDS+=("$FPID")
sleep 0.2

"$BIN_DIR/spdb-run" --sock "$SOCK" --quiet meminfo \
    > "$TMP/p7b.out" 2> "$TMP/p7b.err" || fail "p7: run 2 with observer attached failed"
[ "$(wc -l < "$TMP/p7b.out")" -eq 5 ] || fail "p7: observer disturbed run 2"

for _ in $(seq 1 100); do
  [ "$(wc -l < "$TMP/p7.tail")" -ge 10 ] && break
  sleep 0.05
done

kill -INT "$TPID" 2>/dev/null
wait "$TPID" 2>/dev/null
TRC=$?
[ "$TRC" -eq 0 ] || fail "p7: spdb-tail should exit 0 on SIGINT, got $TRC"

[ "$(wc -l < "$TMP/p7.tail")" -eq 10 ] \
    || fail "p7: expected 10 records from two rounds, got $(wc -l < "$TMP/p7.tail")"
awk -F'\t' 'NF != 4 { bad = 1 } END { exit bad }' "$TMP/p7.tail" \
    || fail "p7: tail stdout is not 4 tab-separated columns"
grep -q 'run_seq=1' "$TMP/p7.tail.err" || fail "p7: tail stderr missing run 1 summary"
grep -q 'run_seq=2' "$TMP/p7.tail.err" || fail "p7: tail stderr missing run 2 summary"

for _ in $(seq 1 100); do
  [ "$(wc -l < "$TMP/p7f.out")" -ge 5 ] && break
  sleep 0.05
done
kill -INT "$FPID" 2>/dev/null
wait "$FPID" 2>/dev/null
FRC=$?
[ "$FRC" -eq 0 ] || fail "p7: filtered spdb-tail should exit 0 on SIGINT, got $FRC"
[ "$(wc -l < "$TMP/p7f.out")" -eq 5 ] \
    || fail "p7: --run-seq 2 should show 5 records, got $(wc -l < "$TMP/p7f.out")"

# --min-level 过滤：p7 的记录级别循环为 1,3,4，只留 >= 4 时应少于 10 条。
"$BIN_DIR/spdb-tail" --sock "$SOCK" --min-level ERROR > "$TMP/p7m.out" 2> "$TMP/p7m.err" &
MPID=$!
PIDS+=("$MPID")
sleep 0.2
"$BIN_DIR/spdb-run" --sock "$SOCK" --quiet meminfo \
    > "$TMP/p7c.out" 2> "$TMP/p7c.err" || fail "p7: run 3 with filtered observer failed"
for _ in $(seq 1 100); do
  [ "$(wc -l < "$TMP/p7m.out")" -ge 1 ] && sleep 0.1 && break
  sleep 0.05
done
kill -INT "$MPID" 2>/dev/null
wait "$MPID" 2>/dev/null
MRC=$?
[ "$MRC" -eq 0 ] || fail "p7: --min-level tail should exit 0 on SIGINT, got $MRC"
MLINES=$(wc -l < "$TMP/p7m.out")
[ "$MLINES" -lt 5 ] || fail "p7: --min-level ERROR printed $MLINES records (expected < 5)"
awk -F'\t' '$1 == "INFO" || $1 == "NOTICE" || $1 == "WARNING" { bad = 1 } END { exit bad }' \
    "$TMP/p7m.out" || fail "p7: --min-level ERROR let a lower level through"

echo "all phases passed"
echo "RESULT=PASS"
exit 0
