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

KURD_t cmd_blk(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: blk <list|rd|gpt|swap ...>\n"
                  "        blk list\n"
                  "        blk rd <ctrl_index> <ns_index> <lba> <count>\n"
                  "        blk gpt <ctrl_index> <ns_index>\n"
                  "        blk swap <ctrl_index> <ns_index> <first_lba>\n");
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
    } else {
        out.print(klog::level::ERROR, "[ERROR] blk: unknown subcommand\n");
    }
    return KURD_t{};
}

const kshell_v2_cmd_t g_blk_v2_command_table[] = {
    {"blk", "Block device read-only commands <list|rd|gpt|swap>",
        cmd_blk, command_risk_level_t::SAFE, false},
};

} // anonymous namespace

void register_blk_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_blk_v2_command_table,
        sizeof(g_blk_v2_command_table) / sizeof(g_blk_v2_command_table[0]));
}
