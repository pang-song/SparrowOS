#!/usr/bin/env bash
# =============================================================================
# run-real.sh —— SpDB 实机验收（M3；tester 侧）
#
# 本脚本**不负责部署 / 重启 SUT**：它只检查 tester 网卡、起（或复用）spdbd、
# 等 SUT 的 hello，然后跑一组只读命令并断言。SUT 侧的构建、安装、重启由
# PM 按 `real_mechain_test` 的机器 profile 流程完成。
#
# 用法:
#   dev_tools/spdb/e2e/run-real.sh --iface IF --sock PATH [options]
#
#   --iface IF            承载 SpDB 的 tester 网卡（例如 enp0s31f6）
#   --sock PATH           daemon 的 unix socket（必须显式给，避免误连别的实例）
#   --expect-mac MAC      断言本机该网卡 MAC（应与 SUT boot.cfg 的
#                         spdb.tester.mac 一致）；大小写不敏感
#   --require-mtu N       要求 MTU >= N（透传给 spdbd --require-mtu）
#   --ready-timeout SEC   等 session=ready 的上限（默认 120；SUT 重启需要时间）
#   --outdir DIR          产物目录（默认 mktemp），失败时保留
#   --keep                成功时也保留产物目录
#   -h, --help
#
# 前置（sudo，由人执行；本脚本不改 MTU、不加 capability）:
#   sudo setcap cap_net_raw,cap_net_admin+ep <spdbd>
#   或：sudo spdbd ... --sock-owner "$(id -u):$(id -g)"
#   sudo ip link set dev <IF> mtu 9000      # SSH 会断，建议在 SUT 重启后做
#
# 顺序：先起 spdbd → 再重启 SUT → 等 hello → 本脚本跑命令。
#
# 执行（只读；**不发** reset / shutdown / e1000e online / r8169 online）:
#   date
#   meminfo
#   --strict date
#   --confirm=yes "r8169 status"
#
# 末行：RESULT=REAL_PASS|REAL_FAIL
# 退出码：0 PASS / 1 FAIL / 2 参数或产物缺失
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_DIR="${BIN_DIR:-/tmp/build-spdb}"

IFACE=""
SOCK=""
EXPECT_MAC=""
REQUIRE_MTU=""
READY_TIMEOUT=120
OUTDIR=""
KEEP=0

usage() { sed -n '2,36p' "$0"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --iface)         IFACE="${2:?}"; shift;;
    --sock)          SOCK="${2:?}"; shift;;
    --expect-mac)    EXPECT_MAC="${2:?}"; shift;;
    --require-mtu)   REQUIRE_MTU="${2:?}"; shift;;
    --ready-timeout) READY_TIMEOUT="${2:?}"; shift;;
    --outdir)        OUTDIR="${2:?}"; shift;;
    --keep)          KEEP=1;;
    -h|--help)       usage; exit 0;;
    *) echo "unknown arg: $1 (try --help)" >&2; exit 2;;
  esac
  shift
done

[ -n "$IFACE" ] || { echo "--iface is required" >&2; exit 2; }
[ -n "$SOCK" ]  || { echo "--sock is required" >&2; exit 2; }

for t in spdbd spdb-run spdb-status; do
  [ -x "$BIN_DIR/$t" ] || {
    echo "missing $BIN_DIR/$t" >&2
    echo "先构建：cmake -S dev_tools/spdb -B /tmp/build-spdb && cmake --build /tmp/build-spdb -j" >&2
    exit 2
  }
done

[ -n "$OUTDIR" ] || OUTDIR="$(mktemp -d /tmp/spdb-real.XXXXXX)"
mkdir -p "$OUTDIR" || exit 2

DPID=""
STARTED_DAEMON=0
FAILS=()

log() { echo "[run-real] $*"; }

