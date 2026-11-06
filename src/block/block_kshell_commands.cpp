/**
 * @file block_kshell_commands.cpp
 * @brief kshell `blk` 只读命令 —— 新块层（kblk）的第一个真实使用者
 *
 * 为什么只有一个顶层命令 `blk`：
 *   命令表是按 name 注册的红黑树，每多一个命令就多一条永久节点。块设备的
 *   诊断子动作会持续增加，用「首参数分派」把命令表规模钉死在一个。
 *
 * 子命令（都是 SAFE，只读）：
 *   blk list
 *     枚举 NVMe 控制器 → 每个 namespace 的 gendisk → limits/容量。
 *   blk rd <ctrl_index> <ns_index> <lba> <count>
 *     gendisk::whole() 拿整盘窗口，block_device::read() 同步读，
 *     前 64 字节按 16 字节一行十六进制打印。
 *
 * 实现约束（为什么这么写）：
 *   · 缓冲区走 FPA 整页分配：pbuf_t.pbase 必须是设备 DMA 可见的物理地址，
 *     且要满足 limits.dma_alignment（NVMe = MPS = 4096）；页对齐天然满足。
 *     读回后经 PHYACC_VA 主窗口直映射访问，不另建映射。
 *   · 单次读上限 kRdMaxLbas 块：一次要太多页 = 长时间占着页 + 长阻塞；
 *     「分次读」是调用方策略，不是设备正确性上限（见 block_device.hpp 文件头）。
 *   · 页分配失败 / 状态非 ok 都要显式打印并释放，不留半状态。
 */
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"          // token_to_uint64
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"                  // strlen_in_kernel / strcmp_in_kernel
#include "block_device.hpp"
#include "gpt.h"                            // kblk::gpt 只读解析（GPT + 分区项）
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "memory/FreePagesAllocator.h"
#include "memory/phyaddr_accessor.h"
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA

