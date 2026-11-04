#pragma once
/**
 * r8169_probe.h — 第一跳：硬件契约探针（init.elf / RTL8168 家族）
 *
 * 这不是驱动。它只做三件事：
 *   1. 在 PCI 总线上找到 Realtek 以太网控制器（class 02/00，vendor 0x10ec）；
 *   2. 枚举 BAR0..BAR5 取第一个**内存** BAR 作寄存器窗口（RTL8168 的 BAR0
 *      在 `Config1.MEMMAP=0` 时是 I/O 窗口，不能当寄存器窗口用），**只读**
 *      一批非破坏性寄存器，把固件/内核留下的基线打进
 *      ring_log（随后由 leave_with_log_sink 落成 init_log_<salt>.txt）；
 *   3. 用可判定的现象反过来验证 r8169_regs.h / r8169_defs.h 这两个移植头
 *      是否可信（XID→芯片表、MAC 单播、复位位、BAR 覆盖范围、链路状态
 *      已经在编译期/运行期分别对账）。
 *
 * 目标芯片（与具体机器无关的契约部分）：
 *   · 带起目标：RTL8168H/8111H 成员，`10ec:8168`，XID `0x541` →
 *     rtl_chip_infos 的 `{0x7cf, 0x541}` → `VER_46` "RTL8168h/8111h"。
 *   · **具体机器的站址/ROM 版本/固件设置不写在这里**：那些属于实机实验
 *     记录，一律放 real_mechain_test 仓（见 CONSTITUTION §7.8）。
 *
 * 为什么先做探针而不是直接写驱动
 * -----------------------------
 *   移植头文件是“凭 Linux 源抄”的，抄错一个偏移在 TX 路径上可能表现为
 *   “网卡不响应”而不是编译错误。先读寄存器并和 Linux/datasheet/真机事实
 *   对账，把契约的可信度建立起来，再往队列/DMA 上走（第二跳起才是
 *   纯轮询驱动）。第一跳不写任何寄存器（除了为读 BAR 临时打开 PCI
 *   Memory Space），不启动 RX/TX，不摸中断/DMA，不发起任何 ERI/CSI/
 *   OCP/PHY 间接窗口访问。
 *
 * 调用位置
 * --------
 *   `init_leave_with_log()` 内、`init_leave_with_log_sink()` 之前，
 *   由 `/boot.cfg` 的 `init.leave_with_log.r8169_probe=1` 总闸控制。
 *   与 e1000e 探针同一处业务总线：设备身份、实验结论和日志落在同一份文件里。
 *
 * 完成判据（第一跳）
 * ------------------
 *   · 串口/环里出现 `r8169: probe: ...` 与最终 `verdict PASS/FAIL`；
 *   · XID 解码出已知芯片名（带起目标期望 RTL8168h/8111h / VER_46）；
 *   · MAC0 拼出的 MAC 是合法单播（**不比对具体站址**：换机器 MAC 不同
 *     不是“头文件错了”，站址由实验记录侧核对）；
 *   · ChipCmd.CmdReset=0（基线不在复位中）；
 *   · 寄存器窗口的 BAR 序号与实际尺寸打进日志——这是本轮最重要的“版面”
 *     数据（扩展寄存器 0x60b0 / 0xe0xx 是否可读取决于它）；
 *   · PHYstatus 的链路/速率/双工自洽（没插线记 SKIP，不判 FAIL）。
 *
 * @param mmio init 的 P1 页表分区（窗口的 UC 映射从这里分配，返回前解除）。
 * @return true  = 找到设备且契约自检全部通过；
 *         false = 没找到 / BAR 不可映射 / 有判定项失败（原因已打印）。
 */
class mmu_partition;

bool r8169_probe(mmu_partition& mmio);
