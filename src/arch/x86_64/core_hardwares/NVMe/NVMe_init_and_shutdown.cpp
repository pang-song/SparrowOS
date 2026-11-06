#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/core_hardwares/NVMe/Identify_structues.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"
#include "arch/x86_64/core_hardwares/NVMe/get_set_features.h"
#include "arch/x86_64/core_hardwares/NVMe/PRPs.h"
#include "nvme_gendisk.h"   // kblk::gendisk 驱动面（与旧 BlockDevice* NSs 并存）
#include <memory/FreePagesAllocator.h>
#include <memory/phyaddr_accessor.h>
#include <memory/main_phyaddr_access_window.h>
#include <log/printk.h>
#include <arch/x86_64/PCIe/base.h>
#include <arch/x86_64/cpuid_intel.h>
#include "Scheduler/kthread_abi.h"
extern uint32_t logical_processor_count;

NVMe_Controller::node* NVMe_Controller::node_array;
uint32_t NVMe_Controller::controllers_count;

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
    phyaddr_t pa = FreePagesAllocator::alloc(
        bytes, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, *kurd_out);
    if (error_kurd(*kurd_out) || pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        *va_out = nullptr;
        *pa_out = 0;
        return *kurd_out;
    }
    void* va = (void*)PHYACC_VA(pa);
    ksetmem_8(va, 0, zero_size);
    *va_out = va;
    *pa_out = pa;
    return empty_kurd;
}

} // anonymous namespace

// ============================================================
// BlockDeviceOps wrappers
// ============================================================
namespace {
KURD_t nvme_read_op(BlockDevice* dev, uint64_t sector, uint32_t count, void* buf, uint64_t flags)
{
    uint32_t sector_size = dev->sector_size;
    phyaddr_t pbase;
    KURD_t kurd = KspacePageTable::v_to_phyaddrtraslation(reinterpret_cast<vaddr_t>(buf), pbase);
    if (error_kurd(kurd)) return kurd;
    pbuf_t pbuf{pbase, static_cast<uint64_t>(count) * sector_size};
    LBA_interval_t interval{sector, count};
    return NVMe_Controller::read(dev, pbuf, interval, flags);
}

KURD_t nvme_write_op(BlockDevice* dev, uint64_t sector, uint32_t count, void* buf, uint64_t flags)
{
    uint32_t sector_size = dev->sector_size;
    phyaddr_t pbase;
    KURD_t kurd = KspacePageTable::v_to_phyaddrtraslation(reinterpret_cast<vaddr_t>(buf), pbase);
    if (error_kurd(kurd)) return kurd;
    pbuf_t pbuf{pbase, static_cast<uint64_t>(count) * sector_size};
    LBA_interval_t interval{sector, count};
    return NVMe_Controller::write(dev, pbuf, interval, flags);
}

KURD_t nvme_flush_op(BlockDevice* dev, uint64_t flags)
{
    return NVMe_Controller::flush(dev, flags);
}

KURD_t nvme_discard_op(BlockDevice* dev, uint64_t sector, uint32_t count, uint64_t flags)
{
    LBA_interval_t interval{sector, count};
    return NVMe_Controller::discard(dev, interval, flags);
}
} // anonymous namespace (wrappers)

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
        kthread_sleep(1 * 1000);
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
    KURD_t kurd;
    uint32_t hmpre_4k = *(uint32_t*)(admin_buffer.vbase() + 0x110);
    if (hmpre_4k == 0) {
        pr_info("[NVMe] HMB not recommended\n");
        return NVMe::command_result_t{};
    }

    uint32_t page_count = hmpre_4k;
    const uint64_t buf_bytes = (uint64_t)page_count << 12;

    phyaddr_t buf_pa = FreePagesAllocator::alloc(
        buf_bytes, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, kurd);
    if (error_kurd(kurd) || buf_pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        hmb_buffer = {};  // zero all fields
        return NVMe::make_not_success_kurd(kurd);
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
        FreePagesAllocator::free(buf_pa, buf_bytes);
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

    FreePagesAllocator::free(hmb_buffer.pbase(), hmb_buffer.byte_cnt());
    hmb_buffer = {};

    pr_info("[NVMe] HMB freed\n");
    return NVMe::command_result_t{};
}
NVMe_Controller::NVMe_Controller(vaddr_t ecam) : ecam(ecam)
{
    sqs   = nullptr;
    cqs   = nullptr;
    NSs   = nullptr;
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
    state                   = NVMe::CTRL_UNINIT;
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
    NVMe::controler_ctrl_t ctrl{ .value = head_regs->controller_configuration };
    ctrl.field.EN      = 0;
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
    ctrl.field.EN = 1;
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
    NSs    = new BlockDevice[nn]();
    NS_count = 0;
    // 新块层入口：每 namespace 一个 gendisk，与旧 POD 并存。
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
            NSs[idx].sector_size   = ss;
            NSs[idx].sector_count  = nsze;
            NSs[idx].block_device_type = 0;
            NSs[idx].one_time_read_limit  = max_transfer_bytes;
            NSs[idx].one_time_write_limit = max_transfer_bytes;

            auto* priv = reinterpret_cast<NVMe_device_private_v2*>(&NSs[idx].private_data);
            priv->controller = this;
            priv->nsid = nsid;
            NSs[idx].ops.read    = nvme_read_op;
            NSs[idx].ops.write   = nvme_write_op;
            NSs[idx].ops.flush   = nvme_flush_op;
            NSs[idx].ops.discard = nvme_discard_op;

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

    state = NVMe::CTRL_READY;
    pr_info("[NVMe] init complete (%u active namespaces, NN=%u)\n",
            (uint32_t)active, (uint32_t)nn);
    return empty_kurd;
}