namespace {

constexpr uint64_t kRdMaxLbas  = 64;    ///< 单次读上限（LBA 数），超出提示分次
constexpr uint32_t kDumpBytes  = 64;    ///< 十六进制窗口：前 64 字节
constexpr uint64_t kPageBytes  = 0x1000;

// Linux swap 头（PAGE_SIZE = 4096 的那套布局）：魔数在 PAGE_SIZE-10。
constexpr uint64_t kSwapProbeBytes    = 4096;
constexpr uint32_t kSwapMagicOffset   = 4086;   ///< "SWAPSPACE2"
constexpr uint32_t kSwapVersionOffset = 1024;
constexpr uint32_t kSwapLastPageOffset = 1028;
constexpr uint32_t kSwapUuidOffset    = 1036;
constexpr uint32_t kSwapUuidBytes     = 16;

bool tok_is(const token_t& t, const char* s)
{
    size_t n = strlen_in_kernel(s);
    return (t.len == n) && (strcmp_in_kernel(t.str, s, n) == 0);
}

void blk_list(exec_log_slice& out)
{
    if (NVMe_Controller::node_array == nullptr || NVMe_Controller::controllers_count == 0) {
        out.print(klog::level::WARNING, "[blk] no NVMe controller present\n");
        return;
    }

    uint32_t disks = 0;
    for (uint32_t i = 0; i < NVMe_Controller::controllers_count; ++i) {
        NVMe_Controller* ctrl = NVMe_Controller::node_array[i].controller;
        if (ctrl == nullptr) {
            out.print(klog::level::WARNING, "[blk] ctrl=%u not attached, skip\n", i);
            continue;
        }
        const uint32_t ns_count = ctrl->get_ns_count();
        uint32_t not_ready = 0;
        for (uint32_t j = 0; j < ns_count; ++j) {
            kblk::gendisk* d = ctrl->get_gendisk(j);
            if (d == nullptr) {
                out.print(klog::level::WARNING,
                          "[blk] ctrl=%u ns=%u gendisk=null, skip\n", i, j + 1);
                continue;
            }
            const kblk::limits& lim = d->get_limits();
            // 未就绪（capacity 0）的 gendisk 不是盘：只计数，不缩行。
            // 实测：QEMU 的 Identify Controller 把 NN 报成 64（最大命名空间数），
            // 而实际只有 1 个 namespace 活着；按 NN 枚举时其余 63 个的
            // Identify Namespace 返回全零（nsze=0 → capacity=0）。
            // 正确做法是驱动侧用 Active Namespace List（CNS=02h）枚举——那属于
            // NVMe 驱动，不归本命令；这里只如实跳过并报数，不替驱动猜 ns 数。
            if (lim.logical_block_size == 0 || d->capacity_lbas() == 0) {
                ++not_ready;
                continue;
            }
            out.print(klog::level::INFO,
                      "ctrl=%u ns=%u name=%s lbs=%u cap=%llu max_hw=%llu "
                      "depth=%u flush=%u discard=%u\n",
                      i, j + 1, d->name(),
                      (unsigned)lim.logical_block_size,
                      (unsigned long long)d->capacity_lbas(),
                      (unsigned long long)lim.max_hw_bytes,
                      (unsigned)lim.max_inflight,
                      lim.flush_supported ? 1u : 0u,
                      lim.discard_supported ? 1u : 0u);
            ++disks;
        }
        if (not_ready != 0) {
            out.print(klog::level::WARNING,
                      "[blk] ctrl=%u: %u gendisk(s) not ready (cap=0), skipped\n",
                      i, not_ready);
        }
    }
    out.print(klog::level::INFO, "[blk] %u disk(s)\n", disks);
}

void blk_rd(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 6) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: blk rd <ctrl_index> <ns_index> <lba> <count>\n");
        return;
    }

    uint64_t ctrl_i = 0, ns_i = 0, lba = 0, count = 0;
    if (!token_to_uint64(line->tokens[2], &ctrl_i) ||
        !token_to_uint64(line->tokens[3], &ns_i) ||
        !token_to_uint64(line->tokens[4], &lba) ||
        !token_to_uint64(line->tokens[5], &count)) {
        out.print(klog::level::ERROR, "[ERROR] blk rd: all args must be numbers\n");
        return;
    }
    if (count == 0) {
        out.print(klog::level::ERROR, "[ERROR] blk rd: count must be > 0\n");
        return;
    }
    if (count > kRdMaxLbas) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk rd: count=%llu exceeds %llu, split the read\n",
                  (unsigned long long)count, (unsigned long long)kRdMaxLbas);
        return;
    }
    if (NVMe_Controller::node_array == nullptr || ctrl_i >= NVMe_Controller::controllers_count) {
        out.print(klog::level::ERROR, "[ERROR] blk rd: ctrl_index out of range\n");
        return;
    }
    NVMe_Controller* ctrl = NVMe_Controller::node_array[ctrl_i].controller;
    if (ctrl == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] blk rd: ctrl=%llu not attached\n",
                  (unsigned long long)ctrl_i);
        return;
    }
    kblk::gendisk* d = ctrl->get_gendisk((uint32_t)ns_i);
    if (d == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] blk rd: ns_index out of range\n");
        return;
    }
    const kblk::limits& lim = d->get_limits();
    if (lim.logical_block_size == 0) {
        out.print(klog::level::ERROR, "[ERROR] blk rd: device not ready (lbs=0)\n");
        return;
    }

    const uint64_t bytes = count * (uint64_t)lim.logical_block_size;
    const uint64_t alloc_bytes = ((bytes + kPageBytes - 1) / kPageBytes) * kPageBytes;

    KURD_t kurd{};
    phyaddr_t pa = FreePagesAllocator::alloc(alloc_bytes, BUDDY_ALLOC_DEFAULT_FLAG,
                                             page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk rd: page alloc failed (%llu bytes)\n",
                  (unsigned long long)alloc_bytes);
        return;
    }

    kblk::block_device dev = d->whole();
    kblk::status st = dev.read(lba, count, kblk::pbuf_t{pa, bytes});
    if (st != kblk::status::ok) {
        out.print(klog::level::ERROR, "[ERROR] blk rd: %s\n", kblk::status_name(st));
        (void)FreePagesAllocator::free(pa, alloc_bytes);
        return;
    }

    out.print(klog::level::INFO,
              "ctrl=%llu ns=%u lba=%llu count=%llu lbs=%u bytes=%llu\n",
              (unsigned long long)ctrl_i, (unsigned)ns_i + 1u,
              (unsigned long long)lba, (unsigned long long)count,
              (unsigned)lim.logical_block_size, (unsigned long long)bytes);

    const uint8_t* buf = (const uint8_t*)PHYACC_VA(pa);
    const uint32_t dump = (bytes < kDumpBytes) ? (uint32_t)bytes : kDumpBytes;
    char row[16 * 3 + 1];
    for (uint32_t off = 0; off < dump; off += 16) {
        uint32_t n = 0;
        const uint32_t end = (off + 16 <= dump) ? off + 16 : dump;
        for (uint32_t k = off; k < end; ++k) {
            static const char hex[] = "0123456789abcdef";
            row[n++] = hex[(buf[k] >> 4) & 0xF];
            row[n++] = hex[buf[k] & 0xF];
            row[n++] = ' ';
        }
        row[n] = '\0';
        out.print(klog::level::INFO, "%04x: %s\n", off, row);
    }
    // 缓冲区尾部 16 字节：MBR/GPT 的签名（55 aa）落在扇区最后两字节，
    // 只看前 64 字节会漏掉它，所以尾巴单独打一行。
    if (bytes > dump) {
        uint32_t off = (bytes > 16) ? (uint32_t)(bytes - 16) : 0;
        uint32_t n = 0;
        for (uint32_t k = off; k < (uint32_t)bytes; ++k) {
            static const char hex[] = "0123456789abcdef";
            row[n++] = hex[(buf[k] >> 4) & 0xF];
            row[n++] = hex[buf[k] & 0xF];
            row[n++] = ' ';
        }
        row[n] = '\0';
        out.print(klog::level::INFO, "tail %04x: %s\n", off, row);
    }
    (void)FreePagesAllocator::free(pa, alloc_bytes);
}

