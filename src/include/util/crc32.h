#pragma once
/**
 * crc32.h — 反射多项式 0xEDB88320 的 CRC32（init.elf / panic.elf / 宿主共用）
 *
 * 盘侧 mkfs / sbinfo 用的就是这一条：RavenFS superblock、fr 快照、
 * GPT 头与项数组都按它校验。之前实现锁在 `rfs_mount.cpp` 的匿名命名空间里，
 * GPT 解析要复用时只能再抄一份；一处算法两个副本 = 迟早漂移，所以提成独立 TU。
 *
 * API 分一次性与流式两种：
 *   compute() —— 连续内存一把算完（RavenFS 现有调用点保持不变）；
 *   begin()/update()/finish() —— GPT 项数组可能大于一块临时缓冲，必须边读边算。
 *
 * 纪律：
 *   · 表用零初始化静态数组 + 惰性建表，不产生全局 C++ 构造函数；
 *   · 单线程世界使用（init / panic 均如此）；宿主测试多线程首次并发调用
 *     不在契约内，需要时在测试入口先预热一次。
 *   · 不做端序转换：调用方保证 bytes 就是盘上字节序。
 */
#include <stdint.h>

namespace crc32 {

/// 一次性计算：等价于 begin() + update() + finish()。
uint32_t compute(const void* data, uint64_t len);

/// 流式计算起点（内部状态已取反）。
uint32_t begin();

/// 追加一段字节。
uint32_t update(uint32_t state, const void* data, uint64_t len);

/// 收尾（再次取反）。
uint32_t finish(uint32_t state);

} // namespace crc32
