#!/bin/bash
# ════════════════════════════════════════════════════════════════
# run-mmap-mt.sh —— mmap_mt 跨核 TLB shootdown 显式验收 wrapper
#
# ⚠️ 本 wrapper **不纳入默认回归**（200 轮 × 20 boot 过贵）；
#    只用于手动/定时验收（设计草案 mmap_mt_smp_tlb_shootdown_test_draft §6 #8）。
#
# 每次 boot 都调用 run-script.sh 走隔离副本机制（不改 human 镜像/ESP）：
#   --mode kvm --smp 8 --script /scripts/mmap_mt_smoke.txt
#   --echo UART --review NONE --finish NONE
# KVM CPU 模型固定由 run-script.sh 选 `-cpu host,+invtsc`；本脚本不改默认
# CPU，也不把 -invpcid 作为门禁档。
#
# 用法：
#   Tools/kshell-ci/run-mmap-mt.sh [--boots N] [--fast] [--timeout SEC]
#                                   [--work DIR] [--expect-rounds N]
#   --boots N          独立 boot 次数（默认 5；验收 200 轮档按草案用 20）
#   --fast             快捷 bring-up：未显式给 --boots 时 boot 次数=1
#   --timeout SEC      单次 boot 的 run-script 超时（默认 240）
#   --work DIR         工作目录（归档 serial/qemu.log/run-script.log；
#                      默认 out/mmap-mt/run-<时间戳>）
#   --expect-rounds N  断言 /tests/mmap_mt 的 START rounds=N（可选）
#
# 配置切档：rounds/seed/pages/masks 在 configs/mmap_mt.cfg（boot_cfg_blob 源），
# 构建 scripts/build_image.sh 生成 var/mmap_mt.cfg.blob → /tests/mmap_mt.cfg.blob。
# bring-up 默认 rounds=8；验收改 rounds=200 后重跑 build_image.sh。
#
# 判绿（每个 boot）：
#   · ##SCRIPT_DONE## status=OK failed=0 unknown=0 parse_err=0；
#   · 无 PANIC / MMAP_MT_FAIL / UMMAP_MT_FAIL；
#   · 主程序 MMAP_MT_ALL_OK、rounds 行数 == START rounds、termination
#     kind=exited status=0、reaped exit=0；
#   · trunc/mprotect/munmap 三个 kill：ARMED、termination kind=fault
#     vec=14(PF) status=142、reaped exit=142；
#   · tlbstat（主程序前 reset、主程序后快照）：shootdown_total>0、
#     last_target_mask 非 0 且 & ~0x3f == 0（不含核 6/7）、
#     cpu6/cpu7 handled/miss 严格 0、目标核 0..5 handled>0（rounds>=6 时逐核）。
# 失败即停并保留现场；末行 RESULT=PASS|FAIL。
# ════════════════════════════════════════════════════════════════
set -uo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
RUN_SCRIPT="${REPO}/Tools/kshell-ci/run-script.sh"
SCRIPT_PATH="/scripts/mmap_mt_smoke.txt"

BOOTS=5
BOOTS_SET=0
FAST=0
TIMEOUT=240
EXPECT_ROUNDS=""
WORK=""

while [ $# -gt 0 ]; do
    case "$1" in
        --boots)          BOOTS="${2:?}"; BOOTS_SET=1; shift;;
        --fast)           FAST=1;;
        --timeout)        TIMEOUT="${2:?}"; shift;;
        --work)           WORK="${2:?}"; shift;;
        --expect-rounds)  EXPECT_ROUNDS="${2:?}"; shift;;
        -h|--help)        sed -n '2,43p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
        *) echo "未知参数: $1" >&2; exit 2;;
    esac
    shift
done

case "$BOOTS" in ''|*[!0-9]*) echo "--boots 必须是正整数: $BOOTS" >&2; exit 2;; esac
[ "$BOOTS" -ge 1 ] || { echo "--boots 必须是正整数: $BOOTS" >&2; exit 2; }
case "$TIMEOUT" in ''|*[!0-9]*) echo "--timeout 必须是正整数: $TIMEOUT" >&2; exit 2;; esac
[ "$TIMEOUT" -ge 1 ] || { echo "--timeout 必须是正整数: $TIMEOUT" >&2; exit 2; }
if [ "$FAST" = 1 ] && [ "$BOOTS_SET" = 0 ]; then BOOTS=1; fi
if [ -n "$EXPECT_ROUNDS" ]; then
    case "$EXPECT_ROUNDS" in ''|*[!0-9]*) echo "--expect-rounds 必须是正整数" >&2; exit 2;; esac
fi
[ -x "$RUN_SCRIPT" ] || { echo "缺可执行脚本: $RUN_SCRIPT" >&2; exit 2; }
[ -f "$REPO/out/human/initramfs.img" ] || {
    echo "缺 out/human/initramfs.img（先跑 scripts/build_image.sh）" >&2; exit 2
}

