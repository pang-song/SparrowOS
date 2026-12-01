/**
 * device_v1_mmio.cpp — 寄存器窗口访问器（r8169 设备对象 v1）
 *
 * 与 e1000e `device_v1_mmio.cpp` 同一形状：整个驱动只有这一组函数直接
 * 解引用 MMIO 指针，其它 TU 全部经由它们。集中在一处的目的不是“整洁”，
 * 而是把「窗口为空时读返回 0xFFFFFFFF、写静默无效」这条退化语义压缩成
 * **唯一一份**实现，避免拆分后的多个 TU 各自复制一份迟早漂移的版本。
 *
 * 访问宽度纪律（来自 r8169_csr.hpp 的行尾注释，这里落地）：
 *   · `ChipCmd`(0x37)、`Cfg9346`(0x50) 是 8 位寄存器，**必须**走 byte 访问。
 *     用 32 位读-改-写会把相邻的 `TxPoll`(0x38) 一起读进来（W1C 门铃），
 *     等于凭空敲了一次门铃。
 *   · `IntrMask`/`IntrStatus` 是 16 位；`IntrStatus` 为 W1C，读不改变状态。
 *   · 其余（TSAD/txconfig/间接窗口）是 32 位。
 *
 * 本文件不含任何策略：不认识芯片、不判阶段、不打日志。生命周期见
 * `device_v1_lifecycle.cpp`。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"

namespace {

namespace regs = r8169_abi::regs;

inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline uint16_t mmio_read16(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint16_t*>(base + off);
}

inline uint8_t mmio_read8(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint8_t*>(base + off);
}

inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
}

inline void mmio_write16(volatile uint8_t* base, uint32_t off, uint16_t value)
{
    *reinterpret_cast<volatile uint16_t*>(base + off) = value;
}

inline void mmio_write8(volatile uint8_t* base, uint32_t off, uint8_t value)
{
    *reinterpret_cast<volatile uint8_t*>(base + off) = value;
}

}  // namespace

uint32_t r8169_device_v1_t::read_reg(uint32_t off) const
{
    if (regs_ == nullptr)
        return 0xFFFFFFFFu;
    return mmio_read32(regs_, off);
}

void r8169_device_v1_t::write_reg(uint32_t off, uint32_t value)
{
    if (regs_ == nullptr)
        return;
    mmio_write32(regs_, off, value);
}

uint8_t r8169_device_v1_t::read_reg8(uint32_t off) const
{
    if (regs_ == nullptr)
        return 0xFFu;
    return mmio_read8(regs_, off);
}

void r8169_device_v1_t::write_reg8(uint32_t off, uint8_t value)
{
    if (regs_ == nullptr)
        return;
    mmio_write8(regs_, off, value);
}

uint16_t r8169_device_v1_t::read_reg16(uint32_t off) const
{
    if (regs_ == nullptr)
        return 0xFFFFu;
    return mmio_read16(regs_, off);
}

void r8169_device_v1_t::write_reg16(uint32_t off, uint16_t value)
{
    if (regs_ == nullptr)
        return;
    mmio_write16(regs_, off, value);
}

/**
 * 写屏障：读一个“与刚刚写的东西无关”的 32 位寄存器，把此前所有 MMIO 写
 * 压到设备侧再继续。
 *
 * 为什么用 `TxConfig`：它是 32 位、可读、不会被读操作触发任何副作用
 * （不像 `IntrStatus` 是 W1C 状态、`TxPoll` 是写触发门铃）。x86 上对同一
 * UC 设备的写→读是有序的，但编译器的重排仍需一个 volatile 读作为锚点；
 * 这与老 r8169 代码里「写完立刻回读」的做法一致。
 */
void r8169_device_v1_t::flush_mmio() const
{
    if (regs_ == nullptr)
        return;
    (void)mmio_read32(regs_, regs::TxConfig);
}
