# net-mtu — 单接口帧长切换

把一个网络接口在 **1500（默认）** 与 **9000（巨帧，显式实验）** 之间切换，
只读报告 `mtu / maxmtu / speed / duplex / carrier`。

> 本脚本不认机器拓扑。具体哪台机器用哪块网卡、对端是谁、地址怎么配，
> 属于实机事实，见 `real_mechain_test` 仓（宪法 §7.8）。这里只写机制。

## 用法

```bash
# 查看（不需要 root）
IFACE=<iface> dev_tools/net-mtu/mtu-switch.sh status

# 切巨帧（实验）
sudo env IFACE=<iface> dev_tools/net-mtu/mtu-switch.sh on

# 切回默认
sudo env IFACE=<iface> dev_tools/net-mtu/mtu-switch.sh off
```

- `IFACE` **必填**：脚本不做默认网卡探测（探测错一块网卡比报错更糟）。
- `on` / `off` 需要 root，脚本会自己 `sudo` 提权并把 `IFACE` 带过去。
- 目标帧长可覆盖：`JUMBO_MTU=9000` / `STD_MTU=1500`。

## 纪律

- **两端必须一起切**。一端 9000、一端 1500 时，大 UDP 会被对端网卡按
  oversized 静默丢弃（TCP 靠 MSS 协商没事，但 UDP / DF 流量会从
  「本地报错」退化成「远端黑洞」）。
- **不持久化**。重启后由网络管理器恢复默认；巨帧只应是显式实验动作，
  不是默认网络状态。要保证这一点，别在系统网络配置里留 MTU 覆盖。
- 开巨帧后若该网段还要走 NAT 上网，网关需做 TCP MSS clamp，否则发起端
  在 SYN 里通告与路径不符的 MSS，公网回程依赖 PMTUD / ICMP 可达性：

  ```bash
  iptables -t mangle -A FORWARD -o <wan-iface> -p tcp --tcp-flags SYN,RST SYN \
    -j TCPMSS --clamp-mss-to-pmtu
  ```
