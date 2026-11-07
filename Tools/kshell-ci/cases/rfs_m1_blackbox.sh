#!/bin/bash
# ════════════════════════════════════════════════════════════════════════
# rfs_m1_blackbox.sh —— rfs_trimmed M1/M2 黑盒矩阵（测试组专用，不改生产代码）
# 清单：m1_*.cmds / m2_*.cmds；语法见 m1_parse.py 头注。
#
# 每个 m1_*.cmds = 一次干净启动（mount 状态在启动时归零），用例清单由
# m1_parse.py 解释：@cmd 生成 guest 命令表，@has/@pin/@volcount 等做断言。
#
# 用法：
#   Tools/kshell-ci/cases/rfs_m1_blackbox.sh                 # 全部组
#   Tools/kshell-ci/cases/rfs_m1_blackbox.sh m1_c m1_d      # 指定组
#   M1_OUT=/tmp/opencode/rfs-m1-tests ...                    # 产物根目录
#
# 产物（每组一次启动）：
#   $M1_OUT/<group>/gdb.log      gdb 全量输出（含 kshell run output 块）
#   $M1_OUT/<group>/serial.log   guest 串口（PANIC 取证）
#   $M1_OUT/<group>/run.log      run-ci.sh 启动日志
#   $M1_OUT/<group>/case-*.out   每个用例合并后的原始输出
#   $M1_OUT/<group>/results.txt  PASS/FAIL 行
#   $M1_OUT/summary.txt          跨组汇总
#
# 纪律：
#   · 跑前杀干净旧 qemu-system（否则 qcow2 写锁失败）；
#   · gdb 必须保持 stdin 打开（sleep N | gdb），不能 </dev/null；
#   · 不在前台管道 grep gdb 输出（会缓冲显示成“卡死”），整段落盘后再解析。
# ════════════════════════════════════════════════════════════════════════
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
K="$(cd "$HERE/../../.." && pwd)"          # kernel 仓库根
BASE="$(cd "$K/.." && pwd)"                # ~/PS_git/OS_pj_uefi

