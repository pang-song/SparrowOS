/**
 * e1000e_kshell_commands.cpp — kshell `e1000e` 命令面（第一跳：TX 闭环）
 *
 * 本文件只做编排与输出，不含任何寄存器时序（时序归 device_v1.cpp）。
 * 子命令：
 *   e1000e online [BDF]   定位 → 静默 → TX 环就绪（对象只构造一次，之后复用）
 *                         省略 BDF 时按 class 02/00 + vendor Intel 自动定位，
 *                         让 CI（QEMU 82574L）与实体机（I219）共用同一份脚本；
 *                         自动定位只负责找 BDF，家族门禁由 probe() 的写段入口判定。
 *   e1000e offline        停 TX → 零环回读 → 释放环内存 → quiesced
 *   e1000e phy [BDF]      只读取证（H0）：PHY ID + FWSM/EXTCNF/CTRL/STATUS/
 *                         RAR0/PBA；没有已映射对象时用只读临时挂载
 *   e1000e phyrd <page> <reg>   H1：经 family profile 读一条 PHY 寄存器
 *   e1000e phywr <page> <reg> <value>
 *                         H1：经 family profile 写一条 PHY 寄存器（DANGEROUS），
 *                         写完回读校验；没有 profile（I219）时明确报错
 *   e1000e tx <len> <n>   提交一批 n 帧（同一块 DMA 缓冲），tx_wait_on 轮询完成
 *   e1000e status         phase / 设备 ID / link 观测 / TX 统计 / 关键寄存器
 *   e1000e regs           寄存器快照（诊断用，不做写操作）
 *
 * 第一跳刻意不提供 irq / rx / nvm：`IMC=~0` 恒关，纯粹用轮询验证
 * 「提交 → 硬件写回 DD → 回收 → handle 完成」这条闭环。
 * H1 起 `status` 会打印 link 观测（BMSR + STATUS），但 link **不参与**
 * online 的成败判断。
 *
 * 对象存放：`e1000e_device_v1_t` 内含自指针位图，禁止拷贝/移动，也不能靠
 * 全局 C++ 构造函数。这里用静态存储 + placement new，且**只在 online 时
 * 构造一次**：offline/probe 循环复用同一个对象，generation 不被清零。
 */
#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

#include "arch/x86_64/PCIe/pcie_config.h"
#include "Scheduler/kthread_abi.h"               // creat_kthread / kthread_sleep
#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"
#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"  // ICR/IMS 位
#include "arch/x86_64/cpuid_intel.h"             // fast_get_processor_id
#include "log/exec_log_slice.h"
#include "log/printk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/kpoolmemmgr.h"                  // placement new
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA
#include "memory/memory_base.h"
#include "shell/kshell_commands.h"
#include "shell/kshell_v2.h"
#include "abi/os_error_definitions.h"        // set_result_fail_and_error_level

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;

// IEEE 802.3 clause 22 位（Linux e1000e phy.h：BMCR_PDOWN / BMSR_LSTATUS）。
// 只用于 `e1000e phy` 的行内解码；寄存器访问在 device_v1.cpp。
constexpr uint16_t kBmcrPdown   = 0x0800;
constexpr uint16_t kBmsrLstatus = 0x0004;

/// kshell handler 的失败返回：result 字段非 0，脚本前端据此计入 failed。
KURD_t fail() { return set_result_fail_and_error_level(KURD_t{}); }

// ── 静态设备实例 ──────────────────────────────────────────────────
alignas(64) uint8_t g_dev_storage[sizeof(e1000e_device_v1_t)];
e1000e_device_v1_t* g_dev = nullptr;
pcie_cfg::bdf_t     g_bdf{};

// ── TX 用例的帧缓冲（一页 DMA，多个描述符共享同一块内容）──────────
phyaddr_t g_frame_pa = 0;
uint8_t*  g_frame_va = nullptr;
uint64_t  g_frame_bytes = 0;

constexpr uint64_t kFrameBufferBytes = 4096;
constexpr uint16_t kTxCaseMaxFrames = 200;

bool same_bdf(const pcie_cfg::bdf_t& a, const pcie_cfg::bdf_t& b)
{
    return a.seg == b.seg && a.bus == b.bus && a.dev == b.dev && a.func == b.func;
}

const char* phase_name(e1000e_device_v1_t::phase_t p)
{
    switch (p) {
    case e1000e_device_v1_t::phase_t::absent:    return "absent";
    case e1000e_device_v1_t::phase_t::located:   return "located";
    case e1000e_device_v1_t::phase_t::quiesced:  return "quiesced";
    case e1000e_device_v1_t::phase_t::phy_ready: return "phy_ready";
    case e1000e_device_v1_t::phase_t::tx_ready:  return "tx_ready";
    case e1000e_device_v1_t::phase_t::failed:    return "failed";
    default:                                     return "?";
    }
}

const char* link_name(e1000e_device_v1_t::link_state_t s)
{
    switch (s) {
    case e1000e_device_v1_t::link_state_t::unknown: return "unknown";
    case e1000e_device_v1_t::link_state_t::down:    return "down";
    case e1000e_device_v1_t::link_state_t::up:      return "up";
    default:                                        return "?";
    }
}