// ── GPT / swap 子命令的小工具 ───────────────────────────────────────────────

/// ctrl/ns → gendisk；失败时打印原因并返回 nullptr。
kblk::gendisk* find_disk(exec_log_slice& out, uint64_t ctrl_i, uint64_t ns_i,
                         const char* who)
{
    if (NVMe_Controller::node_array == nullptr ||
        ctrl_i >= NVMe_Controller::controllers_count) {
        out.print(klog::level::ERROR, "[ERROR] %s: ctrl_index out of range\n", who);
        return nullptr;
    }
    NVMe_Controller* ctrl = NVMe_Controller::node_array[ctrl_i].controller;
    if (ctrl == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] %s: ctrl=%llu not attached\n",
                  who, (unsigned long long)ctrl_i);
        return nullptr;
    }
    kblk::gendisk* d = ctrl->get_gendisk((uint32_t)ns_i);
    if (d == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] %s: ns_index out of range\n", who);
        return nullptr;
    }
    return d;
}

/// GUID 按 UEFI 文本形式打印：前三个字段是小端，其余按字节序。
/// 输出 8-4-4-4-12 大写，36 字符 + NUL。
void guid_to_text(const uint8_t* g, char out[37])
{
    static const char hex[] = "0123456789ABCDEF";
    uint32_t n = 0;
    auto byte = [&](uint8_t b) {
        out[n++] = hex[(b >> 4) & 0xF];
        out[n++] = hex[b & 0xF];
    };
    for (int i = 3; i >= 0; --i) byte(g[i]);
    out[n++] = '-';
    for (int i = 5; i >= 4; --i) byte(g[i]);
    out[n++] = '-';
    for (int i = 7; i >= 6; --i) byte(g[i]);
    out[n++] = '-';
    for (uint32_t i = 8; i < 10; ++i) byte(g[i]);
    out[n++] = '-';
    for (uint32_t i = 10; i < 16; ++i) byte(g[i]);
    out[n] = '\0';
}