# 清理：只 kill 自己启动的 daemon；外部起的（例如 systemd unit）不动。
cleanup() {
  if [ "$STARTED_DAEMON" -eq 1 ] && [ -n "$DPID" ]; then
    kill -INT "$DPID" 2>/dev/null || true
    wait "$DPID" 2>/dev/null || true
    STARTED_DAEMON=0
  fi
}
trap cleanup EXIT

finish_fail() {
  local reason="$1"
  echo "[run-real] FAIL: $reason" >&2
  [ -f "$OUTDIR/spdbd.log" ] && { echo "--- spdbd.log (tail) ---" >&2; tail -20 "$OUTDIR/spdbd.log" >&2; }
  echo "[run-real] artifacts kept at $OUTDIR" >&2
  echo "RESULT=REAL_FAIL"
  exit 1
}

# ── 1. 预检 iface / carrier / MAC ─────────────────────────────────
SYS_IF="/sys/class/net/$IFACE"
[ -d "$SYS_IF" ] || finish_fail "iface $IFACE not found"

CARRIER="$(cat "$SYS_IF/carrier" 2>/dev/null || echo 0)"
MAC="$(cat "$SYS_IF/address" 2>/dev/null || echo '')"
MTU="$(cat "$SYS_IF/mtu" 2>/dev/null || echo 0)"

log "iface=$IFACE mac=$MAC mtu=$MTU carrier=$([ "$CARRIER" = 1 ] && echo up || echo down)"

[ "$CARRIER" = 1 ] || finish_fail "iface $IFACE carrier is down (网线/对端没起来)"
[ -n "$MAC" ] || finish_fail "cannot read MAC of $IFACE"

if [ -n "$EXPECT_MAC" ]; then
  MAC_LC="$(echo "$MAC" | tr 'A-F' 'a-f')"
  EXP_LC="$(echo "$EXPECT_MAC" | tr 'A-F' 'a-f')"
  [ "$MAC_LC" = "$EXP_LC" ] || finish_fail \
    "MAC mismatch: $IFACE is $MAC, expected $EXPECT_MAC (应等于 SUT boot.cfg 的 spdb.tester.mac)"
fi

if [ -n "$REQUIRE_MTU" ] && [ "$MTU" -lt "$REQUIRE_MTU" ]; then
  finish_fail "mtu=$MTU < required $REQUIRE_MTU (sudo ip link set dev $IFACE mtu $REQUIRE_MTU；SSH 会断)"
elif [ "$MTU" -lt 9000 ]; then
  log "warn: mtu=$MTU < 9000；>1514 B 的 log 帧会被丢（sudo ip link set dev $IFACE mtu 9000）"
fi

# ── 2. 复用已有 daemon，否则自己起 ────────────────────────────────
if "$BIN_DIR/spdb-status" --sock "$SOCK" >/dev/null 2>&1; then
  log "using existing daemon on $SOCK"
else
  log "starting spdbd --link iface:$IFACE --sock $SOCK"
  DAEMON_ARGS=(--link "iface:$IFACE" --sock "$SOCK")
  [ -n "$REQUIRE_MTU" ] && DAEMON_ARGS+=(--require-mtu "$REQUIRE_MTU")
  "$BIN_DIR/spdbd" "${DAEMON_ARGS[@]}" > "$OUTDIR/spdbd.log" 2>&1 &
  DPID=$!
  STARTED_DAEMON=1

  for _ in $(seq 1 100); do
    [ -S "$SOCK" ] && break
    if ! kill -0 "$DPID" 2>/dev/null; then
      wait "$DPID" 2>/dev/null
      DRC=$?
      if grep -qiE 'operation not permitted|EPERM|socket\(AF_PACKET\)' "$OUTDIR/spdbd.log" 2>/dev/null; then
        echo "[run-real] daemon 启动失败：需要 CAP_NET_RAW" >&2
        echo "  需要 CAP_NET_RAW：sudo setcap cap_net_raw,cap_net_admin+ep $BIN_DIR/spdbd" >&2
        echo "    或 sudo spdbd ... --sock-owner \"$(id -u):$(id -g)\" --sock-mode 0600" >&2
        echo "  或 sudo setcap ... 后重跑" >&2
      fi
      finish_fail "spdbd exited during startup (rc=$DRC, see $OUTDIR/spdbd.log)"
    fi
    sleep 0.1
  done
  [ -S "$SOCK" ] || finish_fail "spdbd did not create $SOCK"