bool tok_is(const token_t& t, const char* s)
{
    if (t.str == nullptr || s == nullptr)
        return false;
    size_t n = 0;
    while (s[n] != '\0')
        ++n;
    if (t.len != n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if (t.str[i] != s[i])
            return false;
    }
    return true;
}

bool parse_hex_span(const char* s, size_t n, uint32_t* out)
{
    if (s == nullptr || out == nullptr || n == 0 || n > 8)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        uint32_t d = 0;
        if (c >= '0' && c <= '9')       d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')  d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')  d = (uint32_t)(c - 'A' + 10);
        else                            return false;
        v = (v << 4) | d;
    }
    *out = v;
    return true;
}

/// 取一个非负整数 token（十进制 / 0x 十六进制 / 0b 二进制都接受；上限由调用方给）。
bool token_u32(const token_t& t, uint32_t limit, uint32_t* out)
{
    if (out == nullptr)
        return false;
    if (t.type != TOKEN_TYPE_NUM_DEC && t.type != TOKEN_TYPE_NUM_HEX &&
        t.type != TOKEN_TYPE_NUM_BIN)
        return false;
    if (t.num_value < 0 || t.num_value > static_cast<int64_t>(limit))
        return false;
    *out = static_cast<uint32_t>(t.num_value);
    return true;
}

bool parse_bdf(const token_t& t, pcie_cfg::bdf_t* out)
{
    if (out == nullptr || t.len == 0)
        return false;

    const char* parts[3] = { nullptr, nullptr, nullptr };
    size_t lens[3] = { 0, 0, 0 };
    int np = 0;
    size_t start = 0;
    for (size_t i = 0; i < t.len; ++i) {
        if (t.str[i] != ':')
            continue;
        if (np >= 2)
            return false;
        parts[np] = t.str + start;
        lens[np] = i - start;
        ++np;
        start = i + 1;
    }
    if (np == 0)
        return false;
    parts[np] = t.str + start;
    lens[np] = t.len - start;
    ++np;

    const char* bus_s = parts[0];
    size_t bus_n = lens[0];
    uint16_t seg = 0;
    if (np == 3) {
        uint32_t v = 0;
        if (!parse_hex_span(parts[0], lens[0], &v) || v > 0xFFFFu)
            return false;
        seg = (uint16_t)v;
        bus_s = parts[1];
        bus_n = lens[1];
    }

    const char* dev_s = parts[np - 1];
    size_t dev_n = lens[np - 1];
    const char* func_s = nullptr;
    size_t func_n = 0;
    for (size_t i = 0; i < dev_n; ++i) {
        if (dev_s[i] == '.') {
            func_s = dev_s + i + 1;
            func_n = dev_n - i - 1;
            dev_n = i;
            break;
        }
    }

    uint32_t bus = 0, dev = 0, func = 0;
    if (!parse_hex_span(bus_s, bus_n, &bus) || bus > 0xFFu)
        return false;
    if (!parse_hex_span(dev_s, dev_n, &dev) || dev > 31u)
        return false;
    if (func_s != nullptr &&
        (!parse_hex_span(func_s, func_n, &func) || func > 7u))
        return false;

    out->seg = seg;
    out->bus = (uint8_t)bus;
    out->dev = (uint8_t)dev;
    out->func = (uint8_t)func;
    return true;
}

// ── 无 BDF 自动定位（CI / 实体机共用脚本）────────────────────────
//
// 脚本前端不支持变量/分支，所以 BDF 不能写死在脚本里：QEMU 的 82574L
// 与 PSLaptop 的 I219 不在同一个位置。这里只按「Intel 以太网控制器」
// （vendor 0x8086 + PCI class base 0x02）找唯一个功能；找到后仍交给
// e1000e_device_v1_t::locate() 做家族门禁，**不放宽设备白名单**。
// 真机上若未来出现多颗 Intel 以太网，明确报多目标而不是猜一颗。
struct auto_locate_ctx
{
    pcie_cfg::bdf_t first{};
    uint32_t        count = 0;
};

void auto_locate_cb(const pcie_cfg::bdf_t& bdf, void* ud)
{
    auto* c = static_cast<auto_locate_ctx*>(ud);
    if (pcie_cfg::read16(bdf, 0x00) != 0x8086u)   // Vendor ID
        return;
    if (pcie_cfg::read8(bdf, 0x0B) != 0x02u)      // Class code（base class = network）
        return;
    if (pcie_cfg::read8(bdf, 0x0A) != 0x00u)      // Subclass 00 = Ethernet（排除 0280 Wi-Fi）
        return;
    ++c->count;
    if (c->count == 1)
        c->first = bdf;
}

/**
 * 一页 DMA 的测试帧：广播目的 + 固定源 MAC + 0x88B5 实验以太类型。
 * 内容写进 PHYACC 映射的物理页；本跳是 TCG/QEMU，主机与 guest 同内存，
 * 不需要 cache flush。真机路径要在门铃前补 cache 维护（另立一跳）。
 */