/// 小端 32 位读取（swap 头字段）。
uint32_t le32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/// `blk gpt <ctrl> <ns>` —— 打印整盘 GPT 的分区项（只读）。
void blk_gpt(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 4) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: blk gpt <ctrl_index> <ns_index>\n");
        return;
    }
    uint64_t ctrl_i = 0, ns_i = 0;
    if (!token_to_uint64(line->tokens[2], &ctrl_i) ||
        !token_to_uint64(line->tokens[3], &ns_i)) {
        out.print(klog::level::ERROR, "[ERROR] blk gpt: args must be numbers\n");
        return;
    }
    kblk::gendisk* d = find_disk(out, ctrl_i, ns_i, "blk gpt");
    if (d == nullptr) return;

    kblk::block_device dev = d->whole();
    kblk::gpt::table t{};
    kblk::status st = kblk::status::ok;
    if (!kblk::gpt::parse(dev, t, st)) {
        out.print(klog::level::ERROR, "[ERROR] blk gpt: %s (%s)\n",
                  kblk::status_name(st), t.why != nullptr ? t.why : "-");
        return;
    }

    for (uint32_t i = 0; i < t.count; ++i) {
        const kblk::gpt::entry& e = t.entries[i];
        char guid[37];
        guid_to_text(e.type_guid, guid);
        out.print(klog::level::INFO,
                  "idx=%u start=%llu end=%llu type=%s name=%s\n",
                  (unsigned)e.index,
                  (unsigned long long)e.first_lba,
                  (unsigned long long)e.last_lba, guid, e.name);
    }
    out.print(klog::level::INFO, "total=%u collected=%u\n", (unsigned)t.total,
              (unsigned)t.count);
}

/// `blk swap <ctrl> <ns> <first_lba>` —— 读分区前 4096B 校验 Linux swap 头。
/// **只读**：不写任何盘面字节。
void blk_swap(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 5) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: blk swap <ctrl_index> <ns_index> <first_lba>\n");
        return;
    }
    uint64_t ctrl_i = 0, ns_i = 0, first = 0;
    if (!token_to_uint64(line->tokens[2], &ctrl_i) ||
        !token_to_uint64(line->tokens[3], &ns_i) ||
        !token_to_uint64(line->tokens[4], &first)) {
        out.print(klog::level::ERROR, "[ERROR] blk swap: args must be numbers\n");
        return;
    }
    kblk::gendisk* d = find_disk(out, ctrl_i, ns_i, "blk swap");
    if (d == nullptr) return;
    const kblk::limits& lim = d->get_limits();
    if (lim.logical_block_size == 0) {
        out.print(klog::level::ERROR, "[ERROR] blk swap: device not ready (lbs=0)\n");
        return;
    }

    // 512e 盘 = 8 个 LBA，4Kn 盘 = 1 个 LBA；按逻辑块换算凑够 >= 4096 字节。
    const uint64_t count = (kSwapProbeBytes + lim.logical_block_size - 1) /
                           lim.logical_block_size;
    const uint64_t bytes = count * (uint64_t)lim.logical_block_size;
    const uint64_t alloc_bytes = ((bytes + kPageBytes - 1) / kPageBytes) * kPageBytes;

    KURD_t kurd{};
    phyaddr_t pa = FreePagesAllocator::alloc(alloc_bytes, BUDDY_ALLOC_DEFAULT_FLAG,
                                             page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        out.print(klog::level::ERROR, "[ERROR] blk swap: page alloc failed (%llu bytes)\n",
                  (unsigned long long)alloc_bytes);
        return;
    }

    kblk::block_device dev = d->whole();
    kblk::status st = dev.read(first, count, kblk::pbuf_t{pa, bytes});
    if (st != kblk::status::ok) {
        out.print(klog::level::ERROR, "[ERROR] blk swap: %s\n", kblk::status_name(st));
        (void)FreePagesAllocator::free(pa, alloc_bytes);
        return;
    }

    const uint8_t* buf = (const uint8_t*)PHYACC_VA(pa);
    static const char kMagic[] = "SWAPSPACE2";
    bool magic_ok = true;
    for (uint32_t i = 0; i < 10; ++i) {
        if (buf[kSwapMagicOffset + i] != (uint8_t)kMagic[i]) { magic_ok = false; break; }
    }
    const uint32_t version = le32(buf + kSwapVersionOffset);
    if (!magic_ok || version != 1u) {
        out.print(klog::level::ERROR,
                  "not a linux swap: magic=%s version=%u (lba=%llu)\n",
                  magic_ok ? "ok" : "missing", (unsigned)version,
                  (unsigned long long)first);
        (void)FreePagesAllocator::free(pa, alloc_bytes);
        return;
    }

    const uint64_t last_page = le32(buf + kSwapLastPageOffset);
    char uuid[33];
    static const char hex[] = "0123456789abcdef";
    for (uint32_t i = 0; i < 16; ++i) {
        uuid[i * 2]     = hex[(buf[kSwapUuidOffset + i] >> 4) & 0xF];
        uuid[i * 2 + 1] = hex[buf[kSwapUuidOffset + i] & 0xF];
    }
    uuid[32] = '\0';

    out.print(klog::level::INFO,
              "swap: magic=SWAPSPACE2 version=%u last_page=%llu uuid=%s\n",
              (unsigned)version, (unsigned long long)last_page, uuid);
    (void)FreePagesAllocator::free(pa, alloc_bytes);
}

