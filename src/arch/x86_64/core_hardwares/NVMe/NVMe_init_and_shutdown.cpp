#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/core_hardwares/NVMe/Identify_structues.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"
#include "arch/x86_64/core_hardwares/NVMe/get_set_features.h"
#include "arch/x86_64/core_hardwares/NVMe/PRPs.h"
#include "nvme_gendisk.h"   // kblk::gendisk 驱动面（块层唯一入口）
#include "fs/bdev/bdev.h"   // S4：teardown 前摘除 bdev 表/导出链
#include "util/lock.h"      // 叶自旋锁 irq-save（live_ctrls 表头）
#include <memory/FreePagesAllocator.h>
#include <memory/phyaddr_accessor.h>
#include <memory/main_phyaddr_access_window.h>
#include <log/printk.h>
#include <log/vprintkv2.h>
#include <arch/x86_64/PCIe/base.h>
#include <arch/x86_64/cpuid_intel.h>
#include "Scheduler/kthread_abi.h"
#include "ktime.h"          // shutdown 的 max(RTD3E, 1s) 绝对 deadline
extern uint32_t logical_processor_count;

NVMe_Controller::node* NVMe_Controller::node_array;
uint32_t NVMe_Controller::controllers_count;

/* D0-4（0.2.2.5 S4）：活动控制器侵入链 + 表头叶锁。
 * 常量初始化（无全局 C++ 构造函数）：ListIntrusive 空链、spinlock UNLOCKED。
 * 锁内只做 link/unlink/指针复制，不调 kblk/NVMe 命令/分配/bdev。 */
CtrlList live_ctrls{};
namespace {
spinlock_cpp_t g_live_ctrls_lock{};
}

void nvme_live_ctrl_link(NVMe_Controller* c)
{
    if (c == nullptr) return;
    spinlock_interrupt_about_guard g(g_live_ctrls_lock);
    if (!c->ctrl_link.linked) (void)live_ctrls.push_back(*c);
}

void nvme_live_ctrl_unlink(NVMe_Controller* c)
{
    if (c == nullptr) return;
    spinlock_interrupt_about_guard g(g_live_ctrls_lock);
    if (c->ctrl_link.linked) (void)live_ctrls.erase(*c);
}

uint32_t nvme_live_ctrl_count()
{
    uint32_t n = 0;
    spinlock_interrupt_about_guard g(g_live_ctrls_lock);
    for (auto it = live_ctrls.begin(); it != live_ctrls.end(); ++it) ++n;
    return n;
}

uint32_t nvme_live_ctrl_snapshot(NVMe_Controller** out, uint32_t cap)
{
    if (out == nullptr || cap == 0) return 0;
    uint32_t n = 0;
    spinlock_interrupt_about_guard g(g_live_ctrls_lock);
    for (auto it = live_ctrls.begin();
         it != live_ctrls.end() && n < cap; ++it) {
        out[n++] = &*it;
    }
    return n;
}

// ============================================================
// 预初始化阶段的 KURD helper
// ============================================================
namespace {

constexpr uint64_t CAP_TO(uint64_t cap)    { return (cap >> 24) & 0xFF; }
constexpr uint64_t CAP_DSTRD(uint64_t cap) { return (cap >> 32) & 0xF; }

constexpr uint32_t CC_EN   = 1u << 0;
constexpr uint32_t CC_IOCQES_SHIFT = 20;
constexpr uint32_t CC_IOSQES_SHIFT = 16;
constexpr uint32_t INTMC = (1u << 1) | (1u << 2);  // bits 1:2

constexpr uint32_t CSTS_RDY = 1u << 0;
constexpr uint32_t CSTS_CFS = 1u << 1;

constexpr uint16_t DEFAULT_ADMIN_QUEUE_ENTRIES = 64;
constexpr uint32_t SQ_ENTRY_SIZE = 64;
constexpr uint32_t CQ_ENTRY_SIZE = 16;

static KURD_t wrong_kurd()
{
    return set_result_fail_and_error_level(KURD_t());
}

static KURD_t alloc_contiguous_pages(KURD_t* kurd_out,
                                     void** va_out,
                                     phyaddr_t* pa_out,
                                     uint32_t page_count,
                                     size_t zero_size) {
    const uint64_t bytes = (uint64_t)page_count << 12;
    phyaddr_t pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(
        bytes, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, &pa);
    if (alloc_rc < 0 || pa == 0) {
        KURD_t fail = wrong_kurd();
        fail.reason = static_cast<uint16_t>(alloc_rc < 0 ? -alloc_rc : ENOMEM);
        *kurd_out = fail;
        *va_out = nullptr;
        *pa_out = 0;
        return fail;
    }
    void* va = (void*)PHYACC_VA(pa);
    ksetmem_8(va, 0, zero_size);
    *va_out = va;
    *pa_out = pa;
    *kurd_out = empty_kurd;
    return empty_kurd;
}

} // anonymous namespace

// ============================================================
// wait_for_ready
// ============================================================
bool NVMe_Controller::wait_for_ready(head_regs_t* regs, bool target,
                                     uint32_t timeout_500ms)
{
    uint32_t remain_ms = timeout_500ms * 500;
    while (remain_ms > 0) {
        uint32_t csts = regs->controller_status;
        if (csts & CSTS_CFS) return false;
        if (((csts & CSTS_RDY) != 0) == target) return true;
        kthread_sleep_hres(1 * 1000);
        remain_ms--;
    }
    return false;
}

// ============================================================
// ============================================================
// hmb_alloc：在 second_stage_init 中分配并部署 HMB
// FreePagesAllocator::alloc 保证物理连续（buddy），HMB 只需一个 vm_interval 描述
// 描述符列表在 Set Features 时临时构建在栈上（同步命令）
// ============================================================
NVMe::command_result_t NVMe_Controller::hmb_alloc()
{
    uint32_t hmpre_4k = *(uint32_t*)(admin_buffer.vbase() + 0x110);
    if (hmpre_4k == 0) {
        pr_info("[NVMe] HMB not recommended\n");
        return NVMe::command_result_t{};
    }

    uint32_t page_count = hmpre_4k;
    const uint64_t buf_bytes = (uint64_t)page_count << 12;

    phyaddr_t buf_pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(
        buf_bytes, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, &buf_pa);
    if (alloc_rc < 0 || buf_pa == 0) {
        hmb_buffer = {};  // zero all fields
        KURD_t fail = wrong_kurd();
        fail.reason = static_cast<uint16_t>(alloc_rc < 0 ? -alloc_rc : ENOMEM);
        return NVMe::make_not_success_kurd(fail);
    }
    void* buf = (void*)PHYACC_VA(buf_pa);
    ksetmem_8(buf, 0, buf_bytes);

    uint32_t cc = head_regs->controller_configuration;
    uint32_t mps_shift = 12 + ((cc >> 7) & 0xF);
    uint32_t mps       = 1u << mps_shift;
    uint32_t mps_units = page_count * 4096 / mps;

    // 栈上构建描述符——cmd_submit_and_process 同步完成
    NVMe::features_detail::hmb_descriptor_t desc;
    desc.baddr = buf_pa;
    desc.bsize = mps_units;
    desc.rsvd  = 0;

    // 描述符列表物理地址
    phyaddr_t desc_pa = buf_pa;  // 描述符放在 HMB 缓冲区开头

    NVMe::features_detail::hmb_cdw11_t en{};
    en.ehm = 1;

    NVMe::command::submit_command_common cmd = NVMe::cmd::set_features_extended(
        NVMe::features::FID_HOST_MEMORY_BUFFER,
        en.raw,                    // CDW11: EHM
        mps_units,                 // CDW12: HSIZE（MPS 单位）
        (uint32_t)desc_pa,         // CDW13: HMDLLA
        (uint32_t)(desc_pa >> 32), // CDW14: HMDLUA
        1);                        // CDW15: HMDLEC（1 个描述符）

    // 先把描述符写入 HMB 缓冲区头部（控制器可能在命令返回后读取）
    *(NVMe::features_detail::hmb_descriptor_t*)buf = desc;
    // 确保写入顺序：描述符先写，Set Features 后发
    __sync_synchronize();

    NVMe::command_result_t r = cmd_submit_and_process(0, cmd);
    if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
        FreePagesAllocator::free(buf_pa, buf_bytes, true);
        hmb_buffer = {};
        return r;
    }

    hmb_buffer.vpn  = reinterpret_cast<vaddr_t>(buf) >> 12;
    hmb_buffer.ppn  = buf_pa >> 12;
    hmb_buffer.npages = (uint64_t)page_count;
    hmb_buffer.access = KSPACE_RW_UC_ACCESS;

    pr_info("[NVMe] HMB enabled: %u pages (%u MPS units)\n",
            (uint32_t)page_count, (uint32_t)mps_units);
    return NVMe::command_result_t{};
}