bool ensure_frame_buffer(uint16_t len)
{
    if (len > kFrameBufferBytes)
        return false;

    if (g_frame_pa == 0) {
        buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
        params.align_log2 = 12;
        KURD_t kurd{};
        g_frame_pa = FreePagesAllocator::alloc(
            kFrameBufferBytes, params, page_state_t::kernel_pinned, kurd);
        if (g_frame_pa == 0 || g_frame_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
            error_kurd(kurd)) {
            g_frame_pa = 0;
            return false;
        }
        g_frame_va = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(g_frame_pa)));
        g_frame_bytes = kFrameBufferBytes;
        __builtin_memset(g_frame_va, 0, g_frame_bytes);
    }

    uint8_t* f = g_frame_va;
    for (uint32_t i = 0; i < 6; ++i)
        f[i] = 0xFF;                         // dst：广播
    f[6] = 0x02; f[7] = 0x00; f[8] = 0x5E;
    f[9] = 0x00; f[10] = 0x53; f[11] = 0x01; // src：本地管理地址
    f[12] = 0x88; f[13] = 0xB5;              // ethertype：实验用
    for (uint16_t i = 14; i < len; ++i)
        f[i] = (uint8_t)(0x40 + (i & 0x3F));
    return true;
}

// ── 测试脚手架：延迟放行线程（只为证明「等待者真的被 ISR 唤醒」）────
//
// 为什么需要它：TX 完成通常在 send 返回后极短时间内就到达（QEMU 用 0-delay
// 定时器投递延迟原因），kshell 往往还没来得及进 tx_wait_on 就看到谓词已翻，
// 于是走「没睡、直接返回」的快路径——那证明不了唤醒。
//
// 做法：先 `IMC=TXDW` 把投递关掉（原因仍会锁存在 ICR），再 send + wait，
// 主线程必然真的睡下去；辅助线程睡 100 ms 后写 `IMS=TXDW`，硬件立刻把已
// 锁存的 TXDW 补发成一条 MSI，ISR 回收并唤醒。这条路径与生产路径用的是
// 同一套 ISR / 谓词 / 唤醒代码，只是人为把「中断晚于 wait」放大。
constexpr uint64_t kHoldReleaseMs   = 100;
constexpr uint64_t kHoldReleaseUs   = kHoldReleaseMs * 1000;
uint64_t g_hold_released = 0;

KURD_t hold_release_entry(void*)
{
    kthread_sleep(kHoldReleaseUs);
    if (g_dev != nullptr && g_dev->msi_active()) {
        // IMS 只置位；ICR 里已锁存的 TXDW 会在这次置位时立刻投递。
        // 先记账再放行：等待者可能在 write_reg 返回前就被 ISR 唤醒。
        __atomic_add_fetch(&g_hold_released, 1ull, __ATOMIC_RELAXED);
        g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
    }
    return KURD_t{};
}

KURD_t submit_and_wait(exec_log_slice& out, uint32_t len, uint32_t n, bool hold_delivery)
{
    if (!ensure_frame_buffer((uint16_t)len)) {
        out.print(klog::level::ERROR, "[e1000e] tx: frame DMA buffer alloc failed\n");
        return fail();
    }

    // 一批 n 帧共享同一块内容；这是驱动层「零拷贝」的直接体现：驱动不复制，
    // 只把物理地址写进描述符。调用方要保证帧在完成前不被复用。
    // 数组必须真有 n 项：send_frame_async 会逐项读 desc_arr[i]。
    static mac_frame_descriptors_t frames[kTxCaseMaxFrames];
    for (uint32_t i = 0; i < n; ++i) {
        frames[i].frame_base = g_frame_pa;
        frames[i].len = (uint16_t)len;
    }

    if (hold_delivery) {
        if (!g_dev->msi_active()) {
            out.print(klog::level::ERROR,
                      "[e1000e] txhold: MSI 未 armed，无法做唤醒验证\n");
            return fail();
        }
        g_dev->write_reg(regs::IMC, e1000e_abi::bits::icr::TXDW);

        kthread_creating_package pkg{};
        pkg.func_raw  = (uint64_t)(uintptr_t)&hold_release_entry;
        pkg.launch_pid = fast_get_processor_id();
        KURD_t kurd{};
        const uint64_t tid = creat_kthread(&pkg, &kurd);
        if (tid == INVALID_TID || error_kurd(kurd)) {
            g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
            out.print(klog::level::ERROR, "[e1000e] txhold: creat_kthread failed\n");
            return fail();
        }
        out.print(klog::level::INFO,
                  "[e1000e] txhold: TXDW 投递已关，release 线程 tid=%lu 将在 %lu ms 后放行\n",
                  (unsigned long)tid, (unsigned long)kHoldReleaseMs);
    }

    uint64_t handle = 0;
    const loc_code_t rc = g_dev->send_frame_async(frames, (uint16_t)n, &handle);
    if (rc != 0) {
        if (hold_delivery)
            g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
        out.print(klog::level::ERROR,
                  "[e1000e] tx: send rejected (phase=%s free=%u)\n",
                  phase_name(g_dev->phase()), (unsigned)g_dev->tx_free_slots());
        return fail();
    }

    out.print(klog::level::INFO,
              "[e1000e] tx: submitted n=%u len=%u handle=0x%lx slot=%u gen=%lu\n",
              (unsigned)n, (unsigned)len, (unsigned long)handle,
              (unsigned)e1000e_device_v1_t::handle_slot(handle),
              (unsigned long)e1000e_device_v1_t::handle_gen(handle));

    // 本跳的等待是**真阻塞**：ISR 命中 TXDW → tx_reclaim → 翻谓词 → 唤醒。
    // 打印前后的 blocks/wakeups/irqs，闭环判据是「wait 返回 0 且 wakeups 前进」。
    const uint64_t blocks0 = g_dev->stats().wait_blocks;
    const uint64_t wakes0  = g_dev->stats().wait_wakeups;
    const uint64_t irqs0   = g_dev->stats().tx_irqs;

    const loc_code_t wrc = g_dev->tx_wait_on(handle);

    out.print(wrc == 0 ? klog::level::INFO : klog::level::ERROR,
              "[e1000e] tx: wait %s handle=0x%lx done=%lu completed=%lu "
              "blocked=%lu woke=%lu tx_irqs=%lu hold_released=%lu\n",
              wrc == 0 ? "OK" : "ABORT/INVALID",
              (unsigned long)handle,
              (unsigned long)g_dev->stats().batches_completed,
              (unsigned long)g_dev->stats().frames_completed,
              (unsigned long)(g_dev->stats().wait_blocks - blocks0),
              (unsigned long)(g_dev->stats().wait_wakeups - wakes0),
              (unsigned long)(g_dev->stats().tx_irqs - irqs0),
              (unsigned long)__atomic_load_n(&g_hold_released, __ATOMIC_RELAXED));
    return wrc == 0 ? KURD_t{} : fail();
}