fi

# ── 3. 等 SUT hello → session=ready ──────────────────────────────
READY=0
DEADLINE=$((SECONDS + READY_TIMEOUT))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
  if "$BIN_DIR/spdb-status" --sock "$SOCK" --json > "$OUTDIR/status.json" 2>/dev/null; then
    if grep -q '"state":"ready"' "$OUTDIR/status.json"; then READY=1; break; fi
  fi
  if [ "$STARTED_DAEMON" -eq 1 ] && ! kill -0 "$DPID" 2>/dev/null; then
    finish_fail "spdbd exited while waiting for SUT hello (see $OUTDIR/spdbd.log)"
  fi
  sleep 0.5
done
[ "$READY" -eq 1 ] || {
  cat "$OUTDIR/status.json" 2>/dev/null || true
  finish_fail "session not ready within ${READY_TIMEOUT}s (顺序：先起 spdbd → 再重启 SUT → 等 hello)"
}

SUT_MAC="$(grep -o '"sut_mac":"[^"]*"' "$OUTDIR/status.json" | head -1 | cut -d'"' -f4)"
log "session ready sut_mac=${SUT_MAC:--}"

# ── 4. 依次执行并断言（只读命令）─────────────────────────────────
# label | 期望最小记录数 | spdb-run 参数...
run_one() {
  local label="$1" min_records="$2"; shift 2
  local tag
  tag="$(echo "$label" | tr -cs 'A-Za-z0-9' '_')"
  local out="$OUTDIR/run-$tag.out" err="$OUTDIR/run-$tag.err"

  SPDB_SOCKET="$SOCK" "$BIN_DIR/spdb-run" --sock "$SOCK" "$@" \
      > "$out" 2> "$err"
  local rc=$?
  local records
  records=$(awk -F'\t' 'NF==4 { n++ } END { print n+0 }' "$out")
  local summary
  summary=$(grep 'run_seq=' "$err" | tail -1)

  echo "── spdb-run $label ──"
  echo "rc=$rc records=$records"
  [ -n "$summary" ] && echo "stderr: $summary"
  [ -s "$err" ] && ! [ -n "$summary" ] && sed 's/^/stderr: /' "$err"

  if [ "$rc" -ne 0 ]; then
    FAILS+=("$label: rc=$rc")
  elif [ "$records" -lt "$min_records" ]; then
    FAILS+=("$label: records=$records < $min_records")
  fi
}

run_one "date" 1 date
run_one "meminfo" 1 meminfo
run_one "--strict date" 1 --strict date
run_one "--confirm=yes r8169 status" 1 --confirm=yes "r8169 status"

BIN_STATUS=1
"$BIN_DIR/spdb-status" --sock "$SOCK" --json > "$OUTDIR/status-final.json" 2>/dev/null \
  && BIN_STATUS=0
[ "$BIN_STATUS" -eq 0 ] && log "final: $(cat "$OUTDIR/status-final.json")"

# ── 5. 判定 ─────────────────────────────────────────────────────
if [ "${#FAILS[@]}" -gt 0 ]; then
  for f in "${FAILS[@]}"; do
    echo "[run-real] failed: $f" >&2
  done
  echo "[run-real] artifacts kept at $OUTDIR" >&2
  echo "RESULT=REAL_FAIL"
  cleanup
  trap - EXIT
  exit 1
fi

echo "RESULT=REAL_PASS"
cleanup
trap - EXIT
if [ "$KEEP" -eq 1 ]; then
  echo "[run-real] artifacts at $OUTDIR"
else
  rm -rf "$OUTDIR"
fi
exit 0
