#pragma once
/**
 * r8169_cfg.h — ECAM 配置空间访问原语（kernel / init 共用）
 *
 * 为什么从 locate.h 拆出来：控制器核心（r8169_controller.cpp）在
 * kernel.elf 与 init.elf 各编一份，它只需要 Command 的 16 位读写；而
 * locate.h 带着 init 世界的 scan_platform 依赖。把原语单独成头，共享核心
 * 不再被 init 定位层绑架。
 *
 * 访问纪律：自然宽度读；16 位写走 32 位 RMW —— 部分 ECAM 实现只保证
 * 32 位访问。
 */
#include <stdint.h>

namespace r8169 {

inline uint8_t cfg_read8(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint8_t*>(cfg + off);
}

inline uint16_t cfg_read16(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint16_t*>(cfg + off);
}

inline uint32_t cfg_read32(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(cfg + off);
}

inline void cfg_write32(volatile uint8_t* cfg, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(cfg + off) = value;
}

inline void cfg_write16(volatile uint8_t* cfg, uint32_t off, uint16_t value)
{
    const uint32_t aligned = off & ~3u;
    const uint32_t shift   = (off & 2u) * 8u;
    uint32_t v = cfg_read32(cfg, aligned);
    v = (v & ~(0xFFFFu << shift)) | (static_cast<uint32_t>(value) << shift);
    *reinterpret_cast<volatile uint32_t*>(cfg + aligned) = v;
}

}  // namespace r8169