if [ -z "$WORK" ]; then
    WORK="${REPO}/out/mmap-mt/run-$(date +%Y%m%d-%H%M%S)"
fi
mkdir -p "$WORK" || exit 2
WORK="$(cd "$WORK" && pwd)"
echo "[mmap-mt] 注意：本 wrapper 不纳入默认回归（显式验收，8 核 KVM，固定 -cpu host,+invtsc）"
echo "[mmap-mt] boots=$BOOTS timeout=${TIMEOUT}s script=${SCRIPT_PATH} work=$WORK"

check_boot() {
    local serial="$1" expect_rounds="$2" label="$3"
    python3 - "$serial" "$expect_rounds" "$label" <<'PY'
import re, sys

serial_path, expect_rounds_s, label = sys.argv[1], sys.argv[2], sys.argv[3]
expect_rounds = int(expect_rounds_s) if expect_rounds_s else None
try:
    text = open(serial_path, 'r', errors='replace').read()
except OSError as e:
    print(f'[{label}] FAIL 无法读取 serial: {e}')
    sys.exit(1)
# 用户 stdout 由 uexec dump_std_file 按 512 B 分块各发一条 NOTICE 记录；
# 块边界可能落在用户行中间，logger 会在那里插入 "\r\n[NOTICE] "。
# 去掉这些记录前缀（并合并被切开的行），再做 marker/正则断言。
text = text.replace('\r\n', '\n')
text = text.replace('\n[NOTICE] ', '')

def fail(msg):
    print(f'[{label}] FAIL {msg}')
    sys.exit(1)

if 'PANIC' in text:
    fail('串口出现 PANIC')
if 'MMAP_MT_FAIL' in text:
    fail('串口出现 MMAP_MT_FAIL')
if 'UMMAP_MT_FAIL' in text:
    fail('串口出现 UMMAP_MT_FAIL')

done_lines = [l for l in text.splitlines() if '##SCRIPT_DONE##' in l]
if not done_lines:
    fail('缺 ##SCRIPT_DONE##')
dline = done_lines[-1]
if 'status=OK' not in dline:
    fail(f'SCRIPT_DONE 非 status=OK: {dline}')
for k in ('failed', 'unknown', 'parse_err'):
    m = re.search(rf'\b{k}=(\d+)', dline)
    if not m or int(m.group(1)) != 0:
        fail(f'SCRIPT_DONE {k} 非 0: {dline}')

# 按 [uexec] launched tid= 切块（每个 uexec 命令一个块）。
launch_idx = [m.start() for m in re.finditer(r'\[uexec\] launched tid=', text)]
if len(launch_idx) != 4:
    fail(f'uexec launched 次数={len(launch_idx)}（期望 4）')

blocks = []
for n, start in enumerate(launch_idx):
    end = launch_idx[n + 1] if n + 1 < len(launch_idx) else len(text)
    blocks.append(text[start:end])

# ── 主程序块 ──
mb = blocks[0]
if 'MMAP_MT_START' not in mb:
    fail('主程序缺 MMAP_MT_START')
if 'MMAP_MT_ALL_OK' not in mb:
    fail('主程序缺 MMAP_MT_ALL_OK')
m = re.search(r'MMAP_MT_START\s+rounds=(\d+)\s+seed=(\d+)\s+pages=(\d+)\s+main_mask=0x([0-9a-fA-F]+)\s+worker_base=(\d+)', mb)
if not m:
    fail('主程序 MMAP_MT_START 格式无法解析')
rounds = int(m.group(1))
if expect_rounds is not None and rounds != expect_rounds:
    fail(f'rounds={rounds} != 期望 {expect_rounds}')
round_nums = [int(x) for x in re.findall(r'MMAP_MT_ROUND (\d+)', mb)]
if len(round_nums) != rounds:
    fail(f'MMAP_MT_ROUND 出现次数={len(round_nums)} != rounds={rounds}')
if not re.search(r'\[uexec\] termination tid=\d+ kind=exited status=0\b', mb):
    fail('主程序缺 termination kind=exited status=0')
if not re.search(r'\[uexec\] reaped tid=\d+ exit=0\b', mb):
    fail('主程序缺 reaped exit=0')
if 'kind=fault' in mb:
    fail('主程序块出现 kind=fault')

# ── 三个 kill 块 ──
expected_kills = [
    ('TRUNC', 'UMMAP_MT_TRUNC_ARMED'),
    ('MPROTECT', 'UMMAP_MT_MPROTECT_ARMED'),
    ('MUNMAP', 'UMMAP_MT_MUNMAP_ARMED'),
]
for idx, (name, armed) in enumerate(expected_kills, start=1):
    kb = blocks[idx]
    if armed not in kb:
        fail(f'{name} 缺 {armed}')
    if not re.search(r'\[uexec\] termination tid=\d+ kind=fault vec=14\(PF\).*status=142\b', kb):
        fail(f'{name} 缺 termination kind=fault vec=14(PF) ... status=142')
    if not re.search(r'\[uexec\] reaped tid=\d+ exit=142\b', kb):
        fail(f'{name} 缺 reaped exit=142')

# ── tlbstat（仅一次非 reset 快照；在 reset 后的主操作阶段） ──
totals = [int(x) for x in re.findall(r'utlb_shootdown_total=(\d+)', text)]
if len(totals) != 1:
    fail(f'tlbstat 快照出现次数={len(totals)}（期望 1）')
if totals[0] <= 0:
    fail(f'tlbstat shootdown_total={totals[0]}（期望 >0）')
mm = re.search(r'utlb_last_target_mask=0x([0-9a-fA-F]+)', text)
if not mm:
    fail('tlbstat 缺 last_target_mask')
mask = int(mm.group(1), 16)
if mask == 0:
    fail('tlbstat last_target_mask=0（未发生定向远端 shootdown）')
if (mask & ~0x3f) != 0:
    fail(f'tlbstat last_target_mask=0x{mask:x} 含 0x3f 之外核（0x40/0x80）')
rm = re.search(r'utlb_last_range_pages=(\d+)', text)
if not rm or int(rm.group(1)) <= 0:
    fail('tlbstat last_range_pages 缺或为 0')

cpu_stats = {}
for c, h, mi in re.findall(r'utlb_cpu(\d+)\s+handled=(\d+)\s+miss=(\d+)', text):
    cpu_stats[int(c)] = (int(h), int(mi))
for c in range(8):
    if c not in cpu_stats:
        fail(f'tlbstat 缺 utlb_cpu{c} 行')
for c in (6, 7):
    h, mi = cpu_stats[c]
    if h != 0 or mi != 0:
        fail(f'tlbstat 负对照核{c} handled={h} miss={mi}（必须严格 0）')
hs = [cpu_stats[c][0] for c in range(6)]
if sum(hs) <= 0:
    fail('tlbstat 核0..5 handled 总 delta=0')
if rounds >= 6:
    for c in range(6):
        if cpu_stats[c][0] <= 0:
            fail(f'tlbstat 目标核{c} handled={cpu_stats[c][0]}（期望 >0）')

print(f'[{label}] PASS rounds={rounds} shootdown_total={totals[0]} '
      f'last_mask=0x{mask:x} handled0..5={hs} handled6/7='
      f'{cpu_stats[6][0]}/{cpu_stats[7][0]}')
PY
}