// ============================================================
// hmb_free：在 offline 中释放 HMB
// ============================================================
NVMe::command_result_t NVMe_Controller::hmb_free()
{
    if (hmb_buffer.vbase() == 0)
        return NVMe::command_result_t{};

    NVMe::features_detail::hmb_cdw11_t dis{};
    dis.ehm = 0;
    // EHM=0 即关闭 HMB（CDW12..15 按规范被控制器忽略）
    cmd_submit_and_process(0, NVMe::cmd::set_features(
        NVMe::features::FID_HOST_MEMORY_BUFFER, dis.raw));

    FreePagesAllocator::free(hmb_buffer.pbase(), hmb_buffer.byte_cnt(), true);
    hmb_buffer = {};

    pr_info("[NVMe] HMB freed\n");
    return NVMe::command_result_t{};
}
NVMe_Controller::NVMe_Controller(vaddr_t ecam, uint16_t pcie_seg, uint8_t pcie_bus,
                                 uint8_t pcie_dev, uint8_t pcie_func)
    : ecam(ecam), pcie_seg(pcie_seg), pcie_bus(pcie_bus),
      pcie_dev(pcie_dev), pcie_func(pcie_func)
{
    sqs   = nullptr;
    cqs   = nullptr;
    sqs_alloc_count = 0;
    cqs_alloc_count = 0;
    gendisks = nullptr;
    prp_table = nullptr;
    head_regs                = nullptr;
    doorbells               = nullptr;
    doorbell_stride_u32     = 0;
    msix_table              = nullptr;
    msix_pending_bits_array = nullptr;
    max_msix_vectors        = 0;
    NS_count                = 0;
    mps_shift               = 12;   // 默认 4K，second_stage_init 配置 CC 后固化
    max_transfer_bytes      = 0;    // identify 后按 MDTS 折算
    shutdown_timeout_us     = 1000 * 1000;  // Identify 读到 RTD3E 前按 1s 兜底
    fs_pin_count            = 0;            // 无人挂载
    NVMe::store_ctrl_state(&state, NVMe::CTRL_UNINIT);
}