void print_status(exec_log_slice& out, e1000e_device_v1_t& d)
{
    const auto& s = d.stats();
    out.print(klog::level::INFO,
              "[e1000e] phase=%s dev=%04x:%04x mac=%u bdf=%04x:%02x:%02x.%x\n",
              phase_name(d.phase()),
              (unsigned)d.vendor_id(), (unsigned)d.device_id(),
              (unsigned)d.mac_type(),
              (unsigned)g_bdf.seg, (unsigned)g_bdf.bus,
              (unsigned)g_bdf.dev, (unsigned)g_bdf.func);
    // H1：PHY / 链路只观测（不是 online 的成败条件）。speed=0 打印 unknown，
    // 不拿编码 0 冒充 10M。
    if (d.link_speed() == 0) {
        out.print(klog::level::INFO,
                  "[e1000e] link: state=%s speed=unknown fd=%u phy_id=0x%08x\n",
                  link_name(d.link_state()), d.link_full_duplex() ? 1u : 0u,
                  (unsigned)d.phy_id());
    } else {
        out.print(klog::level::INFO,
                  "[e1000e] link: state=%s speed=%u fd=%u phy_id=0x%08x\n",
                  link_name(d.link_state()), (unsigned)d.link_speed(),
                  d.link_full_duplex() ? 1u : 0u, (unsigned)d.phy_id());
    }
    out.print(klog::level::INFO,
              "[e1000e] tx free_slots=%u batches=%lu/%lu frames=%lu/%lu "
              "doorbells=%lu reclaimed=%lu\n",
              (unsigned)d.tx_free_slots(),
              (unsigned long)s.batches_submitted,
              (unsigned long)s.batches_completed,
              (unsigned long)s.frames_submitted,
              (unsigned long)s.frames_completed,
              (unsigned long)s.doorbells,
              (unsigned long)s.reclaimed_slots);
    out.print(klog::level::INFO,
              "[e1000e] reject: not_ready=%lu no_room=%lu bad_len=%lu bad_arg=%lu "
              "bad_status=%lu stuck=%lu last_handle=0x%lx\n",
              (unsigned long)s.rejected_not_ready,
              (unsigned long)s.rejected_no_room,
              (unsigned long)s.rejected_bad_len,
              (unsigned long)s.rejected_bad_arg,
              (unsigned long)s.bad_status_slots,
              (unsigned long)s.tx_stuck_polls,
              (unsigned long)s.last_completed_handle);
    out.print(klog::level::INFO,
              "[e1000e] irq: msi=%u vec=%u cap=0x%02x ims_armed=0x%08x "
              "irqs=%lu entries=%lu spurious=%lu unhandled=%lu\n",
              d.msi_active() ? 1u : 0u, (unsigned)d.msi_vector(),
              (unsigned)d.msi_cap_offset(), (unsigned)d.msi_ims_armed(),
              (unsigned long)s.tx_irqs,
              (unsigned long)s.isr_entries,
              (unsigned long)s.isr_spurious,
              (unsigned long)s.isr_unhandled);
    out.print(klog::level::INFO,
              "[e1000e] wait: calls=%lu blocks=%lu wakeups=%lu races=%lu "
              "spurious=%lu aborted=%lu teardown_busy=%lu\n",
              (unsigned long)s.wait_calls,
              (unsigned long)s.wait_blocks,
              (unsigned long)s.wait_wakeups,
              (unsigned long)s.wait_races,
              (unsigned long)s.wait_spurious,
              (unsigned long)s.wait_aborted,
              (unsigned long)s.teardown_isr_busy);
    out.print(klog::level::INFO,
              "[e1000e] regs: TCTL=0x%08x TDLEN=0x%08x TDH=%u TDT=%u "
              "IMS=0x%08x icr_read=%s\n",
              (unsigned)d.read_reg(regs::TCTL),
              (unsigned)d.read_reg(regs::TDLEN(0)),
              (unsigned)d.read_reg(regs::TDH(0)),
              (unsigned)d.read_reg(regs::TDT(0)),
              (unsigned)d.read_reg(regs::IMS),
              d.msi_active() ? "suppressed(armed)" : "below");
    // ICR 是**读清**且必须单消费者（§4.9.7）：ISR armed 时绝不能在 kshell 里
    // 顺手读一下，否则会把 TXDW 原因偷走，等待者永远等不到唤醒。
    if (!d.msi_active()) {
        out.print(klog::level::INFO,
                  "[e1000e] icr (disarmed, diagnostic read-clear): 0x%08x\n",
                  (unsigned)d.read_reg(regs::ICR));
    }
}

