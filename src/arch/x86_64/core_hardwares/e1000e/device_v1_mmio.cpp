/**
 * device_v1_mmio.cpp — 寄存器窗口访问器（e1000e 设备对象 v1）
 *
 * 从 `device_v1.cpp` 拆出（纯移动，无逻辑变化）：整个驱动只有这三个函数
 * 直接碰 MMIO 指针，其它 TU 全部经由它们。集中在一处是为了让「窗口为空时
 * 读返回 0xFFFFFFFF、写静默无效」这条退化语义只有一份实现，不会被拆分后
 * 的多个 TU 各自复制。
 *
 * 整体背景（四态生命周期、跨世界边界、执行上下文）见
 * `device_v1_lifecycle.cpp` 顶部注释。
 */

#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

namespace {

namespace regs = e1000e_abi::regs;

/// 所有「写完立刻回读校验」的路径都过它：读一个与写无关的寄存器（STATUS）。
inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
}

}  // namespace

uint32_t e1000e_device_v1_t::read_reg(uint32_t off) const
{
    if (regs_ == nullptr)
        return 0xFFFFFFFFu;
    return mmio_read32(regs_, off);
}

void e1000e_device_v1_t::write_reg(uint32_t off, uint32_t value)
{
    if (regs_ == nullptr)
        return;
    mmio_write32(regs_, off, value);
}

void e1000e_device_v1_t::flush_mmio() const
{
    if (regs_ == nullptr)
        return;
    (void)mmio_read32(regs_, regs::STATUS);
}

/**
 * NVM 字读（R0.5）。实现全在家族 profile 的 `nvm_read` 里
 * （`family_pch_nvm.cpp`）：flash 窗口、bank 检测、32 位访问都是 PCH 的事，
 * 这里只做「临时挂载 + 分派」，与 `phy_read()` 同一套骨架。
 */
loc_code_t e1000e_device_v1_t::nvm_read(uint16_t word_off, uint16_t count,
                                        uint16_t* out)
{
    if (out == nullptr || count == 0 || profile_ == nullptr ||
        profile_->ops == nullptr || profile_->ops->nvm_read == nullptr)
        return SRC_LOC();

    const bool temporary = (regs_ == nullptr);
    if (temporary) {
        if (attach_readonly() != 0) {
            detach_readonly();
            return SRC_LOC();
        }
    }

    const loc_code_t rc = profile_->ops->nvm_read(regs_, word_off, count, out);

    if (temporary)
        detach_readonly();
    return rc;
}