// ============================================================
// 第二阶段初始化
// ============================================================
KURD_t NVMe_Controller::second_stage_init()
{
    // ---- 1. 读 CAP ----
    NVMe::cap_reg_t cap{ .value = head_regs->cap };
    uint32_t to = cap.field.to;
    IO_SQ_ENTRY_COUNT = min(DEFAULT_IO_SQ_ENTRY_COUNT, (uint16_t)cap.field.mqes);
    IO_CQ_ENTRY_COUNT = min(DEFAULT_IO_CQ_ENTRY_COUNT, (uint16_t)cap.field.mqes);

    // 硬性要求：cap.mqes 必须 ≥ I/O 队列数
    if (cap.field.mqes < sq_count - 1)
        return wrong_kurd();
    if (to == 0) to = 10;

    // ---- 2. CC.EN = 0, 配置 ----
    // EN 1→0 与 SHN=0 必须同一笔：若继承来的 CC.SHN 仍为 1，单独清 EN
    // 会顺带触发一次新的 controller shutdown，而这里要的是纯 Controller Reset。
    NVMe::controler_ctrl_t ctrl{ .value = head_regs->controller_configuration };
    ctrl.field.EN      = 0;
    ctrl.field.SHN     = 0;
    ctrl.field.IOCQES  = 4;  // CQ entry size: 2^4 = 16
    ctrl.field.IOSQES  = 6;  // SQ entry size: 2^6 = 64
    ctrl.field.CSS     = 0;
    head_regs->controller_configuration = ctrl.value;
    if (!wait_for_ready(head_regs, false, to))
        return wrong_kurd();

    KURD_t kurd = empty_kurd;

    // ---- 3. 分配 Admin 队列环 ----
    uint32_t asq_bytes = align_up(DEFAULT_ADMIN_QUEUE_ENTRIES * SQ_ENTRY_SIZE, 4096);
    uint32_t acq_bytes = align_up(DEFAULT_ADMIN_QUEUE_ENTRIES * CQ_ENTRY_SIZE, 4096);

    void* asq_va = nullptr;
    phyaddr_t asq_pa = 0;
    kurd = alloc_contiguous_pages(&kurd, &asq_va, &asq_pa, asq_bytes / 4096, asq_bytes);
    if (error_kurd(kurd)) return kurd;

    void* acq_va = nullptr;
    phyaddr_t acq_pa = 0;
    kurd = alloc_contiguous_pages(&kurd, &acq_va, &acq_pa, acq_bytes / 4096, acq_bytes);
    if (error_kurd(kurd)) return kurd;

    // ---- 4. AQA + ASQ/ACQ 基址 ----
    uint32_t aqa = (DEFAULT_ADMIN_QUEUE_ENTRIES - 1) |
                   ((DEFAULT_ADMIN_QUEUE_ENTRIES - 1) << 16);
    head_regs->admin_queue_attributes      = aqa;
    head_regs->admin_submission_queue_base = asq_pa;
    head_regs->admin_completion_queue_base = acq_pa;

    // ---- 5. CC.EN = 1 ----
    // 规范要求 EN=1 与 SHN=0 同一笔：否则继承来的 SHST=10b 会让新 enable
    // 直接落回 shutdown 状态（"EN=0 时保留 SHST，由单笔 EN=1+SHN=0 复活"）。
    ctrl.field.EN  = 1;
    ctrl.field.SHN = 0;
    head_regs->controller_configuration = ctrl.value;

    // 固化 MPS（CC.MPS 在 EN=1 后生效，EN=0 阶段已配置）
    mps_shift = 12 + ((head_regs->controller_configuration >> 7) & 0xF);

    // Clear INTMC bits before enabling
    if (!wait_for_ready(head_regs, true, to))
        return wrong_kurd();

    // Clear interrupt mask set
    head_regs->interrupt_mask_set = 0;
    __sync_synchronize();

    // ---- 6. 填充 sqs[0] / cqs[0] ----
    sqs[0].sq_ring = asq_pa;
    cqs[0].cq_ring = acq_pa;
    cqs[0].num_of_entries = DEFAULT_ADMIN_QUEUE_ENTRIES;

    pr_info("[NVMe] Controller CAP=%lx nn=\n", (uint64_t)cap.value);

    // ---- 7. Identify Controller ----
    // 使用 pre_init 中分配的 admin_buffer（1 页，4096 字节）
    if (admin_buffer.vpn == 0) {
        pr_err("[NVMe] admin_buffer not allocated\n");
        return wrong_kurd();
    }
    pr_info("[NVMe] identify_ctrl...\n");
    NVMe::identify_ctrl_t* id_ctrl = reinterpret_cast<NVMe::identify_ctrl_t*>(admin_buffer.vbase());
    // ---- 8. MSI-X 分配 ----
    kurd = msix_vec_alloc(fast_get_processor_id(), 0);
    if (error_kurd(kurd)) {
        pr_err("[NVMe] msix_vec_alloc for admin vector failed\n");
        return kurd;
    }
    // Identify Controller：CNS=01h，NSID 在该 CNS 下不使用（Fig 311）
    { NVMe::command_result_t r = cmd_submit_and_process(
          0, NVMe::cmd::identify(0, 0x01, 0, admin_buffer.pbase()));
    if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
        if (r.fields.result_type == NVMe::command_result_types::not_success_kurd)
            return raw_analyze(r.fields.cmd_spcify);
        pr_err("[NVMe] identify_ctrl failed\n");
        return wrong_kurd();
    } }

    pr_info("[NVMe] VID=0x%x NN=%u\n", (uint32_t)id_ctrl->vid, (uint32_t)id_ctrl->nn);

    // ---- 8b. 填充身份标识 ----
    identity.vid    = id_ctrl->vid;
    identity.did    = *(volatile uint16_t*)(ecam + 0x02);
    identity.ssvid  = id_ctrl->ssvid;
    __builtin_memcpy(identity.serial, id_ctrl->sn, 20);
    __builtin_memcpy(identity.model,  id_ctrl->mn, 40);
    identity.cntlid = id_ctrl->cntlid;
    pr_info("[NVMe] Identity: 0x%x:%x cntlid=%u\n",
            (uint32_t)identity.vid, (uint32_t)identity.did, (uint32_t)identity.cntlid);

    // ---- 8c. MDTS → 单次传输上限 ----
    // MDTS: 2^n × CAP.MPSMIN；0 = 无限制 → 2MB 兜底
    {
        uint64_t mpsmin = 1ull << (12 + cap.field.mps_min);
        uint8_t mdts    = id_ctrl->mdts;
        if (mdts == 0) {
            max_transfer_bytes = 2 * 1024 * 1024;
        } else {
            uint64_t exp = (mdts >= 32) ? (1ull << 32) : (1ull << mdts);
            max_transfer_bytes = exp * mpsmin;
        }
        pr_info("[NVMe] MDTS=%u MPSMIN=%u max_transfer=%u\n",
                (uint32_t)mdts, (uint32_t)(12 + cap.field.mps_min), max_transfer_bytes);
    }

    // ---- 8d. shutdown 等待预算：max(RTD3E, 1s) ----
    // RTD3E 是 Identify Controller 的「最大关机延迟」（微秒）。规范要求主机
    // 等 SHST 完成时按它给预算，不能拍脑袋压到 5s。RTD3E=0 的盘按 1s 兜底。
    {
        const uint32_t rtd3e = id_ctrl->rtd3e;
        shutdown_timeout_us = rtd3e > 1000u * 1000u ? rtd3e : 1000u * 1000u;
        pr_info("[NVMe] RTD3E=%u us, shutdown budget=%u us\n",
                (uint32_t)rtd3e, shutdown_timeout_us);
    }

    // ---- 9. I/O 队列 + HMB 初始化 ----
    { NVMe::command_result_t r = io_queue_init(sq_count-1,cq_count-1);
    if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
        if (r.fields.result_type == NVMe::command_result_types::not_success_kurd)
            return raw_analyze(r.fields.cmd_spcify);
        pr_err("[NVMe] io_queue_init failed\n");
        return wrong_kurd();
    } }

    { NVMe::command_result_t r = hmb_alloc();
    if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
        if (r.fields.result_type == NVMe::command_result_types::not_success_kurd) {
            KURD_t kurd_reason = raw_analyze(r.fields.cmd_spcify);
            pr_warn("[NVMe] hmb_alloc failed (KURD), continuing\n");
        } else {
            pr_warn("[NVMe] hmb_alloc failed, continuing\n");
        }
    } }

    // ---- 10. Identify Namespaces ----
    // 先固化 Identify Controller 里块层要用的能力位：admin_buffer 马上会被
    // 逐 namespace 的 Identify 覆盖，之后再读 vwc/oncs 就是读垃圾。
    //   VWC   bit0  = Volatile Write Cache（有缓存才能谈 FLUSH 意义）
    //   ONCS  bit2  = Dataset Management（discard）
    //         bit3  = Write Zeroes
    const bool vwc_supported  = (id_ctrl->vwc & 0x01u) != 0;
    const uint16_t oncs       = id_ctrl->oncs;
    const bool dsm_supported  = (oncs & (1u << 2)) != 0;
    const bool wz_supported   = (oncs & (1u << 3)) != 0;

    // Identify Controller 的 NN 是「控制器支持的最大 namespace 数」，不是
    // 「当前活跃数」。按 1..NN 盲扫会得到一堆 nsze=0 的空壳（QEMU 报 NN=64、
    // 实际只有 1 个），所以这里改用 Active Namespace ID List（CNS=02h）：
    //   · NSID=0 起查，返回「大于给定 NSID」的活跃 NSID 数组（最多 1024 项）；
    //   · 数组在最后一项之后补 0；未满 1024 项即表示已到末尾。
    // 两个数组都按 NN 分配作为上界，但**稠密填充**：NS_count = 实际活跃数，
    // 因此 get_gendisk(i) 的 i 是数组下标，不再是「nsid = i + 1」。
    uint32_t nn = id_ctrl->nn;
    if (nn == 0) nn = 1;
    if (nn > 64) nn = 64;
    NS_count = 0;
    // 每 namespace 一个 gendisk（块层唯一入口）。
    gendisks = new NVMe_gendisk[nn];
    // gendisk 名字里的控制器序号：**不能用 CNTLID**——QEMU 每个控制器都报
    // cntlid=1，四个盘会全叫 nvme0n1。用 node_array 里的唯一索引。
    uint32_t my_index = 0;
    for (uint32_t i = 0; i < controllers_count; i++) {
        if (node_array[i].controller == this) { my_index = i; break; }
    }

    // admin_buffer 共 4 页，这里当两个 4 KiB 暂存用：
    //   page0 —— Identify 命令的输出区（每条 Identify 覆盖整页）
    //   page1 —— 上一批 NSID 列表的副本（Identify NS 会覆盖 page0，故必须先
    //            拷出来，才能一边逐个配置 namespace 一边保留列表）
    uint8_t*  scratch  = reinterpret_cast<uint8_t*>(admin_buffer.vbase());
    uint32_t* nsid_save = reinterpret_cast<uint32_t*>(scratch + 4096);

    uint32_t active   = 0;   // 已配置的 namespace 数（稠密下标）
    uint32_t cursor   = 0;   // 下一批 Active List 的起点（上一批最后一个 NSID）
    bool     overflow = false;
    while (active < nn) {
        const uint32_t batch_start = cursor;
        // ── Identify Active Namespace ID List：CNS=02h ──────────────────
        ksetmem_8(scratch, 0, 4096);
        NVMe::command_result_t r_list = cmd_submit_and_process(
            0, NVMe::cmd::identify(cursor, 0x02, 0, admin_buffer.pbase()));
        if (r_list.fields.result_type != NVMe::command_result_types::command_executed ||
            NVMe::status::is_error(r_list.fields.status)) {
            pr_err("[NVMe] active ns list (cursor=%u) failed\n", cursor);
            if (r_list.fields.result_type == NVMe::command_result_types::not_success_kurd)
                return raw_analyze(r_list.fields.cmd_spcify);
            return wrong_kurd();
        }

        __builtin_memcpy(nsid_save, scratch, 4096);
        uint32_t got = 0;
        while (got < 1024 && nsid_save[got] != 0) ++got;
        if (got == 0) break;                       // 无更多活跃 namespace

        uint32_t consumed = 0;
        for (; consumed < got && active < nn; ++consumed) {
            const uint32_t nsid = nsid_save[consumed];
            cursor = nsid;                         // 下一批从本项之后继续

            ksetmem_8(scratch, 0, 4096);
            pr_info("[NVMe] identify_ns nsid=%u\n", nsid);
            // Identify Namespace：CNS=00h，NSID = 本命名空间
            NVMe::command_result_t r_ns = cmd_submit_and_process(
                0, NVMe::cmd::identify(nsid, 0x00, 0, admin_buffer.pbase()));
            if (r_ns.fields.result_type != NVMe::command_result_types::command_executed ||
                NVMe::status::is_error(r_ns.fields.status)) {
                pr_err("[NVMe] nsid=%u failed\n", nsid);
                if (r_ns.fields.result_type == NVMe::command_result_types::not_success_kurd)
                    return raw_analyze(r_ns.fields.cmd_spcify);
                return wrong_kurd();
            }

            NVMe::identify_ns_nvm_t* ns_id = reinterpret_cast<NVMe::identify_ns_nvm_t*>(scratch);
            uint64_t nsze  = ns_id->nsze;
            uint8_t  flbas = ns_id->flbas;
            uint32_t lfmt  = *(uint32_t*)(scratch + 128 + (flbas & 0x0F) * 4);
            uint32_t ss    = 1u << ((lfmt >> 16) & 0xFF);

            // 防御：活跃列表理论上不会给 nsze=0，真遇到就跳过（不占稠密下标）。
            if (nsze == 0 || ss == 0) {
                pr_warn("[NVMe] nsid=%u active but empty (nsze=%lx ss=%u), skip\n",
                        nsid, nsze, ss);
                continue;
            }

            const uint32_t idx = active;

            pr_info("[NVMe] NS %u: size=%lx sectors, sector_size=%u\n",
                    nsid, nsze, ss);

            // ── 新块层入口：把设备事实折成 kblk::limits + 容量 ──────────
            // 单命令字节上限 = min(MDTS 折算, 16-bit NLB 上限)：
            //   · max_transfer_bytes 已按 MDTS × CAP.MPSMIN 折算（见上）；
            //   · NLB 是 16-bit (0's based) ⇒ 单命令最多 65536 个逻辑块。
            // PRP 容量本身也被 max_transfer_bytes 兜住（同一上限推导）。
            uint64_t max_hw = max_transfer_bytes;
            const uint64_t nlb_cap = 65536ull * (uint64_t)ss;
            if (max_hw == 0 || max_hw > nlb_cap) max_hw = nlb_cap;

            gendisks[idx].configure(
                this, nsid, my_index,
                ss, mps_shift, max_hw, (uint32_t)IO_SQ_ENTRY_COUNT,
                vwc_supported, dsm_supported, wz_supported, nsze);
            pr_info("[NVMe] gendisk %s: lba=%u max_hw=%u cap=%lx flush=%u\n",
                    gendisks[idx].name(), ss, (uint32_t)max_hw,
                    nsze, (uint32_t)vwc_supported);
            ++active;
        }

        // 数组上界先满了：本批还有没消费的 NSID，记下来后面告警。
        if (consumed < got) { overflow = true; break; }

        // 列表未填满 ⇒ 已是最后一批。填满则可能还有后续，用 cursor 继续查。
        if (got < 1024) break;
        // 防御：保证下一批的起点真的前进了，否则会原地打转。
        if (cursor <= batch_start) {
            pr_err("[NVMe] active ns list not advancing (cursor=%u)\n", cursor);
            return wrong_kurd();
        }
    }

    if (active == 0) {
        pr_err("[NVMe] no active namespace found\n");
        return wrong_kurd();
    }
    if (overflow) {
        // 数组上界用尽：多出来的 namespace 未配置。NN 是控制器声明的上限，
        // 正常不会到这一步；到了说明 64 的上界该抬了。
        pr_warn("[NVMe] namespace array cap (%u) reached, extra namespaces ignored\n",
                (uint32_t)nn);
    }
    NS_count = active;

    // Read CMB register info if available
    uint32_t cmbloc = head_regs->controller_memory_buffer_location;
    uint32_t cmbsz  = head_regs->controller_memory_buffer_size;
    if (cmbsz > 0) {
        pr_notice("[NVMe] CMB available: LOC=0x%x SZ=0x%x\n", cmbloc, cmbsz);
    }

    // ENABLING → READY 是唯一一条「成功」出口；release 语义保证此前初始化的
    // sqs/cqs/gendisks 对看到 READY 的提交线程可见。
    NVMe::store_ctrl_state(&state, NVMe::CTRL_READY);
    // D0-4：进入 READY 后挂入活动控制器链（短叶锁，只做链操作）。
    nvme_live_ctrl_link(this);
    pr_info("[NVMe] init complete (%u active namespaces, NN=%u)\n",
            (uint32_t)active, (uint32_t)nn);
    return empty_kurd;
}