// ── blk wt：swap 分区写入 + 回读自校验 ──────────────────────────────────────
//
// 它是 `blk` 唯一会【写盘面】的子命令，所以风险等级不在顶层命令表里（那会把
// list/rd/gpt/swap 一起变成需确认），而是在 handler 内用
// kshell_v2::confirm_subcommand("blk wt") 做子命令级二次确认。
//
// 安全门（任一不满足即返回，一个字节都不写）：
//   ① part_first 处是 Linux swap 头（magic "SWAPSPACE2" + version == 1）；
//   ② GPT 里存在 first_lba == part_first 的项，用它的 last_lba 算分区块数；
//   ③ rel_lba * lbs >= 4096（首 4096 字节是 swap 头，永不写）；
//   ④ rel_lba + count <= 分区块数；
//   ⑤ 绝对区间不越出 gendisk 容量（块层自己也会拦，这里提前拒，证据更清楚）。
//
// 缓冲区复用规则：读原始内容 → 原地填图案 → 写 → 回读进同一缓冲 → 逐字节比对。
// 这样「原始内容」只在第一次读后打印，之后缓冲被覆盖是有意的（省一次页分配）。

constexpr uint64_t kWtMaxLbas = 64;   ///< 单次写上限（LBA 数）；与 blk rd 的读上限对齐
/// 图案：15 字节（sizeof 含 NUL），循环填满目标区间。任务书写的「16 字节」按
/// 字面串长度落地 —— 汇总行要求的 pattern hex 就是这 15 字节的 30 个字符。
constexpr char     kWtPattern[] = "SPARROWOS-BLK01";
constexpr uint32_t kWtPatternBytes = sizeof(kWtPattern) - 1;

/// 字节序列 → 大写十六进制（out 需 2*n+1 字节）。返回写出的字符数。
uint32_t bytes_to_hex_upper(const uint8_t* p, uint32_t n, char* out)
{
    static const char kHex[] = "0123456789ABCDEF";
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; ++i) {
        out[k++] = kHex[(p[i] >> 4) & 0xF];
        out[k++] = kHex[p[i] & 0xF];
    }
    out[k] = '\0';
    return k;
}

/// 读分区前 >=4096 字节校验 swap 头。ok=false 表示「读都失败」（已打印原因）；
/// ok=true 时 magic/version 由调用方判定并决定怎么拒绝。
struct swap_probe_t {
    bool     ok;
    bool     magic;
    uint32_t version;
};

