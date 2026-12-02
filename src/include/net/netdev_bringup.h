#pragma once
/**
 * netdev_bringup.h — NIC 装配层（SpDB 前端唯一允许的「谁上电」入口）
 *
 * 定位
 * ----
 *   `src/net/spdb/` 的协议前端只认识 `net::device`，不 include 任何具体驱动头。
 *   把「按驱动名扫 PCIe → 构造静态实例 → 上电 → ready」这一串装配决策集中到
 *   本模块，前端只拿到一个已经 ready 的 `net::device*`。
 *
 * 边界
 * ----
 *   · 只支持 e1000e / r8169 两个驱动名；其它名字返回 nullptr；
 *   · 同型号多张卡取第一张并落一行 kout 日志（v1 不做 BDF 选择器）；
 *   · 失败原因（没扫到 / probe 失败 / 固件缺失）落 kout；前端只看到 nullptr；
 *   · `claimed()` 给 kshell 命令面用：前端已经占用的驱动实例不允许再被
 *     `e1000e online` / `r8169 online` 重新 probe，也不允许 offline 拆数据面。
 */
#include "net/net_device.h"

namespace netdev {

/// 按驱动名装配并上电；只有 `ready()` 的实例才返回指针。失败返回 nullptr。
net::device* bring_up(const char* driver);

/// 前端是否已经占用该驱动实例（按驱动短名比较）。
bool claimed(const char* driver);

/// 前端释放 claim（只清占用标记，不 offline、不释放设备对象）。
/// 工厂失败回滚 / 会话收摊时调用；之后 kshell 命令可以重新接管设备。
void release(const char* driver);

}  // namespace netdev