// ============================================================
// pre_init
// ============================================================
KURD_t NVMe_Controller::pre_init()
{
    // 状态迁移由 device_init 负责（UNINIT → ENABLING，CAS）。这里只做资源准备，
    // 但保留一条防御：非 ENABLING 直接拒绝，防止将来有人把 pre_init 当初始化入口。
    if (get_state() != NVMe::CTRL_ENABLING)
        return wrong_kurd();

    // sqs 数组：FreePagesAllocator::alloc（物理连续，含内嵌 complete_commands_bank / flying_slots）
    {
        const uint64_t bytes = sizeof(sq_complex_t) * (logical_processor_count + 1);
        const uint64_t pages = align_up(bytes, 4096) >> 12;
        phyaddr_t pa = 0;
        int alloc_rc = FreePagesAllocator::alloc(
            pages << 12, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, &pa);
        if (alloc_rc < 0 || pa == 0) {
            KURD_t fail = wrong_kurd();
            fail.reason = static_cast<uint16_t>(alloc_rc < 0 ? -alloc_rc : ENOMEM);
            return fail;
        }
        void* va = (void*)PHYACC_VA(pa);
        ksetmem_8(va, 0, bytes);
        this->sqs = static_cast<sq_complex_t*>(va);
        /* FPA 原始页只保证「内容为 0」，**不跑构造**。sq_complex_t 内嵌
         * spinlock_cpp_t（sq_lock），它带用户提供的构造函数；C++ 对象必须
         * 真构造，不能把 ksetmem 当构造用。
         * 逐个 placement new：值初始化（整结构清零，含 waiters[]）+
         * 成员构造（锁状态），与上面的 ksetmem 等价但语义正确。
         * 数量必须与上面的分配长度同式。 */
        for (uint32_t i = 0; i < (uint32_t)(logical_processor_count + 1); ++i)
            new (&this->sqs[i]) sq_complex_t();
    }
    this->sq_count = logical_processor_count + 1;
    this->sqs_alloc_count = this->sq_count;   // 分配长度；io_queue_init 之后 sq_count 会收缩
    // PRP 根记录表：每 (qid, slot) 一个，独立于 sq_complex_t 分配。
    // 提交成功写入、结案（try_reap）销毁并清零；容量按 IO SQ 深度取上界。
    {
        const uint32_t slots = (uint32_t)this->sq_count * DEFAULT_IO_SQ_ENTRY_COUNT;
        this->prp_table = new prp_root_t[slots]();
        if (this->prp_table == nullptr) return wrong_kurd();
    }
    this->sqs[0].flying_slots.enable(this->sqs[0].flying_slots_raw_map, DEFAULT_ADMIN_QUEUE_ENTRIES);
    this->sqs[0].sqid          = 0;
    this->sqs[0].num_of_entries = DEFAULT_ADMIN_QUEUE_ENTRIES;
    this->sqs[0].belonged_cqid  = 0;
    this->sqs[0].tail_idx       = 0;

    pci_header_endpoint_t* header = reinterpret_cast<pci_header_endpoint_t*>(this->ecam);
    pci_command_t command = { .value = header->command };
    command.fields.memory_space = 0;
    command.fields.io_space = 0;
    command.fields.bus_master = 0;
    header->command = command.value;
    __sync_synchronize();

    uint8_t bar_idx = 0;
    while (bar_idx < 6) {
        bar_t bar = { .value = header->bars[bar_idx] };
        if (bar.io_field.identifier) { bar_idx++; continue; }

        if (bar.mem_field.mem_type == 0b10) {
            if (bar_idx + 1 >= 6) { bar_idx++; continue; }
            bar_t bar_up = { .value = header->bars[bar_idx + 1] };
            phyaddr_t bar_base = (bar.value & ~0xf) | (uint64_t(bar_up.value) << 32);
            header->bars[bar_idx + 1] = ~0;
            __sync_synchronize();
            header->bars[bar_idx] = ~0;
            __sync_synchronize();
            uint32_t probe = header->bars[bar_idx] & ~0xF;
            uint32_t probe_up = header->bars[bar_idx + 1];
            __sync_synchronize();
            uint64_t bar_size = 1 + ~((uint64_t(probe_up) << 32) | probe);
            header->bars[bar_idx + 1] = bar_up.value;
            __sync_synchronize();
            header->bars[bar_idx] = bar.value;
            __sync_synchronize();
            if (bar_size > 0 && bar_base != 0) {
                // PCIe 允许小于 4KiB 的 BAR（典型是 MSI-X / 厂商窗口，256B 量级）。
                // 内核只按整页映射，页数必须向上取整：直接 bar_size>>12 对这类
                // BAR 会得到 0，被 Kspace_pinterval_alloc_and_map 判 BAD_INTERVAL，
                // 整个控制器 init 随之失败（外部表现为 UNINIT / ns=0 / 无 gendisk）。
                const uint64_t bar_pages = align_up(bar_size, 4096) >> 12;
                vm_interval bar_interval = {
                    .vpn = 0, .ppn = bar_base >> 12, .npages = bar_pages,
                    .access = KSPACE_RW_UC_ACCESS };
                char bar_name[64];
                klog::format_to(bar_name, sizeof(bar_name), "%x:%x:%x.%x_nvme_bar_%u",
                                (unsigned)pcie_seg, (unsigned)pcie_bus,
                                (unsigned)pcie_dev, (unsigned)pcie_func,
                                (unsigned)bar_idx);
                vaddr_t mapped_vbase = 0;
                int map_rc = Kspace_pinterval_alloc_and_map(bar_interval, &mapped_vbase, bar_name);
                if (map_rc == 0 && mapped_vbase != 0) {
                    bar_intervals[bar_idx].vpn = mapped_vbase >> 12;
                    bar_intervals[bar_idx].ppn = bar_base >> 12;
                    bar_intervals[bar_idx].npages = bar_pages;
                    bar_intervals[bar_idx].access = KSPACE_RW_UC_ACCESS;
                } else {
                    KURD_t fail = wrong_kurd();
                    fail.reason = static_cast<uint16_t>(map_rc < 0 ? -map_rc : ENOMEM);
                    return fail;
                }
            }
            bar_idx += 2;
            continue;
        } else if (bar.mem_field.mem_type == 0) {
            if (bar.value == 0) { bar_idx++; continue; }
            uint32_t base = bar.value & ~0xF;
            header->bars[bar_idx] = ~0;
            __sync_synchronize();
            uint32_t probe = header->bars[bar_idx] & ~0xF;
            __sync_synchronize();
            uint64_t bar_size = 1 + static_cast<uint64_t>(~probe);
            header->bars[bar_idx] = bar.value;
            __sync_synchronize();
            if (bar_size > 0 && base != 0) {
                // 同 64-bit 分支：<4KiB 的 BAR 不能按 bar_size>>12 截断成 0 页。
                const uint64_t bar_pages = align_up(bar_size, 4096) >> 12;
                vm_interval bar_interval = {
                    .vpn = 0, .ppn = base >> 12, .npages = bar_pages,
                    .access = KSPACE_RW_UC_ACCESS };
                char bar_name[64];
                klog::format_to(bar_name, sizeof(bar_name), "%x:%x:%x.%x_nvme_bar_%u",
                                (unsigned)pcie_seg, (unsigned)pcie_bus,
                                (unsigned)pcie_dev, (unsigned)pcie_func,
                                (unsigned)bar_idx);
                vaddr_t mapped_vbase = 0;
                int map_rc = Kspace_pinterval_alloc_and_map(bar_interval, &mapped_vbase, bar_name);
                if (map_rc == 0 && mapped_vbase != 0) {
                    bar_intervals[bar_idx].vpn = mapped_vbase >> 12;
                    bar_intervals[bar_idx].ppn = base >> 12;
                    bar_intervals[bar_idx].npages = bar_pages;
                    bar_intervals[bar_idx].access = KSPACE_RW_UC_ACCESS;
                } else {
                    KURD_t fail = wrong_kurd();
                    fail.reason = static_cast<uint16_t>(map_rc < 0 ? -map_rc : ENOMEM);
                    return fail;
                }
            }
            bar_idx++;
            continue;
        } else {
            bar_idx++;
            continue;
        }
    }

    command.fields.memory_space = 1;
    command.fields.bus_master = 1;
    header->command = command.value;
    __sync_synchronize();

    if (header->status & 0x10) {
        uint8_t cap_offset = header->capabilities_ptr;
        while (cap_offset != 0) {
            volatile uint8_t* cap_base = reinterpret_cast<volatile uint8_t*>(this->ecam) + cap_offset;
            uint8_t cap_id = cap_base[0];
            uint8_t next_cap = cap_base[1];

            if (cap_id == PCI_CAP_ID_MSIX) {
                volatile pci_msix_cap_t* msix_cap = reinterpret_cast<volatile pci_msix_cap_t*>(cap_base);
                pci_msix_ctrl_t msix_ctrl = { .value = msix_cap->ctrl };
                msix_ctrl.fields.function_mask = 0;
                msix_ctrl.fields.enable = true;
                this->max_msix_vectors = msix_ctrl.fields.table_size + 1;
                this->cq_count = 1+min(this->max_msix_vectors-1,logical_processor_count);
                this->cqs_alloc_count = this->cq_count;   // 分配长度（同上）
                {
                    const uint64_t bytes = sizeof(cq_complex) * this->cq_count;
                    const uint64_t pages = align_up(bytes, 4096) >> 12;
                    phyaddr_t pa = 0;
                    int alloc_rc = FreePagesAllocator::alloc(
                        pages << 12, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, &pa);
                    if (alloc_rc < 0 || pa == 0) {
                        KURD_t fail = wrong_kurd();
                        fail.reason = static_cast<uint16_t>(alloc_rc < 0 ? -alloc_rc : ENOMEM);
                        return fail;
                    }
                    void* va = (void*)PHYACC_VA(pa);
                    ksetmem_8(va, 0, bytes);
                    this->cqs = static_cast<cq_complex*>(va);
                }
                cqs[0].is_first_time = true;

                uint32_t table_bir = msix_cap->table_offset & 0x7;
                uint32_t table_offset = msix_cap->table_offset & ~0x7;
                uint32_t pba_bir  = msix_cap->pba_offset & 0x7;
                uint32_t pba_offset = msix_cap->pba_offset & ~0x7;

                if (table_bir < 6 && bar_intervals[table_bir].vpn != 0)
                    this->msix_table = reinterpret_cast<MSIX_entry_t*>(bar_intervals[table_bir].vbase() + table_offset);

                if (this->max_msix_vectors > 0) {
                    this->msix_pending_bits_array =
                        reinterpret_cast<uint64_t*>(bar_intervals[pba_bir].vbase() + pba_offset);
                    for (uint32_t i = 0; i < this->max_msix_vectors; i++)
                        this->msix_table[i].vector_control |= 1u;
                    asm volatile("mfence" ::: "memory");
                }
                msix_cap->ctrl = msix_ctrl.value;
                break;
            }
            cap_offset = next_cap;
        }
    }

    // 分配 admin 缓冲区（4 页，用于 Identify 等 Admin 命令 + 命名空间 Identify 暂存）
    {
        phyaddr_t buf_pa = 0;
        int alloc_rc = FreePagesAllocator::alloc(
            4096 * 4, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, &buf_pa);
        if (alloc_rc == 0 && buf_pa != 0) {
            void* buf = (void*)PHYACC_VA(buf_pa);
            ksetmem_8(buf, 0, 4096 * 4);
            admin_buffer.vpn  = reinterpret_cast<vaddr_t>(buf) >> 12;
            admin_buffer.ppn  = buf_pa >> 12;
            admin_buffer.npages   = 4;
            admin_buffer.access = KSPACE_RW_ACCESS;
        }
    }

    head_regs = reinterpret_cast<head_regs_t*>(bar_intervals[0].vbase());
    doorbells = reinterpret_cast<uint32_t*>(bar_intervals[0].vbase() + 0x1000);
    NVMe::cap_reg_t cap{ .value = head_regs->cap };
    doorbell_stride_u32 = 1u << cap.field.DSTRD;
    return KURD_t();
}