void do_regs(exec_log_slice& out, const e1000e_device_v1_t& d)
{
    out.print(klog::level::INFO,
              "[e1000e] CTRL=0x%08x STATUS=0x%08x CTRL_EXT=0x%08x\n",
              (unsigned)d.read_reg(regs::CTRL),
              (unsigned)d.read_reg(regs::STATUS),
              (unsigned)d.read_reg(regs::CTRL_EXT));
    out.print(klog::level::INFO,
              "[e1000e] TCTL=0x%08x TIPG=0x%08x TIDV=0x%08x TADV=0x%08x "
              "TXDCTL0=0x%08x\n",
              (unsigned)d.read_reg(regs::TCTL),
              (unsigned)d.read_reg(regs::TIPG),
              (unsigned)d.read_reg(regs::TIDV),
              (unsigned)d.read_reg(regs::TADV),
              (unsigned)d.read_reg(regs::TXDCTL(0)));
    out.print(klog::level::INFO,
              "[e1000e] TDBAL0=0x%08x TDBAH0=0x%08x TDLEN0=0x%08x TDH0=%u TDT0=%u\n",
              (unsigned)d.read_reg(regs::TDBAL(0)),
              (unsigned)d.read_reg(regs::TDBAH(0)),
              (unsigned)d.read_reg(regs::TDLEN(0)),
              (unsigned)d.read_reg(regs::TDH(0)),
              (unsigned)d.read_reg(regs::TDT(0)));
    out.print(klog::level::INFO,
              "[e1000e] RCTL=0x%08x RDBAL0=0x%08x RDLEN0=0x%08x "
              "IMS=0x%08x IAM=0x%08x ITR=0x%08x EITR0=0x%08x\n",
              (unsigned)d.read_reg(regs::RCTL),
              (unsigned)d.read_reg(regs::RDBAL(0)),
              (unsigned)d.read_reg(regs::RDLEN(0)),
              (unsigned)d.read_reg(regs::IMS),
              (unsigned)d.read_reg(regs::IAM),
              (unsigned)d.read_reg(regs::ITR),
              (unsigned)d.read_reg(e1000e_abi::regs::e82574::EITR(0)));

    // MSI 能力字段直读（配置空间只读；写路径在 isr_setup 里）。
    const uint8_t cap = d.msi_cap_offset();
    if (cap != 0) {
        const uint16_t ctrl = pcie_cfg::read16(g_bdf, (uint16_t)(cap + 2));
        const bool is64 = (ctrl & 0x0080u) != 0;
        out.print(klog::level::INFO,
                  "[e1000e] msi cap=0x%02x msix_cap_ctrl=0x%04x ctrl=0x%04x "
                  "addr=0x%08x:%08x data=0x%04x vector=%u\n",
                  (unsigned)cap, (unsigned)d.msix_ctrl_at_probe(),
                  (unsigned)ctrl,
                  (unsigned)pcie_cfg::read32(g_bdf, (uint16_t)(cap + 4)),
                  (unsigned)(is64 ? pcie_cfg::read32(g_bdf, (uint16_t)(cap + 8)) : 0u),
                  (unsigned)pcie_cfg::read16(g_bdf, (uint16_t)(cap + (is64 ? 12 : 8))),
                  (unsigned)d.msi_vector());
    }

    // ICR 读清且必须单消费者：armed 时不在诊断命令里读，避免偷走 TXDW。
    if (!d.msi_active()) {
        out.print(klog::level::INFO,
                  "[e1000e] ICR=0x%08x IMC_read=0x%08x (disarmed diagnostic)\n",
                  (unsigned)d.read_reg(regs::ICR),
                  (unsigned)d.read_reg(regs::IMC));
    }
}

// ── 子命令 ────────────────────────────────────────────────────────

/// 省略 BDF 时的自动定位（class 02/00 + vendor Intel，唯一命中）。
/// 与 do_online 内联的那段同义；do_phy 先单独抽出，online 暂不挪动。
bool auto_locate_one(exec_log_slice& out, pcie_cfg::bdf_t* out_bdf)
{
    auto_locate_ctx ctx{};
    pcie_cfg::enumerate(auto_locate_cb, &ctx);
    if (ctx.count == 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] auto-locate: no Intel Ethernet controller (class 02/00)\n");
        return false;
    }
    if (ctx.count > 1) {
        out.print(klog::level::ERROR,
                  "[e1000e] auto-locate: %u Intel Ethernet controllers; "
                  "pass BDF explicitly\n", (unsigned)ctx.count);
        return false;
    }
    *out_bdf = ctx.first;
    out.print(klog::level::INFO,
              "[e1000e] auto-locate: bdf=%04x:%02x:%02x.%x\n",
              (unsigned)out_bdf->seg, (unsigned)out_bdf->bus,
              (unsigned)out_bdf->dev, (unsigned)out_bdf->func);
    return true;
}