swap_probe_t probe_swap_header(kblk::block_device& dev, uint64_t first_lba,
                               uint32_t lbs, exec_log_slice& out, const char* who)
{
    swap_probe_t r{false, false, 0};
    const uint64_t count = (kSwapProbeBytes + lbs - 1) / lbs;
    const uint64_t bytes = count * (uint64_t)lbs;
    const uint64_t alloc_bytes = ((bytes + kPageBytes - 1) / kPageBytes) * kPageBytes;

    KURD_t kurd{};
    phyaddr_t pa = FreePagesAllocator::alloc(alloc_bytes, BUDDY_ALLOC_DEFAULT_FLAG,
                                             page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        out.print(klog::level::ERROR, "[ERROR] %s: page alloc failed (%llu bytes)\n",
                  who, (unsigned long long)alloc_bytes);
        return r;
    }
    kblk::status st = dev.read(first_lba, count, kblk::pbuf_t{pa, bytes});
    if (st != kblk::status::ok) {
        out.print(klog::level::ERROR, "[ERROR] %s: swap header read: %s\n",
                  who, kblk::status_name(st));
        (void)FreePagesAllocator::free(pa, alloc_bytes);
        return r;
    }

    const uint8_t* buf = (const uint8_t*)PHYACC_VA(pa);
    static const char kMagic[] = "SWAPSPACE2";
    bool magic_ok = true;
    for (uint32_t i = 0; i < 10; ++i) {
        if (buf[kSwapMagicOffset + i] != (uint8_t)kMagic[i]) { magic_ok = false; break; }
    }
    r.ok = true;
    r.magic = magic_ok;
    r.version = le32(buf + kSwapVersionOffset);
    (void)FreePagesAllocator::free(pa, alloc_bytes);
    return r;
}

