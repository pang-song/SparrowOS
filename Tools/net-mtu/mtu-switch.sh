#!/usr/bin/env bash
# ════════════════════════════════════════════════════════════════════════
# mtu-switch.sh — 单接口帧长切换（1500 ↔ 9000）
#
# 用途：巨帧是**显式实验动作**，不是默认网络状态。一端开、一端不开时，
# 大 UDP 会被对端按 oversized 静默丢弃（TCP 靠 MSS 协商没事，UDP / DF
# 流量会从「本地报错」退化成「远端黑洞」），所以两端必须一起切、一起还原。
#
# 本脚本不认机器拓扑：接口名由调用方给。具体机器用哪块网卡、对端是谁、
# 地址怎么配，属于实机事实，见 real_mechain_test 仓（宪法 §7.8）。
#
# 用法：
#   IFACE=<iface> mtu-switch.sh status   只读：mtu / maxmtu / 链路速率
#   IFACE=<iface> mtu-switch.sh on       切 9000（实验）
#   IFACE=<iface> mtu-switch.sh off      切 1500（默认）
#
# 可选环境变量：
#   JUMBO_MTU  on  的目标帧长（默认 9000）
#   STD_MTU    off 的目标帧长（默认 1500）
#
# 权限：on/off 需要 root，脚本自动 sudo 提权；status 不需要。
# 不持久化：重启后由网络管理器恢复默认，不把实验状态留成默认。
# ════════════════════════════════════════════════════════════════════════
set -euo pipefail

JUMBO_MTU=${JUMBO_MTU:-9000}
STD_MTU=${STD_MTU:-1500}
IFACE=${IFACE:-}

require_iface() {
    if [ -z "$IFACE" ]; then
        echo "错误: 未指定接口。用法: IFACE=<iface> $0 {on|off|status}" >&2
        exit 2
    fi
    if [ ! -e "/sys/class/net/$IFACE" ]; then
        echo "错误: 接口 $IFACE 不存在" >&2
        exit 2
    fi
}

read_mtu()  { cat "/sys/class/net/$IFACE/mtu"; }
read_maxmtu() { ip -d link show dev "$IFACE" | sed -n 's/.*maxmtu \([0-9]*\).*/\1/p'; }

show_status() {
    local mtu maxmtu speed duplex carrier
    mtu=$(read_mtu)
    maxmtu=$(read_maxmtu)
    speed=$(cat "/sys/class/net/$IFACE/speed" 2>/dev/null || echo '?')
    duplex=$(cat "/sys/class/net/$IFACE/duplex" 2>/dev/null || echo '?')
    carrier=$(cat "/sys/class/net/$IFACE/carrier" 2>/dev/null || echo '?')
    printf 'iface=%s mtu=%s maxmtu=%s speed=%s duplex=%s carrier=%s\n' \
           "$IFACE" "$mtu" "$maxmtu" "$speed" "$duplex" "$carrier"
}

require_root() {
    if [ "$(id -u)" -ne 0 ]; then
        # 环境变量在 sudo 下会被清掉，显式带过去（IFACE 现在是必填项）。
        exec sudo env IFACE="$IFACE" JUMBO_MTU="$JUMBO_MTU" STD_MTU="$STD_MTU" \
             "$(readlink -f "$0")" "$@"
    fi
}

set_mtu() {
    local target=$1
    local cur maxmtu
    cur=$(read_mtu)
    maxmtu=$(read_maxmtu)

    if [ -z "$maxmtu" ] || [ "$maxmtu" -lt "$target" ]; then
        echo "错误: $IFACE 的 maxmtu=${maxmtu:-?}，不支持 $target" >&2
        exit 1
    fi

    if [ "$cur" = "$target" ]; then
        echo "$IFACE 已经是 mtu=$target，无需切换"
        show_status
        return 0
    fi

    echo "切换 $IFACE: mtu $cur -> $target（链路会闪断 1~4 秒）"
    ip link set dev "$IFACE" mtu "$target"
    # 清掉 PMTU 缓存，避免旧路径 MTU 继续生效
    ip route flush cache
    sleep 2

    cur=$(read_mtu)
    if [ "$cur" != "$target" ]; then
        echo "错误: 设置后 mtu=$cur（期望 $target）" >&2
        exit 1
    fi
    show_status
}

case "${1:-status}" in
    status) require_iface; show_status ;;
    on)     require_iface; require_root "$@"; set_mtu "$JUMBO_MTU" ;;
    off)    require_iface; require_root "$@"; set_mtu "$STD_MTU" ;;
    *)
        echo "用法: IFACE=<iface> $0 {on|off|status}" >&2
        exit 2
        ;;
esac