// ============================================================
// device_init
// ============================================================
KURD_t NVMe_Controller::device_init(NVMe_Controller* dev)
{
    if (dev == nullptr) return wrong_kurd();

    // UNINIT --device_init--> ENABLING（CAS 保证同一控制器只有一个初始化者）。
    // READY 幂等；SHUTDOWN 是终态 latch，拒绝复活（跨映像复活由 panic.elf 自己负责）；
    // ENABLING / OFFLINING / SHUTTING_DOWN 并发时拒绝。
    if (!NVMe::cas_ctrl_state(&dev->state, NVMe::CTRL_UNINIT, NVMe::CTRL_ENABLING)) {
        if (dev->get_state() == NVMe::CTRL_READY)
            return empty_kurd;
        return wrong_kurd();
    }

    KURD_t kurd = dev->pre_init();
    if (!error_kurd(kurd))
        kurd = dev->second_stage_init();

    if (error_kurd(kurd)) {
        // ENABLING --init fail--> UNINIT。
        // 注意：本跳只回滚状态位，已分配的 sqs / prp_table / 队列页尚未逐个
        // 回收（与 offline 共用一套资源清单，放到资源回收那一跳统一收口）。
        NVMe::store_ctrl_state(&dev->state, NVMe::CTRL_UNINIT);
        return kurd;
    }
    return empty_kurd;   // second_stage_init 已把状态置 READY
}