/// `blk wt <ctrl> <ns> <part_first_lba> <rel_lba> <count>` —— swap 分区写入 + 回读。
void blk_wt(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 7) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: blk wt <ctrl_index> <ns_index> <part_first_lba> "
                  "<rel_lba> <count>\n");
        return;
    }
    uint64_t ctrl_i = 0, ns_i = 0, part_first = 0, rel = 0, count = 0;
    if (!token_to_uint64(line->tokens[2], &ctrl_i) ||
        !token_to_uint64(line->tokens[3], &ns_i) ||
        !token_to_uint64(line->tokens[4], &part_first) ||
        !token_to_uint64(line->tokens[5], &rel) ||
        !token_to_uint64(line->tokens[6], &count)) {
        out.print(klog::level::ERROR, "[ERROR] blk wt: all args must be numbers\n");
        return;
    }
    if (count == 0 || count > kWtMaxLbas) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk wt: count must be 1..%llu\n",
                  (unsigned long long)kWtMaxLbas);
        return;
    }

    kblk::gendisk* d = find_disk(out, ctrl_i, ns_i, "blk wt");
    if (d == nullptr) return;
    const kblk::limits& lim = d->get_limits();
    if (lim.logical_block_size == 0) {
        out.print(klog::level::ERROR, "[ERROR] blk wt: device not ready (lbs=0)\n");
        return;
    }
    const uint32_t lbs = lim.logical_block_size;
    kblk::block_device dev = d->whole();

    // ── 安全门 ①：分区首部必须是 Linux swap 头 ──
    swap_probe_t sp = probe_swap_header(dev, part_first, lbs, out, "blk wt");
    if (!sp.ok) return;
    if (!sp.magic || sp.version != 1u) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk wt: refused: no linux swap header at lba=%llu "
                  "(magic=%s version=%u)\n",
                  (unsigned long long)part_first, sp.magic ? "ok" : "missing",
                  (unsigned)sp.version);
        return;
    }

    // ── 安全门 ②：GPT 项反查分区大小（first_lba 必须精确命中）──
    kblk::gpt::table t{};
    kblk::status gst = kblk::status::ok;
    if (!kblk::gpt::parse(dev, t, gst)) {
        out.print(klog::level::ERROR, "[ERROR] blk wt: gpt parse: %s (%s)\n",
                  kblk::status_name(gst), t.why != nullptr ? t.why : "-");
        return;
    }
    uint64_t part_lbas = 0;
    for (uint32_t i = 0; i < t.count; ++i) {
        if (t.entries[i].first_lba != part_first) continue;
        if (t.entries[i].last_lba < part_first) break;   // 坏项：区间反向
        part_lbas = t.entries[i].last_lba - part_first + 1;
        break;
    }
    if (part_lbas == 0) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk wt: refused: no GPT entry with first_lba=%llu\n",
                  (unsigned long long)part_first);
        return;
    }

    // ── 安全门 ③：首 4096 字节是 swap 头，永不写 ──
    if (rel > (~(uint64_t)0) / (uint64_t)lbs || rel * (uint64_t)lbs < kSwapProbeBytes) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk wt: refused: rel_lba=%llu lands inside the first "
                  "4096 bytes (swap header)\n", (unsigned long long)rel);
        return;
    }
    // ── 安全门 ④：区间不越出分区 ──
    if (rel + count > part_lbas) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk wt: refused: rel=%llu count=%llu exceeds part_lbas=%llu\n",
                  (unsigned long long)rel, (unsigned long long)count,
                  (unsigned long long)part_lbas);
        return;
    }
    const uint64_t abs_lba = part_first + rel;
    // ── 安全门 ⑤：绝对区间不越出 gendisk 容量 ──
    if (abs_lba + count > d->capacity_lbas()) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk wt: refused: abs_lba=%llu count=%llu exceeds capacity=%llu\n",
                  (unsigned long long)abs_lba, (unsigned long long)count,
                  (unsigned long long)d->capacity_lbas());
        return;
    }

    // 写入前最后一道：子命令级二次确认（顶层命令表里 blk 仍是 SAFE）。
    if (!kshell_v2::confirm_subcommand("blk wt")) {
        out.print(klog::level::WARNING, "[blk wt] denied; nothing written\n");
        return;
    }

    const uint64_t bytes = count * (uint64_t)lbs;
    const uint64_t alloc_bytes = ((bytes + kPageBytes - 1) / kPageBytes) * kPageBytes;
    KURD_t kurd{};
    phyaddr_t pa = FreePagesAllocator::alloc(alloc_bytes, BUDDY_ALLOC_DEFAULT_FLAG,
                                             page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        out.print(klog::level::ERROR,
                  "[ERROR] blk wt: page alloc failed (%llu bytes)\n",
                  (unsigned long long)alloc_bytes);
        return;
    }
    uint8_t* buf = (uint8_t*)PHYACC_VA(pa);

    // ── 步骤 2：先读原始内容（写前证据：必须与图案不同）──
    kblk::status st = dev.read(abs_lba, count, kblk::pbuf_t{pa, bytes});
    if (st != kblk::status::ok) {
        out.print(klog::level::ERROR, "[ERROR] blk wt: pre-read: %s\n",
                  kblk::status_name(st));
        (void)FreePagesAllocator::free(pa, alloc_bytes);
        return;
    }
    out.print(klog::level::INFO,
              "blk wt: ctrl=%llu ns=%llu part_first=%llu rel=%llu count=%llu "
              "abs_lba=%llu lbs=%u bytes=%llu\n",
              (unsigned long long)ctrl_i, (unsigned long long)ns_i,
              (unsigned long long)part_first, (unsigned long long)rel,
              (unsigned long long)count, (unsigned long long)abs_lba,
              (unsigned)lbs, (unsigned long long)bytes);

    char hex[2 * 64 + 1];
    const uint32_t dump = (bytes < 32u) ? (uint32_t)bytes : 32u;
    bytes_to_hex_upper(buf, dump, hex);
    out.print(klog::level::INFO, "original: %s\n", hex);

    // ── 步骤 3：构造图案（循环填满 count*lbs 字节）──
    for (uint64_t i = 0; i < bytes; ++i) {
        buf[i] = (uint8_t)kWtPattern[i % kWtPatternBytes];
    }
    char phex[2 * kWtPatternBytes + 1];
    bytes_to_hex_upper((const uint8_t*)kWtPattern, kWtPatternBytes, phex);
    out.print(klog::level::INFO, "pattern: %s (len=%u, repeated)\n",
              phex, (unsigned)kWtPatternBytes);

    // ── 步骤 4：写入 ──
    st = dev.write(abs_lba, count, kblk::pbuf_t{pa, bytes});
    if (st != kblk::status::ok) {
        out.print(klog::level::ERROR, "[ERROR] blk wt: write: %s\n",
                  kblk::status_name(st));
        (void)FreePagesAllocator::free(pa, alloc_bytes);
        return;
    }

    // ── 步骤 5：回读同一区间（复用缓冲）并逐字节比对 ──
    st = dev.read(abs_lba, count, kblk::pbuf_t{pa, bytes});
    if (st != kblk::status::ok) {
        out.print(klog::level::ERROR, "[ERROR] blk wt: readback: %s\n",
                  kblk::status_name(st));
        (void)FreePagesAllocator::free(pa, alloc_bytes);
        return;
    }
    bytes_to_hex_upper(buf, dump, hex);
    out.print(klog::level::INFO, "readback: %s\n", hex);

    const uint64_t kNone = ~(uint64_t)0;
    uint64_t bad = kNone;
    for (uint64_t i = 0; i < bytes; ++i) {
        if (buf[i] != (uint8_t)kWtPattern[i % kWtPatternBytes]) { bad = i; break; }
    }
    if (bad == kNone) {
        out.print(klog::level::INFO, "verify=PASS\n");
    } else {
        out.print(klog::level::ERROR, "verify=FAIL at off=%llu\n",
                  (unsigned long long)bad);
    }

    // ── 步骤 6：复查 swap 头（走与安全门①相同的检查）──
    swap_probe_t sp2 = probe_swap_header(dev, part_first, lbs, out, "blk wt(recheck)");
    const bool intact = sp2.ok && sp2.magic && sp2.version == 1u;
    out.print(intact ? klog::level::INFO : klog::level::ERROR,
              "swap_header=%s\n", intact ? "intact" : "BROKEN");

    // ── 步骤 7：机器可读汇总（宿主侧按此行对照）──
    out.print(klog::level::INFO,
              "blk wt: ctrl=%llu ns=%llu part_first=%llu rel=%llu count=%llu "
              "abs_lba=%llu bytes=%llu pattern=%s verify=%s swap_header=%s\n",
              (unsigned long long)ctrl_i, (unsigned long long)ns_i,
              (unsigned long long)part_first, (unsigned long long)rel,
              (unsigned long long)count, (unsigned long long)abs_lba,
              (unsigned long long)bytes, phex,
              (bad == kNone) ? "PASS" : "FAIL",
              intact ? "intact" : "BROKEN");

    (void)FreePagesAllocator::free(pa, alloc_bytes);
}

