#pragma once
/**
 * rfs_host_env.h — 宿主测试专用的一份完整 `rfs_env_t`
 *
 * ⚠ 适用范围：**只给 `tests/host/` 下的宿主单测用**。世界镜像的 env 在
 *   `src/fs/rfs_kshell/rfs_platform_kernel.cpp` / `src/init/ravenfs/rfs_platform_init.cpp`
 *   / `src/panic/rfs_platform_panic.cpp`，它们各有自己的页框池与物理窗。
 *
 * 本资产的口径（与 `ravenfs_trimmed_selftest.cpp` 的宿主平台钩子一致）：
 *   · **VA == PA**：`page` 表用 `posix_memalign` 拿 4K 页框，返回
 *     `(uintptr_t)ptr >> 12`；`window` 的 `ram_va(pa)` 直接把 `pa` 当地址返回。
 *     于是宿主 fake 设备把 `pa` 当普通指针读写，与真机 DMA 的地址流向同形。
 *   · 页框大小恒 4K（`pg_size_log2 = 12`），`align_log2` 是 **ppn 坐标**上的
 *     对齐（字节对齐 = `1 << (12 + align_log2)`），与 `env_properties.h` 的
 *     `page_alloc_env_t` 契约一致。
 *   · `heap` 表是 malloc/aligned_alloc 后端：OOM 返回 `nullptr`（可回滚），
 *     `free` 接受同表所有 alloc 系的原返回值。
 *   · `log` 写 stderr；`clock` 用 `clock_gettime(CLOCK_REALTIME)`。
 *
 * 返回值是**进程生命周期**的 const 指针（内部一组静态表），调用方借入即可，
 * 不要释放、不要改。`rfs_env_complete()` 恒为 true。
 *
 * 同 TU 里还提供 `rfs::platform_*` 四个宿主桩（VA==PA）——rfs 核心在
 * `env == nullptr` 的迁移期分支上仍引用这些符号，宿主测试必须有人定义它们。
 */
#include "init/ravenfs/rfs_env.h"

/**
 * 取得宿主测试用的完整 env。
 * @return 非空、五张表齐全的 const 指针（进程生命周期）。
 */
const rfs_env_t* rfs_host_env();