passed=0
failed=0
attempted=0
for i in $(seq 1 "$BOOTS"); do
    attempted=$i
    tag="mmap_mt_b${i}"
    echo "[mmap-mt] ===== boot ${i}/${BOOTS} (tag=${tag}) ====="
    timeout $((TIMEOUT + 30)) bash "$RUN_SCRIPT" \
        --mode kvm --smp 8 \
        --script "$SCRIPT_PATH" \
        --echo UART --review NONE \
        --wait-ms 1000 --finish NONE \
        --timeout "$TIMEOUT" \
        --work "$WORK" --tag "$tag" \
        > "$WORK/${tag}.run-script.log" 2>&1
    rc=$?
    serial="$WORK/${tag}.serial"
    if [ "$rc" != 0 ]; then
        echo "[mmap-mt] boot ${i} run-script rc=${rc}（现场保留：${serial} / ${WORK}/${tag}.qemu.log）"
        tail -n 12 "$WORK/${tag}.run-script.log" 2>/dev/null || true
        failed=$((failed + 1))
        break
    fi
    if check_boot "$serial" "$EXPECT_ROUNDS" "boot${i}"; then
        passed=$((passed + 1))
        # serial/qemu.log/run-script.log 已归档；镜像副本（ESP 1GiB）可回收，
        # 下一次 boot 由 run-script 重新复制隔离副本（失败时保留现场）。
        rm -f "$WORK/efi.script.img" "$WORK/initramfs.script.img"
    else
        echo "[mmap-mt] boot ${i} 断言失败（现场保留：${serial} / ${WORK}/${tag}.qemu.log）"
        failed=$((failed + 1))
        break
    fi
done

if [ "$failed" = 0 ] && [ "$passed" = "$BOOTS" ]; then
    echo "RESULT=PASS passed=${passed}/${BOOTS} attempts=${attempted} work=${WORK}"
    exit 0
fi
echo "RESULT=FAIL passed=${passed}/${BOOTS} attempts=${attempted} work=${WORK}"
exit 1