// ============================================================
// seal_submission：拆除前的 SQ 封口
// ============================================================
void NVMe_Controller::seal_submission()
{
    // 闸门（try_cmd_submit 的 qid != 0 分支）已经挡住新提交，但「已过快检、
    // 还没进临界区」的提交者可能还在路上。逐 SQ 拿一次锁，保证它们之后在
    // 锁内一定能看到非 READY 状态并退出。不新增锁序，只复用 sq_lock。
    for (uint16_t qid = 0; qid < sq_count; qid++) {
        spinlock_interrupt_about_guard l(sqs[qid].sq_lock);
        (void)l;
    }
}

// ============================================================
// FS 挂载钉住（防呆账本）—— 与 offline/shutdown 的 CAS 配对
// ============================================================
static KURD_t offline_fail(uint16_t reason)
{
    return KURD_t(result_code::FAIL, reason,
                  module_code::DEVICE, DEVICES_locs::NVMe,
                  DEVICES_locs::NVMe_events::Offline,
                  level_code::ERROR, err_domain::CORE_MODULE);
}

bool NVMe_Controller::try_pin_fs()
{
    // 「先读状态 → 加计数 → 再读状态」是这里唯一正确的顺序：
    //   · 迁移先发生：第二读看到非 READY，回滚计数并失败；
    //   · pin 先发生：迁移方的 CAS 之前/之后都能看到非 0 计数而拒绝。
    // 中间那一读不是为了性能，而是因为状态没有和计数合成一个字（不做打包 CAS）。
    if (NVMe::load_ctrl_state(&state) != NVMe::CTRL_READY)
        return false;

    __atomic_add_fetch(&fs_pin_count, 1u, __ATOMIC_ACQ_REL);

    if (NVMe::load_ctrl_state(&state) == NVMe::CTRL_READY)
        return true;

    __atomic_sub_fetch(&fs_pin_count, 1u, __ATOMIC_ACQ_REL);
    return false;
}

void NVMe_Controller::unpin_fs()
{
    // 下溢只可能来自调用方重复 unpin：**不改账**（把「还有人钉着」改写成 0
    // 就等于替真正的挂载者销账），只留痕。
    const uint32_t before =
        __atomic_load_n(reinterpret_cast<const uint32_t*>(&fs_pin_count),
                        __ATOMIC_ACQUIRE);
    if (before == 0) {
        pr_err("[NVMe] unpin_fs underflow: no pin to release\n");
        return;
    }
    __atomic_sub_fetch(&fs_pin_count, 1u, __ATOMIC_ACQ_REL);
}

