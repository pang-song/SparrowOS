/**
 * rfs_file.cpp — W5 文件数据面：inline / direct 的 pwrite / pread 全语义
 *
 * 对照实现（只读参考，不复制类）：
 *   ravenfs/juvenile_god/direct_file_ops.cpp
 *     · ftype()                    → file_shape_of()
 *     · df_pipeline() phase1/3/4   → 本文件的 inline 迁出 / direct 原地写 /
 *                                    尾锚定扩尾 / 新 run 重拷
 *     · direct_file_pread()        → file_pread()
 *   盘结构真值：<ravenfs/disk_struct_v2.0.h>
 *     · raven_Inode_t.inline_data[160]；size ≤ 160 = inline
 *     · word1 bit6 = is_data_root_direct；data_root = 连续 run 的 FS_block 基块
 *
 * 本层只改句柄里的 inode 映像；数据块立即落盘，inode 由 entity close/析构提交。
 * 失败一律先回滚本次分配（free_run）再返回，句柄 inode 保持旧态。
 *
 * freestanding 纪律（宪法 §3）：只用 __builtin_memcpy / __builtin_memset，
 * 不用 __builtin_memmove（W3 实测会落成 libc memmove，init.elf 链接失败）。
 * 本文件的拷贝区间互不重叠，普通 memcpy 语义足够。
 */
#include "init/ravenfs/rfs_file.h"