OUT="${M1_OUT:-/tmp/opencode/rfs-m1-tests}"
QEMU_BIN="${QEMU_BIN:-/home/PS/PS_git/qemu/build/qemu-system-x86_64}"
GDB_TIMEOUT="${GDB_TIMEOUT:-300}"          # 单次 gdb 会话上限（秒）
CASESETS=("$@")
if [ ${#CASESETS[@]} -eq 0 ]; then
    CASESETS=(m1_ab m1_c m1_d m1_e m1_f)
fi

mkdir -p "$OUT"
START_TS=$(date +%s)   # epoch，仅用于总 wall 时间
BOOTS=0
ALL_RESULTS="$OUT/results-all.txt"
: > "$ALL_RESULTS"

kill_stale() {
    for p in $(pgrep -x gdb 2>/dev/null) $(pgrep -x qemu-system-x86 2>/dev/null); do
        kill "$p" 2>/dev/null
    done
    sleep 1
}

# 一次启动；返回 0 = gdb.log 里至少出现过一个 kshell 输出块
run_boot() {
    local group="$1" manifest="$2" work="$3"
    rm -rf "$work"; mkdir -p "$work"
    python3 "$HERE/m1_parse.py" --gen-driver "$manifest" "$work/driver.cmds" \
        || return 2

    kill_stale
    export KSHELL_CI_WORK="$work" QEMU_BIN
    setsid nohup "$K/Tools/kshell-ci/run-ci.sh" Debug >"$work/run.log" 2>&1 &
    local qpid=$!

    local i
    for i in $(seq 1 150); do
        [ -S "$work/qmp.sock" ] && break
        kill -0 "$qpid" 2>/dev/null || break
        sleep 0.2
    done
    if [ ! -S "$work/qmp.sock" ]; then
        echo "[runner] $group: QEMU 没起来（见 $work/run.log）"
        kill "$qpid" 2>/dev/null
        return 1
    fi
    sleep 1

    ( cd "$BASE" && sleep 900 | KSHELL_CI_CMDS="$work/driver.cmds" \
        KSHELL_CI_CONFIRM=yes KSHELL_CI_WORK="$work" \
        timeout "$GDB_TIMEOUT" gdb -q \
          -ex "set confirm off" \
          -ex "target remote :1234" \
          -ex "add-symbol-file $K/kernel.elf 0xFFFF800000000000" \
          -ex "source $K/Tools/kshell-ci/kshell_ci_driver.py" \
          >"$work/gdb.log" 2>&1 ) &
    local gpid=$!

    # 收尾：guest 执行到清单末尾的 exit 后不再产生 STOP；等 2s 再收尸。
    local deadline=$((SECONDS + GDB_TIMEOUT))
    while [ "$SECONDS" -lt "$deadline" ]; do
        if grep -q '^>>> exit$' "$work/gdb.log" 2>/dev/null; then
            sleep 2
            break
        fi
        kill -0 "$gpid" 2>/dev/null || break
        sleep 0.5
    done
    kill "$gpid" 2>/dev/null
    wait "$gpid" 2>/dev/null
    for p in $(pgrep -x qemu-system-x86 2>/dev/null); do kill "$p" 2>/dev/null; done
    sleep 1

    # 证据只留文本：每轮 CI 会复制 1GiB ESP + 若干 qcow2，保留会吃光 /tmp。
    rm -f "$work/efi_ci.img" "$work/initramfs.ci.img" "$work"/*.qcow2

    grep -q '^----- kshell run output' "$work/gdb.log" 2>/dev/null
}

echo "[runner] kernel=$K"
echo "[runner] out=$OUT qemu=$QEMU_BIN"
echo "[runner] groups=${CASESETS[*]}"

for group in "${CASESETS[@]}"; do
    manifest="$HERE/$group.cmds"
    if [ ! -f "$manifest" ]; then
        echo "[runner] 缺清单：$manifest"
        continue
    fi
    work="$OUT/$group"
    t0=$SECONDS
    BOOTS=$((BOOTS + 1))
    echo "[runner] ── boot $BOOTS: $group ──"
    if ! run_boot "$group" "$manifest" "$work"; then
        # 启动失败（常见：AP bringup 竞态 #PF）→ 保留首轮证据，复跑一次
        echo "[runner] $group: 首轮无 kshell 输出，保留到 $OUT/$group-attempt1 后复跑"
        rm -rf "$OUT/$group-attempt1"
        mv "$work" "$OUT/$group-attempt1"
        BOOTS=$((BOOTS + 1))
        echo "[runner] ── boot $BOOTS: $group (retry) ──"
        if ! run_boot "$group" "$manifest" "$work"; then
            echo "[runner] $group: 复跑仍无 kshell 输出（PANIC？见 $work/serial.log）"
        fi
    fi
    dt=$((SECONDS - t0))
    echo "[runner] $group 用时 ${dt}s"

    python3 "$HERE/m1_parse.py" --check "$manifest" "$work/gdb.log" "$work" \
        | tee "$work/results.txt"
    cat "$work/results.txt" >> "$ALL_RESULTS"
    echo "[runner] 原始证据：$work/gdb.log  $work/serial.log"
    echo
done

TOTAL_DT=$(( $(date +%s) - START_TS ))
NPASS=$(grep -c '^PASS ' "$ALL_RESULTS" 2>/dev/null || true)
NCASE=$(grep -cE '^(PASS|FAIL) ' "$ALL_RESULTS" 2>/dev/null || true)
{
    echo "RFS PASS ${NPASS}/${NCASE}"
    echo "boots=${BOOTS} wall=${TOTAL_DT}s"
    grep -E '^(FAIL) ' "$ALL_RESULTS" || true
} | tee "$OUT/summary.txt"

echo "[runner] 全部证据根目录：$OUT"
[ "${NPASS:-0}" = "${NCASE:-0}" ] && [ "${NCASE:-0}" -gt 0 ]