uint32_t NVMe_Controller::get_fs_pin_count() const
{
    return __atomic_load_n(reinterpret_cast<const uint32_t*>(&fs_pin_count),
                           __ATOMIC_ACQUIRE);
}

// ============================================================
// offline：READY → OFFLINING → UNINIT（不写 SHN）
// ============================================================
KURD_t NVMe_Controller::offline(uint64_t flags)
{
    (void)flags;
    namespace reasons = DEVICES_locs::NVMe_events::offline_results::fail_reasons;

    // ── 防呆门 ①：有挂载的 FS 钉住本控制器 → 拒绝拆除 ──
    // 必须先于 CAS：否则状态已迁到 OFFLINING，挂载者会在 I/O 中途撞上拆队列。
    if (get_fs_pin_count() != 0)
        return offline_fail(reasons::fs_mounted);

    // 只有 READY 能进 OFFLINING（CAS 保证唯一拆除者）。
    // UNINIT → 幂等 NOOP；其余状态（ENABLING / SHUTTING_DOWN / 另一个
    // OFFLINING / SHUTDOWN / FAULT）没有 offline 出边，一律拒绝。
    if (!NVMe::cas_ctrl_state(&state, NVMe::CTRL_READY, NVMe::CTRL_OFFLINING)) {
        if (get_state() == NVMe::CTRL_UNINIT)
            return empty_kurd;
        return wrong_kurd();
    }

    // ── 防呆门 ②：CAS 与门 ① 之间可能有 pin 抢先 ──
    // 此刻状态已非 READY，新 pin 不可能成功，所以计数只会减少；
    // 还没封口、没释放任何资源，回滚到 READY 是安全的。
    if (get_fs_pin_count() != 0) {
        NVMe::store_ctrl_state(&state, NVMe::CTRL_READY);
        return offline_fail(reasons::fs_mounted);
    }

    // ── 防呆门 ③：删除 gendisks[] 前摘除 bdev 表/导出链（防链表/表悬垂）。
    // 正常路径 bdev entry 的 pin 已在门 ①/② 拒绝；若仍有可拆条目（无 pin
    // 回调的静态测试登记），这里只在真正进入拆除后 unlink/注销。 ──
    if (gendisks != nullptr) {
        for (uint32_t i = 0; i < NS_count; ++i) {
            if (bdev_unregister_disk(&gendisks[i]) != 0) {
                NVMe::store_ctrl_state(&state, NVMe::CTRL_READY);
                return offline_fail(reasons::fs_mounted);
            }
        }
    }
    nvme_live_ctrl_unlink(this);

    seal_submission();

    // Free IO queues（先删所有 SQ，再删所有 CQ，需要 Admin 队列活着）
    io_queue_free();
    // Free HMB（通过 Admin 命令取消，再释放页面）
    hmb_free();

    // ---- Controller Reset：EN=0 与 SHN=0 必须同一笔 ----
    // offline 不写 SHN（SHN 是 shutdown 的语义）。EN 1→0 时若 SHN 仍为 1，
    // 会顺带触发一次 controller shutdown，破坏「offline 后可重新 device_init」。
    NVMe::controler_ctrl_t ctrl{ .value = head_regs->controller_configuration };
    ctrl.field.EN  = 0;
    ctrl.field.SHN = 0;
    head_regs->controller_configuration = ctrl.value;

    NVMe::cap_reg_t cap{ .value = head_regs->cap };
    uint32_t to = cap.field.to;
    if (to == 0) to = 10;
    if (!wait_for_ready(head_regs, false, to))
        pr_warn("[NVMe] offline: CSTS.RDY did not fall after Controller Reset\n");

    // ---- 控制器已停止，以下安全释放主机端资源 ----
    // 先断设备 DMA 再释放宿主页：控制器已 EN=0 且 RDY=0，但 PCI 层面的 BusMaster
    // 仍可能让残留事务写内存。释放任何可能被设备读写的页之前必须清掉
    // Command.BusMaster（ctrl_lifecycle_draft.md §5 第 9 步）。
    {
        pci_header_endpoint_t* header = reinterpret_cast<pci_header_endpoint_t*>(ecam);
        pci_command_t command = { .value = header->command };
        command.fields.bus_master = 0;
        header->command = command.value;
        __sync_synchronize();
    }

    // 回收失败不提前返回：已经拆一半的控制器留在半残状态更危险。
    // 记录第一条错误，继续把能还的都还掉，最后再把错误交回去。
    KURD_t result = empty_kurd;
    auto note = [&result](KURD_t k) {
        if (error_kurd(k) && !error_kurd(result))
            result = k;
    };
    auto note_free = [&result](int rc) {
        if (rc < 0 && !error_kurd(result)) {
            result = KURD_t(result_code::FAIL, static_cast<uint16_t>(-rc),
                            module_code::MEMORY, 0, 0,
                            level_code::ERROR, err_domain::CORE_MODULE);
        }
    };

    // Free Admin queue ring
    if (sqs[0].sq_ring != 0) {
        note_free(FreePagesAllocator::free(
            sqs[0].sq_ring,
            align_up((uint32_t)sqs[0].num_of_entries * SQ_ENTRY_SIZE, 4096)));
        sqs[0].sq_ring = 0;
    }
    if (cqs[0].cq_ring != 0) {
        note_free(FreePagesAllocator::free(
            cqs[0].cq_ring,
            align_up((uint32_t)cqs[0].num_of_entries * CQ_ENTRY_SIZE, 4096)));
        cqs[0].cq_ring = 0;
    }
    // 等待队列不在 CQ 上（第 3 跳下放到每 SQ，随 sqs[] 生命周期），无需释放。
    note(msix_vec_free(0));

    // Free admin buffer
    if (admin_buffer.vpn != 0) {
        note_free(FreePagesAllocator::free(admin_buffer.pbase(), admin_buffer.byte_cnt()));
        admin_buffer.vpn = 0;
        admin_buffer.ppn = 0;
        admin_buffer.npages = 0;
    }

    // Mask all MSI-X table entries（向量已在 io_queue_free + 上一步释放完毕）。
    // 必须在 BAR unmap 之前做：表在 BAR 里。
    if (msix_table) {
        for (uint32_t i = 0; i < max_msix_vectors; i++)
            msix_table[i].vector_control |= 1;
        __sync_synchronize();
    }

    // sqs/cqs 数组分配在主窗口（PHYACC_VA），物理基址 = VA - main_window_vbase。
    // 归还长度用**分配时**的长度（sqs_alloc_count/cqs_alloc_count），不是
    // io_queue_init 收缩后的 sq_count/cq_count。
    {
        uint64_t bytes = align_up(sizeof(sq_complex_t) * sqs_alloc_count, 4096);
        note_free(FreePagesAllocator::free((phyaddr_t)((uintptr_t)sqs - main_window_vbase), bytes, true));
    }
    {
        uint64_t bytes = align_up(sizeof(cq_complex) * cqs_alloc_count, 4096);
        note_free(FreePagesAllocator::free((phyaddr_t)((uintptr_t)cqs - main_window_vbase), bytes, true));
    }
    delete[] gendisks;
    delete[] prp_table;
    sqs = nullptr;
    cqs = nullptr;
    gendisks = nullptr;
    prp_table = nullptr;
    sq_count = 0;
    cq_count = 0;
    sqs_alloc_count = 0;
    cqs_alloc_count = 0;
    NS_count = 0;

    // ---- BAR unmap ----
    // 所有 MMIO 访问结束（寄存器、doorbell、MSI-X 表都在 BAR 里）后才解除映射。
    // 解除后 head_regs/doorbells/msix_table 全部悬垂，必须一并清空；
    // `nvme regs` 靠 bar_intervals[0].vpn==0 拒绝读，不会踩空。
    for (uint32_t i = 0; i < 6; i++) {
        if (bar_intervals[i].vpn == 0)
            continue;
        note_free(Kspace_phyaddr_direct_unmap(bar_intervals[i]));
        bar_intervals[i] = vm_interval{};
    }
    head_regs = nullptr;
    doorbells = nullptr;
    msix_table = nullptr;
    msix_pending_bits_array = nullptr;
    max_msix_vectors = 0;
    doorbell_stride_u32 = 0;

    // OFFLINING → UNINIT（稳态）：资源已全部释放，允许再次 device_init。
    NVMe::store_ctrl_state(&state, NVMe::CTRL_UNINIT);
    return result;
}