/// H0 只读取证输出。格式是计划文档 §3 H0 的行序；CV_SMB_CTRL 因 HV 分页
/// 在 H2 才实现，这里降级为 n/a（不猜 addr/reg 编码）。
void print_phy_report(exec_log_slice& out, const e1000e_device_v1_t::phy_report_t& r)
{
    if (r.id_ok) {
        out.print(klog::level::INFO,
                  "[e1000e] phy id=0x%08x rev=0x%x (expect 0x015400a0) "
                  "mdic ready=%u err=%u echo=%s\n",
                  (unsigned)r.phy_id, (unsigned)(r.phy_id & 0xFu),
                  r.mdic_ready ? 1u : 0u, r.mdic_error ? 1u : 0u,
                  r.mdic_echo_ok ? "ok" : "bad");
    } else {
        out.print(klog::level::ERROR,
                  "[e1000e] phy id=read-failed mdic ready=%u err=%u echo=%s\n",
                  r.mdic_ready ? 1u : 0u, r.mdic_error ? 1u : 0u,
                  r.mdic_echo_ok ? "ok" : "bad");
    }

    out.print(klog::level::INFO,
              "[e1000e] phy FWSM=0x%08x FW_VALID=%u RSPCIPHY=%u ULP_CFG_DONE=%u\n",
              (unsigned)r.fwsm,
              (unsigned)((r.fwsm & cbits::fwsm::FW_VALID) != 0),
              (unsigned)((r.fwsm & cbits::fwsm::RSPCIPHY) != 0),
              (unsigned)((r.fwsm & cbits::fwsm::ULP_CFG_DONE) != 0));

    out.print(klog::level::INFO,
              "[e1000e] phy EXTCNF_CTRL=0x%08x SWFLAG=%u GATE_PHY_CFG=%u\n",
              (unsigned)r.extcnf_ctrl,
              (unsigned)((r.extcnf_ctrl & cbits::extcnf_ctrl::SWFLAG) != 0),
              (unsigned)((r.extcnf_ctrl & cbits::extcnf_ctrl::GATE_PHY_CFG) != 0));

    out.print(klog::level::INFO,
              "[e1000e] phy CV_SMB_CTRL(769.23)=n/a FORCE_SMBUS(phy)=n/a "
              "CTRL_EXT=0x%08x FORCE_SMBUS(mac)=%u\n",
              (unsigned)r.ctrl_ext,
              (unsigned)((r.ctrl_ext & cbits::ctrl_ext::FORCE_SMBUS) != 0));

    // STATUS.SPEED 只在 LU=1 时有意义；LU=0 时按计划示例打 `--`，
    // 不要用编码 0（=10M）冒充一个假速率。
    const bool lu = (r.status & cbits::status::LU) != 0;
    const uint32_t speed_code = r.status & cbits::status::SPEED_MASK;
    const char* speed = "--";
    if (lu) {
        switch (speed_code) {
        case cbits::status::SPEED_1000: speed = "1000"; break;
        case cbits::status::SPEED_100:  speed = "100";  break;
        case cbits::status::SPEED_10:   speed = "10";   break;
        default:                        speed = "?";    break;  // 保留编码
        }
    }
    const char* fd = lu ? (((r.status & cbits::status::FD) != 0) ? "1" : "0") : "--";

    out.print(klog::level::INFO,
              "[e1000e] phy BMCR=0x%04x PDOWN=%u BMSR=0x%04x LSTATUS=%u "
              "STATUS=0x%08x LU=%u speed=%s fd=%s\n",
              (unsigned)r.bmcr,
              (unsigned)((r.bmcr & kBmcrPdown) != 0),
              (unsigned)r.bmsr,
              (unsigned)((r.bmsr & kBmsrLstatus) != 0),
              (unsigned)r.status,
              (unsigned)(lu ? 1u : 0u),
              speed,
              fd);

    out.print(klog::level::INFO,
              "[e1000e] phy KMRNCTRLSTA=0x%08x RAR0=%02x:%02x:%02x:%02x:%02x:%02x "
              "PBA=0x%08x\n",
              (unsigned)r.kmrnctrlsta,
              (unsigned)r.rar[0], (unsigned)r.rar[1], (unsigned)r.rar[2],
              (unsigned)r.rar[3], (unsigned)r.rar[4], (unsigned)r.rar[5],
              (unsigned)r.pba);
}

KURD_t do_phy(const line_t* line, exec_log_slice& out)
{
    pcie_cfg::bdf_t bdf{};
    if (line->token_count < 3) {
        if (!auto_locate_one(out, &bdf))
            return fail();
    } else if (!parse_bdf(line->tokens[2], &bdf)) {
        out.print(klog::level::ERROR, "[e1000e] bad BDF (expect bb:dd.f)\n");
        return fail();
    }

    // 与 online 相同的对象复用规则：换 BDF 才重建，同 BDF 保留既有映射
    // （有映射时 read_phy_report 直接读，不再改 Command）。
    if (g_dev != nullptr && !same_bdf(g_bdf, bdf)) {
        (void)g_dev->offline();
        g_dev->~e1000e_device_v1_t();
        g_dev = nullptr;
    }
    if (g_dev == nullptr) {
        g_dev = ::new (static_cast<void*>(g_dev_storage)) e1000e_device_v1_t(bdf);
        g_bdf = bdf;
    }

    e1000e_device_v1_t::phy_report_t report{};
    const loc_code_t rc = g_dev->read_phy_report(&report);
    print_phy_report(out, report);
    return rc == 0 ? KURD_t{} : fail();
}

