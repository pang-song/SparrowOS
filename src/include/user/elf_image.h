#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/elf_image.h — VFS ELF 元数据读取器 + 运行期严格校验（H-5）
 *
 * 从 process_create.cpp 拆出（2026-12-08），H-5 起改为三宿主懒加载模型：
 *   · 经调用者 view 打开目标路径（O_RDONLY，不创建），取得 inode 引用；
 *   · 经 vfs_inode_read_kernel 读 ELF header / program header 表（逐条读取，
 *     不整文件拷贝、不分配镜像物理块、无 initramfs/FPA/PHYACC 依赖）；
 *   · 严格校验（不信任文件）：magic/class/data/type/machine/phdr 规则、
 *     逐条 PT_LOAD、全局布局不重叠 + entry 可执行；
 *   · 输出元数据 + 装载文件 inode 引用（vfs_inode_get），失败归还 inode。
 *
 * 本层不做进程构造、不碰调度、不写 kshell 日志（内核 pr_* 除外）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

struct inode_t;
struct vfs_view_t;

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

/* 一次装载的元数据：VFS inode 引用 + 校验产物（不再持有镜像物理拷贝）。
 *
 * D2（2026-12-18）：保留程序头表元数据（e_phoff / e_phentsize / e_phnum），
 * 并在校验通过后按 Linux `fs/binfmt_elf.c` 公式预计算程序头表运行时地址
 * `phdr_addr`（覆盖 e_phoff 的 PT_LOAD：p_vaddr + (e_phoff - p_offset)；
 * 无段覆盖时为 0）。AT_PHDR 直接取 phdr_addr。 */
struct elf_image {
    uint64_t size  = 0;    // 文件字节数（inode i_size 快照）
    uint32_t nload = 0;    // 校验通过的 PT_LOAD 数
    uint64_t entry = 0;    // e_entry（已确认落在可执行 PT_LOAD 内）
    uint64_t e_phoff = 0;       // 程序头表文件偏移
    uint32_t e_phentsize = 0;   // 程序头项大小（校验为 sizeof(Elf64_Phdr)=56）
    uint32_t e_phnum = 0;       // 程序头项数
    uint64_t phdr_addr = 0;     // 程序头表运行时地址；无 PT_LOAD 覆盖 = 0
    load_seg segs[ELF_MAX_LOAD_SEGS];
    inode_t* inode = nullptr;   // 装载文件 inode（持 1 个 VFS 引用）
};

/* 经 view 打开 path（必须是 view 内绝对路径的普通文件）+ 严格校验，一步完成。
 * 语义：读取并校验 ELF 元数据，成功时装满 out 并转移一个 VFS inode 引用。
 * 返回：
 *   0         成功；out 填满且 out->inode 持一个 VFS 引用（调用方负责释放）
 *   -EINVAL   参数非法：out/path 为空或 path 非绝对；或 open 报 EINVAL
 *   -ENOENT   无 view / open 报非 ENOMEM/EINVAL 错误（如路径不存在）
 *   -ENOMEM   open 报 ENOMEM，或镜像超过 ELF_MAX_IMAGE_BYTES
 *   -ENOEXEC  文件非普通文件 / 空文件 / ELF 校验失败
 * 失败副作用：out 被清空（*out = elf_image{}），内部已归还 inode 引用；
 * 无其它副作用，不可重试（除非文件/参数被修正）。
 * 失败诊断细节：对系统调用失败/校验拒绝在源点 pr_err 打印具体原因。 */
int elf_image_load(vfs_view_t* view, const char* path, elf_image* out);

/* 归还装载文件 inode 引用并清空 img（inode == nullptr 时为空操作）。 */
void elf_image_release(elf_image* img);
