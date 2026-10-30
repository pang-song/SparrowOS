#!/bin/sh
# prep.sh —— 把测量环境锁到"可重复"状态（需要 root）
#
# 为什么必须锁
# ------------
# 本机是 Core Ultra 7 155H（P 核 + E 核 + LP-E 混合），默认：
#   governor = powersave，核心在 1.6~1.7 GHz 附近跳
#   uncore（ring / 系统代理）空载会掉到 **400 MHz**，最大 3300 MHz
#   C1E / C6 / C10 全开，进出 C6 一次几十 ns
# 结果是单次冷读时延在 240~320 ns 之间漂（典型 DDR5 只有 ~90 ns），
# 而 row conflict 增量只有 ~30 ns —— 直接被抖动吃掉，探测必然"全平"。
#
# 用法
# ----
#   sudo ./prep.sh on      锁定（并保存原值到 /tmp/dram-probe-orig）
#   sudo ./prep.sh off     恢复
#   sh   ./prep.sh status  只查看（不需要 root，uncore 当前频率仍读不到）

ORIG=/tmp/dram-probe-orig
GLOB_CPUFREQ='/sys/devices/system/cpu/cpu[0-9]*/cpufreq'
GLOB_UNCORE='/sys/devices/system/cpu/intel_uncore_frequency/package_*_die_*'
GLOB_IDLE='/sys/devices/system/cpu/cpu[0-9]*/cpuidle/state[0-9]*/disable'

need_root() {
    [ "$(id -u)" -eq 0 ] || { echo "需要 root：sudo $0 $*" >&2; exit 1; }
}

show() {
    printf '%-22s %s\n' 'governor'  "$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)"
    printf '%-22s %s\n' '核心当前频率(kHz)' "$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq 2>/dev/null)"
    printf '%-22s %s\n' '核心最大频率(kHz)' "$(cat /sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq 2>/dev/null)"
    for u in $GLOB_UNCORE; do
        [ -d "$u" ] || continue
        printf '%-22s min=%s max=%s cur=%s\n' "$(basename "$u")" \
            "$(cat "$u/min_freq_khz" 2>/dev/null)" \
            "$(cat "$u/max_freq_khz" 2>/dev/null)" \
            "$(cat "$u/current_freq_khz" 2>/dev/null || echo '需要root')"
    done
    printf '%-22s ' '已禁用的 idle 状态'
    for d in $GLOB_IDLE; do
        [ "$(cat "$d" 2>/dev/null)" = "1" ] && printf '%s ' "$(echo "$d" | sed 's|.*cpu\([0-9]*\)/cpuidle/\(state[0-9]*\).*|cpu\1:\2|')"
    done
    echo
}

do_on() {
    need_root on
    : > "$ORIG"

    # 1) governor → performance
    for f in $GLOB_CPUFREQ/scaling_governor; do
        [ -w "$f" ] || continue
        echo "$f $(cat "$f")" >> "$ORIG"
        echo performance > "$f"
    done
    # intel_pstate 的保底：允许跑到最高
    if [ -w /sys/devices/system/cpu/intel_pstate/min_perf_pct ]; then
        echo "/sys/devices/system/cpu/intel_pstate/min_perf_pct $(cat /sys/devices/system/cpu/intel_pstate/min_perf_pct)" >> "$ORIG"
        echo 100 > /sys/devices/system/cpu/intel_pstate/min_perf_pct
    fi

    # 2) uncore 锁到最大 —— 这一条对每访问时延影响最大
    for u in $GLOB_UNCORE; do
        [ -w "$u/min_freq_khz" ] || continue
        echo "$u/min_freq_khz $(cat "$u/min_freq_khz")" >> "$ORIG"
        cat "$u/max_freq_khz" > "$u/min_freq_khz"
    done

    # 3) 关掉 C6/C10，保留 POLL/C1E
    for d in $GLOB_IDLE; do
        [ -w "$d" ] || continue
        case "$d" in
            */state0/*|*/state1/*) continue ;;
        esac
        echo "$d $(cat "$d")" >> "$ORIG"
        echo 1 > "$d"
    done

    echo "已锁定。原值备份在 $ORIG"
    show
}

do_off() {
    need_root off
    [ -f "$ORIG" ] || { echo "没有 $ORIG，无从恢复" >&2; exit 1; }
    # 逆序写回
    tac "$ORIG" | while read -r path val; do
        [ -w "$path" ] && echo "$val" > "$path"
    done
    rm -f "$ORIG"
    echo "已恢复原值"
    show
}

case "${1:-status}" in
    on)     do_on ;;
    off)    do_off ;;
    status) show ;;
    *)      echo "用法: $0 [on|off|status]" >&2; exit 1 ;;
esac
