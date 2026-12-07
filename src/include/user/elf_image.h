#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/elf_image.h — initramfs 镜像解包 + 运行期严格 ELF 校验（draft）
 *
 * 从 process_create.cpp 拆出（2026-12-08）：
 *   · 取文件 / FPA exact 解包 / 拷贝 → elf_image_load
 *   · 严格校验（不信任文件）        → elf_validate
 *   · 失败 / 收尾归还镜像           → elf_image_release
 *
 * 本层不做进程构造、不碰调度、不写 kshell 日志（内核 pr_* 除外）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "abi/os_error_definitions.h"   // KURD_t

struct load_seg {
    uint64_t vaddr;
    uint64_t vend;
    uint64_t offset;
    uint64_t filesz;
    uint64_t memsz;
    uint32_t flags;   // PF_R / PF_W / PF_X
};

inline constexpr uint32_t ELF_MAX_LOAD_SEGS   = 32;
inline constexpr uint32_t ELF_MAX_PHNUM       = 4096;
inline constexpr uint64_t ELF_MAX_IMAGE_BYTES = 1ull << 30;   // 1 GiB 上限
inline constexpr uint64_t ELF_PAGE_SIZE       = 0x1000ull;
inline constexpr uint64_t ELF_PAGE_MASK       = ELF_PAGE_SIZE - 1;

/* 一次装载的完整输入：镜像本体 + 校验产物。 */
struct elf_image {
    uint64_t pbase = 0;   // FPA exact 物理基址（经 PHYACC_VA 访问）
    uint64_t size  = 0;   // 文件字节数
    uint64_t pages = 0;   // 4K 页数（exact 释放用）
    uint32_t nload = 0;   // 校验通过的 PT_LOAD 数
    uint64_t entry = 0;   // e_entry（已确认落在可执行 PT_LOAD 内）
    load_seg segs[ELF_MAX_LOAD_SEGS];
};

/* 查表 + FPA exact 解包 + 拷贝 + 严格校验，一步完成。
 * 成功：out 填满；失败：out 不被引用，内部已归还镜像。 */
KURD_t elf_image_load(const char* path, elf_image* out);

/* 只做校验（img 为可读 VA）。why 返回失败原因字面量（可 nullptr）。 */
KURD_t elf_validate(const uint8_t* img, uint64_t size,
                    load_seg* segs, uint32_t& nload,
                    uint64_t& entry, const char** why);

/* 归还镜像（pbase == 0 时为空操作）。 */
void elf_image_release(elf_image* img);