KURD_t cmd_blk(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: blk <list|rd|gpt|swap|wt ...>\n"
                  "        blk list\n"
                  "        blk rd <ctrl_index> <ns_index> <lba> <count>\n"
                  "        blk gpt <ctrl_index> <ns_index>\n"
                  "        blk swap <ctrl_index> <ns_index> <first_lba>\n"
                  "        blk wt <ctrl_index> <ns_index> <part_first_lba> <rel_lba> "
                  "<count>   (DANGEROUS)\n");
        return KURD_t{};
    }
    if (tok_is(line->tokens[1], "list")) {
        blk_list(out);
    } else if (tok_is(line->tokens[1], "rd")) {
        blk_rd(line, out);
    } else if (tok_is(line->tokens[1], "gpt")) {
        blk_gpt(line, out);
    } else if (tok_is(line->tokens[1], "swap")) {
        blk_swap(line, out);
    } else if (tok_is(line->tokens[1], "wt")) {
        blk_wt(line, out);
    } else {
        out.print(klog::level::ERROR, "[ERROR] blk: unknown subcommand\n");
    }
    return KURD_t{};
}

const kshell_v2_cmd_t g_blk_v2_command_table[] = {
    // 顶层仍是 SAFE：list/rd/gpt/swap 只读，不能被一起拖进确认流程。
    // 唯一会写盘面的 `wt` 在 handler 内走 kshell_v2::confirm_subcommand 二次确认。
    {"blk", "Block device commands <list|rd|gpt|swap|wt> (wt is DANGEROUS)",
        cmd_blk, command_risk_level_t::SAFE, false},
};

} // anonymous namespace

void register_blk_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_blk_v2_command_table,
        sizeof(g_blk_v2_command_table) / sizeof(g_blk_v2_command_table[0]));
}
