#pragma once
/**
 * e1000e_probe.h — 第一跳：硬件契约探针（init.elf）
 *
 * 这不是驱动。它只做三件事：
 *   1. 在 PCI 总线上找到 Intel 以太网控制器（class 02/00，vendor 0x8086）；
 *   2. 映射 BAR0，**只读**一小批非破坏性寄存器，把固件留下的基线打进
 *      ring_log（随后由 leave_with_log_sink 落成 init_log_<salt>.txt）；
 *   3. 用几条可判定的现象反过来验证 e1000e_regs.h / e1000e_defs.h /
 *      e1000e_desc.h 这三个移植头是否可信（MAC 与 AV、链路速率/双工、
 *      NVM present、描述符尺寸 static_assert 已经在编译期完成）。
 *
 * 为什么先做探针而不是直接写驱动
 * -----------------------------
 *   移植头文件是“凭 Linux 源抄”的，抄错一个偏移在 TX 路径上可能表现为
 *   “网卡不响应”而不是编译错误。先读寄存器并和 datasheet/真机事实对账，
 *   把契约的可信度建立起来，再往队列/DMA 上走。第一跳不写任何寄存器
 *   （除了为读 BAR 临时打开 PCI Memory Space），不启动 RX/TX，不摸中断。
 *
 * 调用位置
 * --------
 *   `init_leave_with_log()` 内、`init_leave_with_log_sink()` 之前，
 *   由 `/boot.cfg` 的 `init.leave_with_log.e1000e_probe=1` 总闸控制。
 *   与 rowhammer 同一处业务总线：设备身份、实验结论和日志落在同一份文件里。
 *
 * 完成判据（第一跳）
 * ------------------
 *   · 串口/环里出现 `e1000e: probe: ...` 与最终 `verdict PASS/FAIL`；
 *   · RAH0/RAL0 拼出的 MAC 是单播且 RAH0.AV=1（I219 上应等于 NVM 里的 MAC）；
 *   · STATUS 的 speed/duplex 与链路实际状态自洽（1000/full → LU=1）；
 *   · EECD.PRES=1（这颗 PCH 集成 MAC 有 NVM/Flash 配置）。
 *
 * @param mmio init 的 P1 页表分区（BAR0 的 UC 映射从这里分配，返回前解除）。
 * @return true  = 找到设备且契约自检全部通过；
 *         false = 没找到 / BAR 不可映射 / 有判定项失败（原因已打印）。
 */
class mmu_partition;

bool e1000e_probe(mmu_partition& mmio);