namespace rfs {
namespace {

constexpr uint64_t fb          = fs_block_bytes;          /* 4096 */
constexpr uint64_t inline_cap  = file_inline_capacity;    /* 160  */

inline uint64_t ceil_blocks(uint64_t bytes)
{
    return bytes / fb + ((bytes % fb) != 0 ? 1u : 0u);
}

inline uint64_t min_u64(uint64_t a, uint64_t b) { return (a < b) ? a : b; }

/// PTR_INVALID 的两种历史写法：全 1（mkfs）与低 52 位全 1（god 比较口径）
inline bool ptr_is_invalid(uint64_t v)
{
    return v == PTR_INVALID || v == (uint64_t)(PTR_INVALID & RFS_MASK52);
}

/**
 * 在既有 direct run 内把字节域 [from, to) 清零（读-改-写，不碰相邻字节）。
 * from/to 是文件内绝对字节偏移；调用方保证落在 [0, blocks*4096)。
 */
bool zero_direct_range(io& I, uint64_t base, uint64_t from, uint64_t to)
{
    uint8_t blk[fb];
    while (from < to) {
        const uint64_t b   = from / fb;
        const uint64_t lo  = from % fb;
        uint64_t       n   = fb - lo;
        if (n > to - from) n = to - from;
        if (!I.read_block(base + b, blk)) return false;
        __builtin_memset(blk + lo, 0, n);
        if (!I.write_block(base + b, blk)) return false;
        from += n;
    }
    return true;
}

/**
 * 在既有 direct run 的旧块上写用户字节域 [from, to)：
 *   · 整块覆盖 → 走 io.write_blocks 批量直写（不读旧块）；
 *   · 部分块   → 读-改-写（不覆盖块内相邻数据）。
 * to ≤ blocks*4096（调用方先裁剪）。
 */
bool write_direct_range(io& I, uint64_t base, uint64_t from, uint64_t to,
                        const uint8_t* src)
{
    uint8_t blk[fb];
    const uint64_t src0 = from;
    while (from < to) {
        const uint64_t b  = from / fb;
        const uint64_t lo = from % fb;
        uint64_t       n  = fb - lo;
        if (n > to - from) n = to - from;

        if (lo == 0 && n == fb) {
            /* 连续整块：一次交给 io（内部按 64KB scratch 分片） */
            uint64_t run = (to - from) / fb;
            if (!I.write_blocks(base + b, run, src + (from - src0))) return false;
            from += run * fb;
            continue;
        }
        if (!I.read_block(base + b, blk)) return false;
        __builtin_memcpy(blk + lo, src + (from - src0), n);
        if (!I.write_block(base + b, blk)) return false;
        from += n;
    }
    return true;
}

/**
 * 新分配区间 [b0, b1)（物理 base + b）逐块从**零**组装再叠加用户数据：
 *   · 新块未写区必须读 0（direct 态洞零垫底，draft §5.3）；
 *   · 用户写域整块覆盖时批量直写（等价于“零垫底后全块覆盖”，省一次读）。
 * 该函数用于尾锚定成功后的新块段；旧块不在此列。
 */
bool write_new_suffix(io& I, uint64_t base, uint64_t b0, uint64_t b1,
                      uint64_t offset, uint64_t end, const uint8_t* user)
{
    if (b0 >= b1) return true;
    const uint64_t ub0 = offset / fb;
    const uint64_t ub1 = (end - 1) / fb;
    uint8_t blk[fb];

    uint64_t b = b0;
    while (b < b1) {
        const bool pure = (b >= ub0 && b <= ub1 && offset <= b * fb &&
                           end >= (b + 1) * fb);
        if (pure) {
            uint64_t run = 1;
            while (b + run < b1) {
                const uint64_t nb = b + run;
                if (!(nb >= ub0 && nb <= ub1 && offset <= nb * fb &&
                      end >= (nb + 1) * fb))
                    break;
                ++run;
            }
            if (!I.write_blocks(base + b, run, user + (b * fb - offset)))
                return false;
            b += run;
            continue;
        }
        __builtin_memset(blk, 0, fb);
        if (b >= ub0 && b <= ub1) {
            const uint64_t ws = (offset > b * fb) ? offset : b * fb;
            const uint64_t we = (end < (b + 1) * fb) ? end : (b + 1) * fb;
            if (we > ws)
                __builtin_memcpy(blk + (ws - b * fb), user + (ws - offset), we - ws);
        }
        if (!I.write_block(base + b, blk)) return false;
        ++b;
    }
    return true;
}

/**
 * 整段新 run 的内容构建（inline 迁出 / direct 尾被占后换 run）：
 *   · [0, old_blocks) 旧内容：inline 仅 block0 的前 old_size 字节；direct 逐块
 *     读旧 run（尾块越 EOF 的残留必须清零，保证新 run 的 [size, 块上界) 读 0）；
 *   · 其余块从零开始；用户写域最后叠加。
 * 旧块被用户整块覆盖时跳过读旧数据（内容会被完全替换）。
 */
struct new_run_plan {
    uint64_t base        = 0;
    uint64_t blocks      = 0;
    bool     from_inline = false;
    const uint8_t* old_inline = nullptr;   ///< inode.inline_data（from_inline 时）
    uint64_t old_size    = 0;
    uint64_t old_base    = 0;              ///< 旧 direct run 基块（!from_inline 时）
    uint64_t old_blocks  = 0;
    uint64_t offset      = 0;
    uint64_t end         = 0;
    const uint8_t* user  = nullptr;
};

bool build_new_run(io& I, const new_run_plan& p)
{
    const uint64_t ub0 = p.offset / fb;
    const uint64_t ub1 = (p.end - 1) / fb;
    uint8_t blk[fb];

    uint64_t b = 0;
    while (b < p.blocks) {
        const bool pure = (b >= ub0 && b <= ub1 && p.offset <= b * fb &&
                           p.end >= (b + 1) * fb);
        if (pure) {
            uint64_t run = 1;
            while (b + run < p.blocks) {
                const uint64_t nb = b + run;
                if (!(nb >= ub0 && nb <= ub1 && p.offset <= nb * fb &&
                      p.end >= (nb + 1) * fb))
                    break;
                ++run;
            }
            if (!I.write_blocks(p.base + b, run, p.user + (b * fb - p.offset)))
                return false;
            b += run;
            continue;
        }

        __builtin_memset(blk, 0, fb);
        if (p.from_inline) {
            if (b == 0 && p.old_size > 0) {
                const uint64_t n = min_u64(p.old_size, inline_cap);
                __builtin_memcpy(blk, p.old_inline, n);
            }
        } else if (b < p.old_blocks) {
            if (!I.read_block(p.old_base + b, blk)) return false;
            /* 旧文件尾块越 EOF 的残留不能带进新 run（direct 洞必须读 0） */
            if (b + 1 == p.old_blocks && (p.old_size % fb) != 0)
                __builtin_memset(blk + (p.old_size % fb), 0, fb - (p.old_size % fb));
        }
        if (b >= ub0 && b <= ub1) {
            const uint64_t ws = (p.offset > b * fb) ? p.offset : b * fb;
            const uint64_t we = (p.end < (b + 1) * fb) ? p.end : (b + 1) * fb;
            if (we > ws)
                __builtin_memcpy(blk + (ws - b * fb), p.user + (ws - p.offset),
                                 we - ws);
        }
        if (!I.write_block(p.base + b, blk)) return false;
        ++b;
    }
    return true;
}

} // namespace

file_shape file_shape_of(const raven_Inode_t& in)
{
    /* god ftype：size 优先；direct 位只在 size > 160 时有意义 */
    if (in.size <= inline_cap) return file_shape::inline_file;
    return RFS_INO1_GET_DIRECT(in.word1) ? file_shape::direct : file_shape::extent;
}

bool file_direct_run(const raven_Inode_t& in, uint64_t* base, uint64_t* blocks)
{
    if (file_shape_of(in) != file_shape::direct) return false;
    if (ptr_is_invalid(in.data_root)) return false;
    if (base != nullptr)   *base   = in.data_root;
    if (blocks != nullptr) *blocks = ceil_blocks(in.size);
    return true;
}

int64_t file_pwrite(mount& m, raven_Inode_t& in, uint64_t offset,
                    const void* buf, uint64_t len, run_ref* superseded)
{
    if (superseded != nullptr) *superseded = run_ref{};
    if (len == 0) return 0;                       /* POSIX：零长写不扩文件 */
    if (buf == nullptr) return -RC_ERR_STATE;
    if (len > (uint64_t)INT64_MAX) return -RC_ERR_STATE;
    if (offset > ~0ULL - len) return -RC_ERR_STATE;

    const uint32_t type = RFS_INO1_GET_TYPE(in.word1);
    if (type == INODE_TYPE_DIR) return -RC_ERR_IS_DIR;
    if (type != INODE_TYPE_REGULAR) return -RC_ERR_STATE;

    const uint8_t* user = static_cast<const uint8_t*>(buf);
    const uint64_t end  = offset + len;
    const uint64_t newsize = (end > in.size) ? end : in.size;
    const file_shape shape = file_shape_of(in);

    /* ── inline：容量内直接写；溢出部分触发 inline → direct 迁出 ── */
    if (shape == file_shape::inline_file) {
        if (newsize <= inline_cap) {
            if (offset > in.size)
                __builtin_memset(in.inline_data + in.size, 0, (uint64_t)(offset - in.size));
            __builtin_memcpy(in.inline_data + offset, user, len);
            in.size = newsize;
            return (int64_t)len;
        }

        /* 迁出：一次分配整域 [0, newceil)（god phase1 inline 分支的 direct 候选）。
         * 分配失败返回 NO_BLOCK，inline 原内容一个字节不动。 */
        const uint64_t newceil = ceil_blocks(newsize);
        uint64_t base = 0;
        const int rc = m.blk_alloc_.alloc_contiguous(newceil, &base);
        if (rc != RC_OK) return -rc;              /* 含 RC_ERR_NO_BLOCK */

        new_run_plan plan{};
        plan.base        = base;
        plan.blocks      = newceil;
        plan.from_inline = true;
        plan.old_inline  = in.inline_data;
        plan.old_size    = in.size;
        plan.offset      = offset;
        plan.end         = end;
        plan.user        = user;

        if (!build_new_run(m.io_, plan)) {
            (void)m.blk_alloc_.free_run(base, newceil);   /* 逆序回滚分配账本 */
            return -RC_ERR_IO;
        }
        /* 提交到句柄映像（真正落盘在 entity close/析构） */
        in.size      = newsize;
        in.data_root = base;
        RFS_INO1_SET_DIRECT(in, 1);
        return (int64_t)len;
    }

    /* ── extent：W6 的 B+tree 映射面，W5 不实现 ── */
    if (shape == file_shape::extent) return -RC_ERR_NOT_SUPPORTED;

    /* ── direct ── */
    if (ptr_is_invalid(in.data_root)) return -RC_ERR_STATE;
    const uint64_t base    = in.data_root;
    const uint64_t oldceil = ceil_blocks(in.size);
    const uint64_t newceil = ceil_blocks(newsize);

    /* (a) 覆盖写 / 增长未跨块界：零新段，原地 RMW，不重拷旧数据 */
    if (newceil <= oldceil) {
        /* 越过 EOF 的写必须先把 [size, offset) 洞零垫底 */
        if (offset > in.size) {
            if (!zero_direct_range(m.io_, base, in.size, offset)) return -RC_ERR_IO;
        }
        if (!write_direct_range(m.io_, base, offset, end, user)) return -RC_ERR_IO;
        in.size = newsize;
        return (int64_t)len;
    }

    /* (b) 增长：先尝试物理尾原地扩（occupy_tail 前缀认领） */
    const uint64_t extra = newceil - oldceil;
    const uint64_t tail  = base + oldceil;            /* 旧 run 的物理尾后一块 */
    const uint64_t avail = (tail < m.blk_alloc_.data_end()) ? m.blk_alloc_.data_end() - tail : 0;
    uint64_t got = 0;
    int orc = RC_ERR_NO_BLOCK;
    if (extra <= avail) {
        /* occupy_tail(after_base = 旧 run 最后一块) 从 after_base+1 起认领 */
        orc = m.blk_alloc_.occupy_tail(base + oldceil - 1, extra, &got);
        if (orc == RC_ERR_IO || orc == RC_ERR_STATE) return -orc;
    }

    if (orc == RC_OK && got == extra) {
        /* 尾贴成功：零新块 + 旧块 RMW，不重拷旧数据 */
        if (offset > in.size) {
            const uint64_t old_gap_end = min_u64(offset, oldceil * fb);
            if (!zero_direct_range(m.io_, base, in.size, old_gap_end)) {
                (void)m.blk_alloc_.free_run(tail, got);
                return -RC_ERR_IO;
            }
        }
        if (!write_new_suffix(m.io_, base, oldceil, newceil, offset, end, user)) {
            (void)m.blk_alloc_.free_run(tail, got);
            return -RC_ERR_IO;
        }
        const uint64_t old_user_end = min_u64(end, oldceil * fb);
        if (offset < old_user_end) {
            if (!write_direct_range(m.io_, base, offset, old_user_end, user)) {
                (void)m.blk_alloc_.free_run(tail, got);
                return -RC_ERR_IO;
            }
        }
        in.size = newsize;
        return (int64_t)len;
    }

    /* 部分认领也走整段换 run（W5 无 extent）：先归还本次认领的前缀，
     * 它们从未被 inode 引用，free 是安全的；inode 仍指旧 run。 */
    if (got > 0) (void)m.blk_alloc_.free_run(tail, got);

    /* (c) 尾被占 / 认领不足 → 新连续 run + 拷旧数据（O(n)，仅此一次） */
    uint64_t nb = 0;
    const int rc = m.blk_alloc_.alloc_contiguous(newceil, &nb);
    if (rc != RC_OK) return -rc;                  /* W5：extent 回退留给 W6 */

    new_run_plan plan{};
    plan.base       = nb;
    plan.blocks     = newceil;
    plan.old_base   = base;
    plan.old_blocks = oldceil;
    plan.old_size   = in.size;
    plan.offset     = offset;
    plan.end        = end;
    plan.user       = user;

    if (!build_new_run(m.io_, plan)) {
        (void)m.blk_alloc_.free_run(nb, newceil);
        return -RC_ERR_IO;
    }

    in.size      = newsize;
    in.data_root = nb;
    RFS_INO1_SET_DIRECT(in, 1);

    /* 旧 run 必须等新 inode 提交后再释放（draft §5.1：先写引用，后 free）。
     * 调用方（entity）把 free 挂到 close/析构；直接调用方若不给账本，只能就地
     * 释放——此时 inode 尚未落盘，属调用方选择的风险路径。 */
    if (superseded != nullptr) {
        superseded->base   = base;
        superseded->blocks = oldceil;
    } else {
        (void)m.blk_alloc_.free_run(base, oldceil);
    }
    return (int64_t)len;
}

int64_t file_pread(mount& m, const raven_Inode_t& in, uint64_t offset,
                   void* buf, uint64_t len)
{
    if (len == 0) return 0;
    if (buf == nullptr) return -RC_ERR_STATE;
    if (len > (uint64_t)INT64_MAX) return -RC_ERR_STATE;
    if (offset > ~0ULL - len) return -RC_ERR_STATE;

    const uint32_t type = RFS_INO1_GET_TYPE(in.word1);
    if (type == INODE_TYPE_DIR) return -RC_ERR_IS_DIR;
    if (type != INODE_TYPE_REGULAR) return -RC_ERR_STATE;

    if (offset >= in.size) return 0;              /* 越 EOF：正常短读 0 */
    uint64_t n = in.size - offset;
    if (n > len) n = len;

    uint8_t* dst = static_cast<uint8_t*>(buf);
    const file_shape shape = file_shape_of(in);

    if (shape == file_shape::inline_file) {
        __builtin_memcpy(dst, in.inline_data + offset, n);
        return (int64_t)n;
    }
    if (shape == file_shape::extent) return -RC_ERR_NOT_SUPPORTED;   /* W6 */
    if (ptr_is_invalid(in.data_root)) return -RC_ERR_STATE;

    const uint64_t base = in.data_root;
    uint8_t blk[fb];
    uint64_t done = 0;
    while (done < n) {
        const uint64_t abs = offset + done;
        const uint64_t b   = abs / fb;
        const uint64_t lo  = abs % fb;
        uint64_t       chunk = fb - lo;
        if (chunk > n - done) chunk = n - done;
        if (!m.io_.read_block(base + b, blk)) return -RC_ERR_IO;
        __builtin_memcpy(dst + done, blk + lo, chunk);
        done += chunk;
    }
    return (int64_t)n;
}

} // namespace rfs