/// H1：单条 PHY 分页读。对象没有已映射窗口时，`phy_read` 内部走与
/// `read_phy_report` 相同的临时只读挂载（只碰 Command.MEM 并还原）。
KURD_t do_phyrd(const line_t* line, exec_log_slice& out)
{
    uint32_t page = 0;
    uint32_t reg = 0;
    if (line->token_count < 4 ||
        !token_u32(line->tokens[2], 0xFFFFu, &page) ||
        !token_u32(line->tokens[3], 0x1Fu, &reg)) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: usage: e1000e phyrd <page 0..0xffff> <reg 0..31>\n");
        return fail();
    }
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: no device object (run `e1000e phy` first)\n");
        return fail();
    }
    if (!g_dev->has_family_profile()) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: no family profile (PCH lands in H2)\n");
        return fail();
    }

    uint16_t value = 0;
    const loc_code_t rc = g_dev->phy_read(page, reg, &value);
    if (rc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: page=%u reg=%u read failed phase=%s\n",
                  (unsigned)page, (unsigned)reg, phase_name(g_dev->phase()));
        return fail();
    }
    out.print(klog::level::INFO, "[e1000e] phyrd: page=%u reg=%u => 0x%04x\n",
              (unsigned)page, (unsigned)reg, (unsigned)value);
    return KURD_t{};
}

/// H1：单条 PHY 分页写（DANGEROUS，仅排障）。写完回读校验。
KURD_t do_phywr(const line_t* line, exec_log_slice& out)
{
    uint32_t page = 0;
    uint32_t reg = 0;
    uint32_t value = 0;
    if (line->token_count < 5 ||
        !token_u32(line->tokens[2], 0xFFFFu, &page) ||
        !token_u32(line->tokens[3], 0x1Fu, &reg) ||
        !token_u32(line->tokens[4], 0xFFFFu, &value)) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: usage: e1000e phywr <page> <reg 0..31> <value 0..0xffff>\n");
        return fail();
    }
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: no device object (run `e1000e phy` first)\n");
        return fail();
    }
    if (!g_dev->has_family_profile()) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: no family profile (PCH lands in H2)\n");
        return fail();
    }

    const loc_code_t wrc = g_dev->phy_write(page, reg, (uint16_t)value);
    uint16_t back = 0;
    const loc_code_t rrc = (wrc == 0) ? g_dev->phy_read(page, reg, &back) : SRC_LOC();
    if (wrc != 0 || rrc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: page=%u reg=%u write/readback failed phase=%s\n",
                  (unsigned)page, (unsigned)reg, phase_name(g_dev->phase()));
        return fail();
    }
    out.print(back == (uint16_t)value ? klog::level::INFO : klog::level::ERROR,
              "[e1000e] phywr: page=%u reg=%u write=0x%04x readback=0x%04x %s\n",
              (unsigned)page, (unsigned)reg, (unsigned)value, (unsigned)back,
              back == (uint16_t)value ? "ok" : "MISMATCH");
    return back == (uint16_t)value ? KURD_t{} : fail();
}

/// H1：把 device 的 PHY 段日志接进本命令的输出切片（逐行上串口）。
/// device 侧只给「变参打印」一个函数指针（`e1000e_log_sink`），这里用
/// `vprintkv2` 先把正文格式化成一行，再交给 `exec_log_slice::print`——
/// 两条 sink 的正文与格式串完全一致。
void slice_log_print(void* ud, uint8_t level, const char* fmt, ...)
{
    auto* out = static_cast<exec_log_slice*>(ud);
    if (out == nullptr || fmt == nullptr)
        return;

    char body[klog::LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, body, (uint32_t)sizeof(body));
    va_end(ap);

    uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
    if (n >= static_cast<uint32_t>(sizeof(body)))
        n = static_cast<uint32_t>(sizeof(body)) - 1u;
    body[n] = '\0';

    out->print(level, "%s", body);
}