// ============================================================
// pre_init
// ============================================================
KURD_t NVMe_Controller::pre_init()
{
    if (this->state != NVMe::CTRL_UNINIT)
        return empty_kurd;

    // sqs 数组：FreePagesAllocator::alloc（物理连续，含内嵌 complete_commands_bank / flying_slots）
    {
        const uint64_t bytes = sizeof(sq_complex_t) * (logical_processor_count + 1);
        const uint64_t pages = align_up(bytes, 4096) >> 12;
        KURD_t ak;
        phyaddr_t pa = FreePagesAllocator::alloc(
            pages << 12, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, ak);
        if (error_kurd(ak) || pa == FreePagesAllocator::INVALID_ALLOC_BASE) return ak;
        void* va = (void*)PHYACC_VA(pa);
        ksetmem_8(va, 0, bytes);
        this->sqs = static_cast<sq_complex_t*>(va);
    }
    this->sq_count = logical_processor_count + 1;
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
                vm_interval bar_interval = {
                    .vpn = 0, .ppn = bar_base >> 12, .npages = bar_size >> 12,
                    .access = KSPACE_RW_UC_ACCESS };
                KURD_t kurd;
                vaddr_t mapped_vbase = Kspace_pinterval_alloc_and_map(bar_interval, &kurd);
                if (!error_kurd(kurd)) {
                    bar_intervals[bar_idx].vpn = mapped_vbase >> 12;
                    bar_intervals[bar_idx].ppn = bar_base >> 12;
                    bar_intervals[bar_idx].npages = bar_size >> 12;
                    bar_intervals[bar_idx].access = KSPACE_RW_UC_ACCESS;
                } else return kurd;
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
                vm_interval bar_interval = {
                    .vpn = 0, .ppn = base >> 12, .npages = bar_size >> 12,
                    .access = KSPACE_RW_UC_ACCESS };
                KURD_t kurd;
                vaddr_t mapped_vbase = Kspace_pinterval_alloc_and_map(bar_interval, &kurd);
                if (!error_kurd(kurd)) {
                    bar_intervals[bar_idx].vpn = mapped_vbase >> 12;
                    bar_intervals[bar_idx].ppn = base >> 12;
                    bar_intervals[bar_idx].npages = bar_size >> 12;
                    bar_intervals[bar_idx].access = KSPACE_RW_UC_ACCESS;
                } else return kurd;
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
                {
                    const uint64_t bytes = sizeof(cq_complex) * this->cq_count;
                    const uint64_t pages = align_up(bytes, 4096) >> 12;
                    KURD_t ak;
                    phyaddr_t pa = FreePagesAllocator::alloc(
                        pages << 12, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, ak);
                    if (error_kurd(ak) || pa == FreePagesAllocator::INVALID_ALLOC_BASE) return ak;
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
        KURD_t kurd2;
        phyaddr_t buf_pa = FreePagesAllocator::alloc(
            4096 * 4, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, kurd2);
        if (!error_kurd(kurd2) && buf_pa != FreePagesAllocator::INVALID_ALLOC_BASE) {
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
    KURD_t kurd = dev->pre_init();
    if (error_kurd(kurd)) return kurd;
    return dev->second_stage_init();
}

// ============================================================
// offline
// ============================================================
KURD_t NVMe_Controller::offline(uint64_t flags)
{
    if (state != NVMe::CTRL_READY)
        return empty_kurd;

    KURD_t kurd = empty_kurd;
    // Free IO queues（先删所有 SQ，再删所有 CQ，需要 Admin 队列活着）
    io_queue_free();

    // Free HMB（通过 Admin 命令取消，再释放页面）
    hmb_free();

    // ---- 通知控制器关机，等待完成 ----
    NVMe::controler_ctrl_t ctrl{ .value = head_regs->controller_configuration };
    ctrl.field.SHN = 1;
    head_regs->controller_configuration = ctrl.value;

    uint32_t remain_ms = 10000;
    while (remain_ms > 0) {
        uint32_t csts = head_regs->controller_status;
        uint32_t shst = (csts >> 2) & 0x3;
        if (shst == 2) break;
        kthread_sleep(1 * 1000);
        remain_ms--;
    }

    // ---- 禁用控制器 ----
    ctrl.value = head_regs->controller_configuration;
    ctrl.field.EN = 0;
    ctrl.field.SHN = 0;
    head_regs->controller_configuration = ctrl.value;

    NVMe::cap_reg_t cap{ .value = head_regs->cap };
    uint32_t to = cap.field.to;
    if (to == 0) to = 10;
    wait_for_ready(head_regs, false, to);

    // ---- 控制器已停止，以下安全释放主机端资源 ----
    // Free Admin queue ring
    if (sqs[0].sq_ring != 0) {
        FreePagesAllocator::free(sqs[0].sq_ring,
                                 align_up((uint32_t)sqs[0].num_of_entries * SQ_ENTRY_SIZE, 4096));
        sqs[0].sq_ring = 0;
    }
    if (cqs[0].cq_ring != 0) {
        FreePagesAllocator::free(cqs[0].cq_ring,
                                 align_up((uint32_t)cqs[0].num_of_entries * CQ_ENTRY_SIZE, 4096));
        cqs[0].cq_ring = 0;
    }
    // 等待队列不在 CQ 上（第 3 跳下放到每 SQ，随 sqs[] 生命周期），无需释放。
    msix_vec_free(0);

    // Free admin buffer
    if (admin_buffer.vpn != 0) {
        FreePagesAllocator::free(admin_buffer.pbase(), admin_buffer.byte_cnt());
        admin_buffer.vpn = 0;
        admin_buffer.ppn = 0;
        admin_buffer.npages = 0;
    }

    // Mask all MSI-X table entries（向量已在 io_queue_free + 上一步释放完毕）
    if (msix_table) {
        for (uint32_t i = 0; i < max_msix_vectors; i++)
            msix_table[i].vector_control |= 1;
    }

    // sqs/cqs 数组分配在主窗口（PHYACC_VA），物理基址 = VA - main_window_vbase
    {
        uint64_t bytes = align_up(sizeof(sq_complex_t) * sq_count, 4096);
        FreePagesAllocator::free((phyaddr_t)((uintptr_t)sqs - main_window_vbase), bytes);
    }
    {
        uint64_t bytes = align_up(sizeof(cq_complex) * cq_count, 4096);
        FreePagesAllocator::free((phyaddr_t)((uintptr_t)cqs - main_window_vbase), bytes);
    }
    delete[] NSs;
    delete[] gendisks;
    delete[] prp_table;
    sqs = nullptr;
    cqs = nullptr;
    NSs = nullptr;
    gendisks = nullptr;
    prp_table = nullptr;
    sq_count = 0;
    cq_count = 0;
    NS_count = 0;

    state = NVMe::CTRL_UNINIT;
    return empty_kurd;
}