// ============================================================
// shutdown：READY → SHUTTING_DOWN → SHUTDOWN（写 SHN，保留主机资源）
// ============================================================
static KURD_t shutdown_fail(uint16_t reason)
{
    return KURD_t(result_code::FAIL, reason,
                  module_code::DEVICE, DEVICES_locs::NVMe,
                  DEVICES_locs::NVMe_events::Shutdown,
                  level_code::ERROR, err_domain::CORE_MODULE);
}

KURD_t NVMe_Controller::shutdown(uint64_t flags)
{
    (void)flags;
    namespace reasons = DEVICES_locs::NVMe_events::shutdown_results::fail_reasons;

    // ── 防呆门 ①：有挂载的 FS 钉住本控制器 → 拒绝关机 ──
    // shutdown 保留主机资源、不 unmap BAR，但设备侧队列被删，挂着的 FS 同样
    // 不能继续 I/O；统一按「先 umount 再关机」处理，不做半开状态。
    if (get_fs_pin_count() != 0)
        return shutdown_fail(reasons::fs_mounted);

    // UNINIT --shutdown--> SHUTDOWN：本映像从未 enable 控制器，硬件没有 SHN
    // 可写，只落下软件 latch（状态机允许的唯一一条直达边）。
    if (NVMe::cas_ctrl_state(&state, NVMe::CTRL_UNINIT, NVMe::CTRL_SHUTDOWN)) {
        nvme_live_ctrl_unlink(this);
        return empty_kurd;
    }

    // SHUTDOWN --shutdown--> SHUTDOWN：幂等自环。
    const NVMe::ctrl_state_t st = get_state();
    if (st == NVMe::CTRL_SHUTDOWN)
        return empty_kurd;

    // READY --shutdown--> SHUTTING_DOWN。
    if (!NVMe::cas_ctrl_state(&state, NVMe::CTRL_READY, NVMe::CTRL_SHUTTING_DOWN)) {
        // 瞬态 = 另一个拆除者正在跑（busy）；其余稳态 = 本操作不适用（not_ready）。
        const NVMe::ctrl_state_t now = get_state();
        if (now == NVMe::CTRL_ENABLING ||
            now == NVMe::CTRL_OFFLINING ||
            now == NVMe::CTRL_SHUTTING_DOWN)
            return shutdown_fail(reasons::busy);
        return shutdown_fail(reasons::not_ready);
    }

    // ── 防呆门 ②：CAS 与门 ① 之间可能有 pin 抢先 ──
    // 状态已非 READY，新 pin 不可能成功；尚未拆队列，回滚安全。
    if (get_fs_pin_count() != 0) {
        NVMe::store_ctrl_state(&state, NVMe::CTRL_READY);
        return shutdown_fail(reasons::fs_mounted);
    }

    // 防呆门 ③：shutdown 保留主机资源但设备侧队列将删；先摘 bdev 表/导出链
    // （有 pin 时门 ①/② 已拒绝；无 pin 的可拆条目在此注销）。失败回滚 READY。
    if (gendisks != nullptr) {
        for (uint32_t i = 0; i < NS_count; ++i) {
            if (bdev_unregister_disk(&gendisks[i]) != 0) {
                NVMe::store_ctrl_state(&state, NVMe::CTRL_READY);
                return shutdown_fail(reasons::fs_mounted);
            }
        }
    }
    nvme_live_ctrl_unlink(this);

    seal_submission();

    // ---- 1. 删除所有 I/O SQ/CQ（设备侧队列；Host ring 页随 io_queue_free 释放）----
    io_queue_free();

    // ---- 2. CC.SHN = 01b，不碰 EN ----
    // 规范 §3.6.1：Controller Shutdown 只写 SHN；提前 EN=0 会变成 Controller Reset，
    // 反而破坏「ready to be powered off」并拖慢关机。
    NVMe::controler_ctrl_t ctrl{ .value = head_regs->controller_configuration };
    ctrl.field.SHN = 1;
    head_regs->controller_configuration = ctrl.value;
    __sync_synchronize();

    // ---- 3. 等 CSTS.SHST=10b && CSTS.ST=0 && !CSTS.CFS ----
    // 预算 = max(RTD3E, 1s)（Identify 时已固化）；绝对 deadline，不按轮数。
    constexpr uint32_t CSTS_CFS_BIT = 1u << 1;
    constexpr uint32_t CSTS_SHST_SHIFT = 2;
    // 「Shutdown Complete」= SHST=10b（值 2），不是 11b。规范 §3.6.1 / Figure 42：
    // 00b = 未开始，01b = 进行中，10b = 完成，11b = 保留。
    constexpr uint32_t CSTS_SHST_COMPLETE = 0x2u;
    constexpr uint32_t CSTS_ST_BIT = 1u << 6;

    KURD_t result = empty_kurd;
    uint64_t deadline = ktime::get_microsecond_stamp() + shutdown_timeout_us;
    for (;;) {
        const uint32_t csts = head_regs->controller_status;
        if (csts & CSTS_CFS_BIT) {
            pr_err("[NVMe] shutdown: CSTS.CFS=1\n");
            result = shutdown_fail(reasons::controller_fatal);
            break;
        }
        const bool shst_done =
            (((csts >> CSTS_SHST_SHIFT) & 0x3u) == CSTS_SHST_COMPLETE);
        if (shst_done && (csts & CSTS_ST_BIT) == 0)
            break;
        if (ktime::get_microsecond_stamp() >= deadline) {
            pr_warn("[NVMe] shutdown: SHST timeout (budget=%u us)\n", shutdown_timeout_us);
            result = shutdown_fail(reasons::shst_timeout);
            break;
        }
        kthread_sleep_hres(1 * 1000);
    }

    // ---- 4. SHUTTING_DOWN → SHUTDOWN：主机资源（ring / BAR / MSI-X）按设计保留 ----
    // kernel.elf 内不提供复活入口（device_init 会拒绝 SHUTDOWN）；
    // 跨映像复活由 panic.elf / 重启后的 init.elf 自己按寄存器重建。
    NVMe::store_ctrl_state(&state, NVMe::CTRL_SHUTDOWN);
    return result;
}