KURD_t do_online(const line_t* line, exec_log_slice& out)
{
    pcie_cfg::bdf_t bdf{};
    if (line->token_count < 3) {
        // 省略 BDF = 自动定位（CI 82574L / 实体机 I219 共用脚本）。
        auto_locate_ctx ctx{};
        pcie_cfg::enumerate(auto_locate_cb, &ctx);
        if (ctx.count == 0) {
            out.print(klog::level::ERROR,
                      "[e1000e] auto-locate: no Intel Ethernet controller (class 02/00)\n");
            return fail();
        }
        if (ctx.count > 1) {
            out.print(klog::level::ERROR,
                      "[e1000e] auto-locate: %u Intel Ethernet controllers; "
                      "pass BDF explicitly\n", (unsigned)ctx.count);
            return fail();
        }
        bdf = ctx.first;
        out.print(klog::level::INFO,
                  "[e1000e] auto-locate: bdf=%04x:%02x:%02x.%x\n",
                  (unsigned)bdf.seg, (unsigned)bdf.bus,
                  (unsigned)bdf.dev, (unsigned)bdf.func);
    } else if (!parse_bdf(line->tokens[2], &bdf)) {
        out.print(klog::level::ERROR, "[e1000e] bad BDF (expect bb:dd.f)\n");
        return fail();
    }

    // 同一 BDF 复用对象（generation 不清）；换 BDF 才重建。
    if (g_dev != nullptr && !same_bdf(g_bdf, bdf)) {
        (void)g_dev->offline();
        g_dev->~e1000e_device_v1_t();
        g_dev = nullptr;
    }
    if (g_dev == nullptr) {
        g_dev = ::new (static_cast<void*>(g_dev_storage)) e1000e_device_v1_t(bdf);
        g_bdf = bdf;
    }

    // PHY 段日志进本命令的输出切片（没有日志卷时串口才看得到证据）。
    g_dev->set_log_sink(e1000e_log_sink{slice_log_print, &out});
    const loc_code_t rc = g_dev->probe();
    g_dev->set_log_sink(e1000e_log_sink{nullptr, nullptr});
    if (rc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] probe failed: phase=%s dev=%04x:%04x bdf=%02x:%02x.%x\n",
                  phase_name(g_dev->phase()),
                  (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id(),
                  (unsigned)bdf.bus, (unsigned)bdf.dev, (unsigned)bdf.func);
        return rc == 0 ? KURD_t{} : fail();
    }

    out.print(klog::level::INFO,
              "[e1000e] online: phase=%s dev=%04x:%04x tx_ready free_slots=%u\n",
              phase_name(g_dev->phase()),
              (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id(),
              (unsigned)g_dev->tx_free_slots());
    return KURD_t{};
}

KURD_t do_offline(exec_log_slice& out)
{
    if (g_dev == nullptr) {
        out.print(klog::level::WARNING, "[e1000e] offline: no device object\n");
        return KURD_t{};
    }
    const loc_code_t rc = g_dev->offline();
    out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
              "[e1000e] offline: phase=%s rc=%lu\n",
              phase_name(g_dev->phase()), (unsigned long)rc);
    return rc == 0 ? KURD_t{} : fail();
}

bool parse_len_n(const line_t* line, uint32_t* len_out, uint32_t* n_out)
{
    uint32_t len = 60;
    uint32_t n = 1;
    if (line->token_count >= 3) {
        if (line->tokens[2].num_value <= 0)
            return false;
        len = (uint32_t)line->tokens[2].num_value;
    }
    if (line->token_count >= 4) {
        if (line->tokens[3].num_value <= 0)
            return false;
        n = (uint32_t)line->tokens[3].num_value;
    }
    if (len < 14 || len > 1514 || n == 0 || n > kTxCaseMaxFrames)
        return false;
    *len_out = len;
    *n_out = n;
    return true;
}

KURD_t do_tx(const line_t* line, exec_log_slice& out, bool hold_delivery)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] tx: online first\n");
        return fail();
    }

    uint32_t len = 60;
    uint32_t n = 1;
    if (!parse_len_n(line, &len, &n)) {
        out.print(klog::level::ERROR,
                  "[e1000e] tx: bad args (len 14..1514, n 1..%u)\n",
                  (unsigned)kTxCaseMaxFrames);
        return fail();
    }
    return submit_and_wait(out, len, n, hold_delivery);
}

KURD_t cmd_e1000e(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[e1000e] usage: e1000e online [BDF] | offline | phy [BDF] | "
                  "phyrd <page> <reg> | phywr <page> <reg> <value> | "
                  "tx <len> <n> | status | regs\n");
        return fail();
    }

    if (tok_is(line->tokens[1], "online"))
        return do_online(line, out);
    if (tok_is(line->tokens[1], "offline"))
        return do_offline(out);
    if (tok_is(line->tokens[1], "phy"))
        return do_phy(line, out);
    if (tok_is(line->tokens[1], "phyrd"))
        return do_phyrd(line, out);
    if (tok_is(line->tokens[1], "phywr"))
        return do_phywr(line, out);
    if (tok_is(line->tokens[1], "tx"))
        return do_tx(line, out, false);
    if (tok_is(line->tokens[1], "txhold"))
        return do_tx(line, out, true);
    if (tok_is(line->tokens[1], "status")) {
        if (g_dev == nullptr) {
            out.print(klog::level::INFO, "[e1000e] status: no device object\n");
            return KURD_t{};
        }
        print_status(out, *g_dev);
        return KURD_t{};
    }
    if (tok_is(line->tokens[1], "regs")) {
        if (g_dev == nullptr || g_dev->phase() < e1000e_device_v1_t::phase_t::located) {
            out.print(klog::level::ERROR, "[e1000e] regs: not located\n");
            return fail();
        }
        do_regs(out, *g_dev);
        return KURD_t{};
    }

    out.print(klog::level::ERROR,
              "[ERROR] e1000e: unknown subcommand "
              "(online / offline / phy / phyrd / phywr / tx / txhold / status / regs)\n");
    return KURD_t{};
}

const kshell_v2_cmd_t g_e1000e_v2_command_table[] = {
    {"e1000e",
     "Intel e1000e (82574): online [BDF] | offline | phy [BDF] | "
     "phyrd <page> <reg> | phywr <page> <reg> <value> (DANGEROUS) | "
     "tx <len> <n> | txhold <len> <n> | status | regs",
     cmd_e1000e, command_risk_level_t::SAFE, false},
};

}  // namespace

void register_e1000e_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_e1000e_v2_command_table,
        sizeof(g_e1000e_v2_command_table) / sizeof(g_e1000e_v2_command_table[0]));
}
