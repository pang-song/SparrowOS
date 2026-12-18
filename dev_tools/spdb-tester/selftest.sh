#!/usr/bin/env bash
# =============================================================================
# selftest.sh —— 在 Linux 上自测 spdb-tester（veth + unshare，**不需要 root**）
#
# 为什么免 root：`unshare -rn` 新建 user+net namespace，里面就有
# CAP_NET_ADMIN / CAP_NET_RAW —— 够建 veth、开 AF_PACKET。这条路径是改完
# 代码后的第一道闸门，跑绿了再上实机（实机才需要 sudo）。
#
# 拓扑（两个 veth 端都在同一个 namespace 里）：
#
#   [sut  --role sut  --iface spdb-sut]  <--rx_req--  [tester --iface spdb-tester]
#        发 rx_req、按 seq 置位图、对账               等 rx_req、sendmmsg 回灌
#
# 判据：sut 打印 `[spdb] sut: PASS` 且退出码 0。
#
# 用法：
#   dev_tools/spdb-tester/selftest.sh                 # 默认 1514×1000 + 9014×500 + 60×2000
#   dev_tools/spdb-tester/selftest.sh --len 1514 --limit 1000
#   dev_tools/spdb-tester/selftest.sh --linger         # 额外验 D2 的重复 seq 路径
#
# 末行：RESULT=PASS|FAIL
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="${BIN:-$SELF_DIR/../../build-spdb-tester/spdb-tester}"

# 三档窗口：1514（常规）、9014（jumbo 单描述符）、60（最小帧，验最短帧补齐）。
# 默认值可被 --len/--limit 覆盖成单窗模式。
LENS=(1514 9014 60)
LIMITS=(1000 500 2000)
LINGER=0

while [ $# -gt 0 ]; do
  case "$1" in
    --len)    LENS=("${2:?}"); shift;;
    --limit)  LIMITS=("${2:?}"); shift;;
    --linger) LINGER=1;;
    -h|--help) sed -n '2,26p' "$0"; exit 0;;
    *) echo "unknown arg: $1" >&2; exit 2;;
  esac
  shift
done

if [ ! -x "$BIN" ]; then
  echo "missing $BIN" >&2
  echo "先构建：cmake -S dev_tools/spdb-tester -B build-spdb-tester && cmake --build build-spdb-tester" >&2
  exit 2
fi
if [ "${#LENS[@]}" -ne "${#LIMITS[@]}" ]; then
  echo "--len 与 --limit 的个数必须一致" >&2
  exit 2
fi

# 把三窗参数摊平成一行传进去（bash 数组不好跨 shell 传）
SPEC=""
for i in "${!LENS[@]}"; do SPEC="$SPEC ${LENS[$i]}:${LIMITS[$i]}"; done

exec unshare -rn bash -c '
  set -uo pipefail
  BIN="$1"; SPEC="$2"; LINGER="$3"

  ip link add spdb-sut     type veth peer name spdb-tester
  ip link set spdb-sut     up mtu 10000
  ip link set spdb-tester  up mtu 10000

  LOG="$(mktemp /tmp/spdb_tester.XXXXXX.log)"
  cleanup() { kill "$TPID" 2>/dev/null; wait "$TPID" 2>/dev/null; }
  trap cleanup EXIT

  # tester 先起、常驻：SUT 的 rx_req 随时可能到，tester 必须已经在 recv 上。
  # --timeout 兜底：sut 万一全挂，tester 不会永远占着 namespace。
  "$BIN" --role tester --iface spdb-tester --timeout 60 \
         --window-timeout 10 $([ "$LINGER" = 1 ] && echo --linger) \
         > "$LOG" 2>&1 &
  TPID=$!
  sleep 0.3

  RC=0
  for spec in $SPEC; do
    len="${spec%%:*}"; limit="${spec##*:}"
    echo "── window len=$len limit=$limit ──"
    if ! "$BIN" --role sut --iface spdb-sut --len "$len" --limit "$limit" \
                --timeout 30; then
      RC=1
    fi
    sleep 0.2
  done

  # 让 tester 把最后一个窗口的日志刷完再收。
  sleep 0.5
  cleanup
  trap - EXIT

  echo "── tester 日志 ──"
  cat "$LOG"
  rm -f "$LOG"

  if [ "$RC" -eq 0 ]; then echo "RESULT=PASS"; else echo "RESULT=FAIL"; fi
  exit "$RC"
' _ "$BIN" "$SPEC" "$LINGER"
