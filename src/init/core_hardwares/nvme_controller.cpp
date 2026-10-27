/**
 * nvme_controller.cpp — init.elf / panic.elf 世界的同步 NVMe 控制器
 *
 * 只实现 src/include/init/core_hardwares/nvme/nvme_controller.h 声明的接口，
 * 不包含任何平台代码（PCIe 枚举、页表、时间、日志全部经 nvme::platform）。
 *
 * 本文件的边界（与内核侧 NVMe_Controller 完全隔离）：
 *   · 没有线程 / 锁 / 中断 / MSI-X / 异步队列；
 *   · Admin / IO 各一对 2 条目队列，任一时刻每对只有 1 条命令在飞；
 *   · 提交后原地轮询 CQ 的 Phase Tag，超时用 platform::now_us；
 *   · 所有 DMA 与 BAR 映射都在 init() 获取、shutdown() 释放；
 *     init() 任一步失败统一走 shutdown() 回滚，不留下半建控制器。
 *
 * 接线（谁把 platform / pci_device_info 填进来）由设计方另行决定，本文件
 * 不 include init 的任何全局对象，也不假设调用时机。
 *
 * I/O 分片策略：
 *   · 单条 READ/WRITE 的 NLB 是 16-bit（最多 65536 块）；
 *   · 单条命令的数据量还要受 max_io_bytes()（MDTS 与 PRP 容量取小）限制；
 *   · namespace_device::read/write 负责把「不限长度」的上层请求切成合法片，
 *     每片再走 controller 的单命令出口。
 */
#include "init/core_hardwares/nvme/nvme_controller.h"
#include "init/core_hardwares/nvme/nvme_hw_contract.h"
#include "arch/x86_64/core_hardwares/NVMe/Identify_structues.h"

namespace nvme {

namespace {

// ── Identify CNS（base.h 未覆盖，只在本 TU 使用）─────────────────
constexpr uint8_t CNS_NAMESPACE        = 0x00;
constexpr uint8_t CNS_CONTROLLER       = 0x01;
constexpr uint8_t CNS_ACTIVE_NS_LIST   = 0x02;

// ── Set Features / Feature Identifier ────────────────────────────
constexpr uint8_t FID_NUMBER_OF_QUEUES = 0x07;

// ── Identify Controller: ONCS 位 ─────────────────────────────────
constexpr uint16_t ONCS_DATASET_MANAGEMENT = 1u << 2;
constexpr uint16_t ONCS_WRITE_ZEROES       = 1u << 3;

// ── DSM（Dataset Management）属性 ────────────────────────────────
constexpr uint32_t DSM_ATTR_DEALLOCATE = 1u << 2;

// ── CC 固定字段（本驱动只支持一种组合）──────────────────────────
constexpr uint32_t CC_IOSQES_64B = 6;   // 2^6 = 64 B
constexpr uint32_t CC_IOCQES_16B = 4;   // 2^4 = 16 B

constexpr uint32_t NLB_MAX_BLOCKS = 65536u;

void zero_bytes(void* dst, uint64_t bytes)
{
    auto* p = static_cast<volatile uint8_t*>(dst);
    for (uint64_t i = 0; i < bytes; ++i) {
        p[i] = 0;
    }
}

/// 把 Identify 里的定长字符字段拷成 C 字符串：去尾部空格、强制 NUL。
void copy_trim(char* dst, uint32_t capacity, const uint8_t* src, uint32_t src_len)
{
    if (dst == nullptr || capacity == 0) {
        return;
    }
    uint32_t len = src_len;
    while (len > 0 && src[len - 1u] == ' ') {
        --len;
    }
    uint32_t i = 0;
    while (i < len && (i + 1u) < capacity) {
        dst[i] = static_cast<char>(src[i]);
        ++i;
    }
    dst[i] = '\0';
}

/// CAP.TO（500 ms 单位）折算成微秒；TO=0 用规范兜底值。
uint64_t ready_timeout_us(volatile const NVMe::head_regs_t* regs)
{
    NVMe::cap_reg_t cap{};
    cap.value = regs->cap;
    const uint64_t t = static_cast<uint64_t>(cap.field.to) * 500000ull;
    return t != 0 ? t : READY_TIMEOUT_FALLBACK_US;
}

/// 把设备返回的 LBA_OUT_OF_RANGE 映射成通用 out_of_range。
blk::result map_io_result(blk::result r)
{
    if (r.code == blk::status::io_error &&
        status_code(r.detail) == NVMe::status::LBA_OUT_OF_RANGE) {
        return blk::result(blk::status::out_of_range, r.detail, r.stage);
    }
    return r;
}

} // namespace

// ════════════════════════════════════════════════════════════════
// 生命周期
// ════════════════════════════════════════════════════════════════

blk::result controller::init(platform& host, const pci_device_info& device,
                             const char* name)
{
    if (state_ != NVMe::CTRL_UNINIT) {
        return blk::result(blk::status::busy);
    }

    host_ = &host;
    device_ = device;
    set_name(name);
    last_stage_ = static_cast<uint8_t>(init_stage::none);
    state_ = NVMe::CTRL_ENABLING;

    // 任何一步失败：记录 stage → 统一回滚 → 返回带 stage 的错误。
    auto fail = [this](init_stage stage, blk::result r) -> blk::result {
        last_stage_ = static_cast<uint8_t>(stage);
        (void)shutdown();     // 部分资源回滚；shutdown 不覆盖 last_stage_
        return blk::result(r.code, r.detail, last_stage_);
    };

    blk::result r = enable_pci_device();
    if (!r.ok()) {
        return fail(init_stage::pci_enable, r);
    }

    r = map_bar();
    if (!r.ok()) {
        return fail(init_stage::bar_map, r);
    }

    r = reset_controller();
    if (!r.ok()) {
        return fail(init_stage::controller_reset, r);
    }

    r = configure_controller();
    if (!r.ok()) {
        return fail(init_stage::controller_config, r);
    }

    r = allocate_host_resources();
    if (!r.ok()) {
        return fail(init_stage::admin_queues, r);
    }

    r = setup_admin_queues();
    if (!r.ok()) {
        return fail(init_stage::admin_queues, r);
    }

    r = enable_controller();
    if (!r.ok()) {
        return fail(init_stage::controller_enable, r);
    }

    r = identify_controller();
    if (!r.ok()) {
        return fail(init_stage::identify_controller, r);
    }

    r = setup_io_queues();
    if (!r.ok()) {
        return fail(init_stage::io_queues, r);
    }

    r = identify_namespaces();
    if (!r.ok()) {
        return fail(init_stage::identify_namespaces, r);
    }

    state_ = NVMe::CTRL_READY;
    last_stage_ = static_cast<uint8_t>(init_stage::none);
    return blk::result();
}

blk::result controller::shutdown()
{
    blk::result ret{};

    if (host_ == nullptr) {
        state_ = NVMe::CTRL_UNINIT;
        return ret;
    }

    // 正常关机只对已 READY 的控制器做：删 IO 队列 → NSSR 正常关机。
    // 半建（ENABLING）/ FAULT 状态直接跳到禁能，避免对未就绪队列发命令。
    if (state_ == NVMe::CTRL_READY && regs_ != nullptr) {
        blk::result r = delete_io_sq(IO_QID);
        if (!r.ok() && ret.ok()) {
            ret = r;
        }
        r = delete_io_cq(IO_QID);
        if (!r.ok() && ret.ok()) {
            ret = r;
        }

        NVMe::controler_ctrl_t cc{};
        cc.value = regs_->controller_configuration;
        cc.field.SHN = 1;                      // 1 = Normal shutdown
        regs_->controller_configuration = cc.value;

        const uint64_t deadline = ready_timeout_us(regs_);
        const uint64_t start = host_->now_us();
        for (;;) {
            const uint32_t csts = regs_->controller_status;
            if ((csts & csts::SHST_MASK) == csts::SHST_COMPLETE) {
                break;
            }
            if ((csts & csts::CFS) != 0) {
                if (ret.ok()) {
                    ret = blk::result(blk::status::device_fault);
                }
                break;
            }
            if ((host_->now_us() - start) >= deadline) {
                if (ret.ok()) {
                    ret = blk::result(blk::status::timeout);
                }
                break;
            }
            host_->delay_us(10);
        }
    }

    if (regs_ != nullptr) {
        NVMe::controler_ctrl_t cc{};
        cc.value = regs_->controller_configuration;
        if (cc.field.EN != 0) {
            cc.field.EN = 0;
            regs_->controller_configuration = cc.value;
            const blk::result r = wait_ready(false, ready_timeout_us(regs_));
            if (!r.ok() && ret.ok()) {
                ret = r;
            }
        }
    }

    if (regs_ != nullptr) {
        host_->unmap_mmio(reinterpret_cast<volatile void*>(regs_), bar0_bytes_);
        regs_ = nullptr;
        doorbells_ = nullptr;
        bar0_bytes_ = 0;
    }

    release_host_resources();

    state_ = NVMe::CTRL_UNINIT;
    host_ = nullptr;
    device_ = pci_device_info{};
    identity_ = controller_identity{};
    namespace_count_ = 0;
    mps_shift_ = 12;
    doorbell_stride_ = 4;
    mdts_bytes_ = 0;
    max_io_bytes_ = 0;
    return ret;
}

// ════════════════════════════════════════════════════════════════
// bring-up 步骤
// ════════════════════════════════════════════════════════════════

blk::result controller::enable_pci_device()
{
    if (device_.config == nullptr) {
        return failure(init_stage::pci_enable, blk::status::bad_param);
    }

    // 非破坏性检查：读 vendor，确认 ECAM 窗口真的指向一个 function。
    if (mmio_read16(device_.config, 0x00) == 0xFFFFu) {
        return failure(init_stage::pci_enable, blk::status::not_found);
    }

    // Command 寄存器：Memory Space (bit1) + Bus Master (bit2)。
    uint16_t cmd = mmio_read16(device_.config, 0x04);
    cmd = static_cast<uint16_t>(cmd | 0x0006u);
    mmio_write16(device_.config, 0x04, cmd);
    return blk::result();
}

blk::result controller::map_bar()
{
    if (device_.bar0_pa == 0 || device_.bar0_bytes < 0x1000) {
        return failure(init_stage::bar_map, blk::status::bad_param);
    }

    regs_ = static_cast<volatile NVMe::head_regs_t*>(
        host_->map_mmio(device_.bar0_pa, device_.bar0_bytes));
    if (regs_ == nullptr) {
        return failure(init_stage::bar_map, blk::status::no_resource);
    }
    bar0_bytes_ = device_.bar0_bytes;

    NVMe::cap_reg_t cap{};
    cap.value = regs_->cap;

    // 只支持 NVM 命令集（CSS bit0）。其它 CSS 需要完全不同的命令布局。
    if ((cap.field.css & 0x1u) == 0) {
        return failure(init_stage::bar_map, blk::status::unsupported);
    }

    doorbell_stride_ = doorbell_stride_bytes(cap.field.DSTRD);
    // 本驱动只用 qid 0/1：doorbell 区至少要覆盖到 2*1+1。
    const uint64_t need = (uint64_t)DOORBELL_BASE + 4ull * doorbell_stride_;
    if (bar0_bytes_ < need) {
        return failure(init_stage::bar_map, blk::status::unsupported);
    }

    doorbells_ = reinterpret_cast<volatile uint32_t*>(
        reinterpret_cast<volatile uint8_t*>(regs_) + DOORBELL_BASE);
    return blk::result();
}

blk::result controller::reset_controller()
{
    const uint64_t timeout = ready_timeout_us(regs_);

    NVMe::controler_ctrl_t cc{};
    cc.value = regs_->controller_configuration;
    if (cc.field.EN != 0) {
        cc.field.EN = 0;
        regs_->controller_configuration = cc.value;
        const blk::result r = wait_ready(false, timeout);
        if (!r.ok()) {
            return failure(init_stage::controller_reset, r.code, r.detail);
        }
    }

    // 清掉 CC 里可能残留的配置（MPS / CSS / IOSQES / IOCQES / SHN）。
    regs_->controller_configuration = 0;
    const blk::result r = wait_ready(false, timeout);
    if (!r.ok()) {
        return failure(init_stage::controller_reset, r.code, r.detail);
    }
    return blk::result();
}

blk::result controller::configure_controller()
{
    NVMe::cap_reg_t cap{};
    cap.value = regs_->cap;

    if ((cap.field.css & 0x1u) == 0) {
        return failure(init_stage::controller_config, blk::status::unsupported);
    }
    // 本驱动固定 4 KiB 页框（MPS=0）。CAP.MPSMIN>0 的设备需要更大的页，
    // 队列/PRP 的内存契约都要跟着变，这里明确拒绝而不是静默降级。
    if (cap.field.mps_min != 0) {
        return failure(init_stage::controller_config, blk::status::unsupported);
    }

    mps_shift_ = 12;

    NVMe::controler_ctrl_t cc{};
    cc.field.EN = 0;
    cc.field.CSS = 0;                      // NVM command set
    cc.field.MPS = 0;                      // 4 KiB
    cc.field.AMS = 0;                      // Round-robin
    cc.field.SHN = 0;
    cc.field.IOSQES = CC_IOSQES_64B;
    cc.field.IOCQES = CC_IOCQES_16B;
    regs_->controller_configuration = cc.value;
    return blk::result();
}

blk::result controller::allocate_host_resources()
{
    const uint32_t align = mps_bytes();
    admin_.qid = ADMIN_QID;
    io_.qid = IO_QID;

    admin_.sq = host_->dma_alloc((uint64_t)SQ_ENTRY_BYTES * ADMIN_QUEUE_ENTRIES, align);
    admin_.cq = host_->dma_alloc((uint64_t)CQ_ENTRY_BYTES * ADMIN_QUEUE_ENTRIES, align);
    io_.sq = host_->dma_alloc((uint64_t)SQ_ENTRY_BYTES * IO_QUEUE_ENTRIES, align);
    io_.cq = host_->dma_alloc((uint64_t)CQ_ENTRY_BYTES * IO_QUEUE_ENTRIES, align);

    // Identify（4 KiB）与 DSM Range 共用一页；PRP List 独占一页。
    scratch_ = host_->dma_alloc(mps_bytes(), align);
    prp_list_ = host_->dma_alloc(mps_bytes(), align);

    if (!admin_.sq.valid() || !admin_.cq.valid() ||
        !io_.sq.valid() || !io_.cq.valid() ||
        !scratch_.valid() || !prp_list_.valid()) {
        return failure(init_stage::admin_queues, blk::status::no_resource);
    }

    prp_.configure(prp_list_, mps_shift_);
    if (!prp_.configured()) {
        return failure(init_stage::admin_queues, blk::status::no_resource);
    }

    admin_.sq_tail = 0;
    admin_.cq_head = 0;
    admin_.cq_phase = true;
    io_.sq_tail = 0;
    io_.cq_head = 0;
    io_.cq_phase = true;
    return blk::result();
}

blk::result controller::setup_admin_queues()
{
    // 队列地址必须在 EN=1 之前写好；2 条目是规范允许的最小深度。
    regs_->admin_queue_attributes =
        make_aqa(ADMIN_QUEUE_ENTRIES, ADMIN_QUEUE_ENTRIES);
    regs_->admin_submission_queue_base = admin_.sq.pa;
    regs_->admin_completion_queue_base = admin_.cq.pa;
    mmio_fence();
    return blk::result();
}

blk::result controller::enable_controller()
{
    NVMe::controler_ctrl_t cc{};
    cc.value = regs_->controller_configuration;
    cc.field.EN = 1;
    mmio_fence();
    regs_->controller_configuration = cc.value;

    const blk::result r = wait_ready(true, ready_timeout_us(regs_));
    if (!r.ok()) {
        return failure(init_stage::controller_enable, r.code, r.detail);
    }
    return blk::result();
}

blk::result controller::identify_controller()
{
    blk::result r = admin_identify(CNS_CONTROLLER, 0);
    if (!r.ok()) {
        return failure(init_stage::identify_controller, r.code, r.detail);
    }

    const auto* id = static_cast<const NVMe::identify_ctrl_t*>(scratch_.va);
    build_identity(*id);

    // Identify 的 SQES/CQES 是 [7:4]=max、[3:0]=min（单位都是 2^n 字节）。
    // 本驱动的条目布局编译期固定为 64B/16B：设备的可选范围必须覆盖它。
    const uint8_t sqes_min = static_cast<uint8_t>(id->sqes & 0x0Fu);
    const uint8_t sqes_max = static_cast<uint8_t>((id->sqes >> 4) & 0x0Fu);
    const uint8_t cqes_min = static_cast<uint8_t>(id->cqes & 0x0Fu);
    const uint8_t cqes_max = static_cast<uint8_t>((id->cqes >> 4) & 0x0Fu);
    if (sqes_min > CC_IOSQES_64B || sqes_max < CC_IOSQES_64B ||
        cqes_min > CC_IOCQES_16B || cqes_max < CC_IOCQES_16B) {
        return failure(init_stage::identify_controller, blk::status::unsupported);
    }

    // MDTS：以 MPS 为单位的 2 的幂；0 = 不限制。
    mdts_bytes_ = 0;
    if (id->mdts != 0) {
        const uint32_t shift = mps_shift_ + static_cast<uint32_t>(id->mdts);
        mdts_bytes_ = (shift >= 64u) ? ~0ull : (1ull << shift);
    }

    max_io_bytes_ = prp_.capacity_bytes();
    if (mdts_bytes_ != 0 && mdts_bytes_ < max_io_bytes_) {
        max_io_bytes_ = mdts_bytes_;
    }
    if (max_io_bytes_ < mps_bytes()) {
        return failure(init_stage::identify_controller, blk::status::no_resource);
    }
    return blk::result();
}

blk::result controller::setup_io_queues()
{
    // 申请 1 个 SQ + 1 个 CQ（Set Features 的返回值可能少于请求值；
    // 这里只要设备接受 1 对即可，否则 Create Queue 会显式失败）。
    blk::result r = set_number_of_queues(1, 1);
    if (!r.ok()) {
        return failure(init_stage::io_queues, r.code, r.detail);
    }

    r = create_io_cq(IO_QID, IO_QUEUE_ENTRIES);
    if (!r.ok()) {
        return failure(init_stage::io_queues, r.code, r.detail);
    }

    r = create_io_sq(IO_QID, IO_QUEUE_ENTRIES, IO_QID);
    if (!r.ok()) {
        return failure(init_stage::io_queues, r.code, r.detail);
    }
    return blk::result();
}

blk::result controller::identify_namespaces()
{
    namespace_count_ = 0;

    // ONCS 在 Identify Controller 里；后面的循环会反复复用 scratch_ 取
    // NS 列表 / 单个 NS，所以先读到栈上。
    blk::result r = admin_identify(CNS_CONTROLLER, 0);
    if (!r.ok()) {
        return failure(init_stage::identify_namespaces, r.code, r.detail);
    }
    const auto* ctrl_id = static_cast<const NVMe::identify_ctrl_t*>(scratch_.va);
    const uint16_t oncs = ctrl_id->oncs;
    const bool discard_ok = (oncs & ONCS_DATASET_MANAGEMENT) != 0;
    const bool zeroes_ok = (oncs & ONCS_WRITE_ZEROES) != 0;

    // 只有一页 scratch_：每轮重新取一次 Active NS List，再取第 consumed 个
    // 非零 NSID。MAX_NAMESPACES 很小，多发的 NS List 命令可忽略。
    uint32_t consumed = 0;
    while (namespace_count_ < MAX_NAMESPACES) {
        r = admin_identify(CNS_ACTIVE_NS_LIST, 0);
        if (!r.ok()) {
            return failure(init_stage::identify_namespaces, r.code, r.detail);
        }

        const auto* list = static_cast<const NVMe::ns_list_t*>(scratch_.va);
        uint32_t nsid = 0;
        uint32_t seen = 0;
        for (uint32_t i = 0; i < 1024u; ++i) {
            if (list->nsid[i] == 0) {
                continue;
            }
            if (seen == consumed) {
                nsid = list->nsid[i];
                break;
            }
            ++seen;
        }
        ++consumed;
        if (nsid == 0) {
            break;
        }

        r = admin_identify(CNS_NAMESPACE, nsid);
        if (!r.ok()) {
            // NS 列表里列出但 Identify 失败：若是 INVALID_NAMESPACE 就跳过，
            // 其余错误按 bring-up 失败处理（不静默吞设备错误）。
            if (r.code == blk::status::io_error &&
                status_code(r.detail) == NVMe::status::INVALID_NAMESPACE_OR_FORMAT) {
                continue;
            }
            return failure(init_stage::identify_namespaces, r.code, r.detail);
        }

        const auto* ns = static_cast<const NVMe::identify_ns_nvm_t*>(scratch_.va);
        if (ns->nsze == 0) {
            continue;
        }

        const uint8_t flbas = static_cast<uint8_t>(ns->flbas & 0x0Fu);
        if (flbas > ns->nlbaf) {
            continue;
        }
        const auto* lbaf = reinterpret_cast<const NVMe::lbaf_entry_t*>(
            reinterpret_cast<const uint8_t*>(scratch_.va) + 128u +
            static_cast<uint32_t>(flbas) * 4u);
        const uint8_t lbads = lbaf->lbads;
        if (lbads < 9u || lbads > 16u) {
            host_->log(log_level::warn,
                       "nvme: ns %u unsupported lbads %u (skip)\n",
                       nsid, static_cast<uint32_t>(lbads));
            continue;
        }

        const uint32_t block_bytes = 1u << lbads;
        char ns_name[16];
        format_namespace_name(ns_name, static_cast<uint32_t>(sizeof(ns_name)), nsid);

        namespaces_[namespace_count_].bind(
            this, nsid, block_bytes, ns->nsze,
            max_io_bytes_, mps_bytes(), discard_ok, zeroes_ok, ns_name);
        ++namespace_count_;
    }
    return blk::result();
}

// ════════════════════════════════════════════════════════════════
// Admin 命令封装
// ════════════════════════════════════════════════════════════════

blk::result controller::admin_identify(uint8_t cns, uint32_t nsid)
{
    if (!scratch_.valid()) {
        return blk::result(blk::status::no_resource);
    }

    zero_bytes(scratch_.va, mps_bytes());

    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::IDENTIFY;
    cmd.fiedls.nsid = nsid;
    cmd.fiedls.DPTR1 = scratch_.pa;
    cmd.dwords[10] = static_cast<uint32_t>(cns);
    return execute(admin_, cmd, ADMIN_COMMAND_TIMEOUT_US);
}

blk::result controller::set_number_of_queues(uint16_t sq_count, uint16_t cq_count)
{
    if (sq_count == 0 || cq_count == 0) {
        return blk::result(blk::status::bad_param);
    }

    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::SET_FEATURES;
    cmd.dwords[10] = FID_NUMBER_OF_QUEUES;
    // NSQR[15:0] / NCQR[31:16]，都是 0's based。
    cmd.dwords[11] = ((static_cast<uint32_t>(cq_count) - 1u) << 16) |
                     (static_cast<uint32_t>(sq_count) - 1u);
    return execute(admin_, cmd, ADMIN_COMMAND_TIMEOUT_US);
}

blk::result controller::create_io_cq(uint16_t qid, uint16_t entries)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::CREATE_IO_COMPLETION_QUEUE;
    cmd.fiedls.DPTR1 = io_.cq.pa;                // CQ 内存基址
    cmd.dwords[10] = static_cast<uint32_t>(qid) |
                     ((static_cast<uint32_t>(entries) - 1u) << 16);
    cmd.dwords[11] = 0x1u;                       // PC=1, IEN=0, IV=0
    return execute(admin_, cmd, ADMIN_COMMAND_TIMEOUT_US);
}

blk::result controller::create_io_sq(uint16_t qid, uint16_t entries, uint16_t cqid)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::CREATE_IO_SUBMISSION_QUEUE;
    cmd.fiedls.DPTR1 = io_.sq.pa;                // SQ 内存基址
    cmd.dwords[10] = static_cast<uint32_t>(qid) |
                     ((static_cast<uint32_t>(entries) - 1u) << 16);
    cmd.dwords[11] = 0x1u | (static_cast<uint32_t>(cqid) << 16);   // PC=1, CQID
    return execute(admin_, cmd, ADMIN_COMMAND_TIMEOUT_US);
}

blk::result controller::delete_io_sq(uint16_t qid)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::DELETE_IO_SUBMISSION_QUEUE;
    cmd.dwords[10] = static_cast<uint32_t>(qid);
    return execute(admin_, cmd, ADMIN_COMMAND_TIMEOUT_US);
}

blk::result controller::delete_io_cq(uint16_t qid)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::DELETE_IO_COMPLETION_QUEUE;
    cmd.dwords[10] = static_cast<uint32_t>(qid);
    return execute(admin_, cmd, ADMIN_COMMAND_TIMEOUT_US);
}

// ════════════════════════════════════════════════════════════════
// 命令提交 / 完成（同步、轮询）
// ════════════════════════════════════════════════════════════════

blk::result controller::execute(queue_pair& queue,
                                NVMe::command::submit_command_common& cmd,
                                uint32_t timeout_us,
                                NVMe::command::complete_command_common* cqe_out)
{
    if (!queue.sq.valid() || !queue.cq.valid()) {
        return blk::result(blk::status::not_ready);
    }

    auto* sq = static_cast<NVMe::command::submit_command_common*>(queue.sq.va);
    auto* cq = static_cast<NVMe::command::complete_command_common*>(queue.cq.va);

    // CID 直接复用 SQ 槽位号（2 条目 + 单命令在飞 ⇒ 不会冲突）。
    // 门铃语义：写的是“下一个空闲槽位”，所以先推进 tail 再敲门铃。
    const uint16_t slot = queue.sq_tail;
    cmd.fiedls.cid = slot;
    sq[slot] = cmd;
    mmio_fence();
    queue.sq_tail = static_cast<uint16_t>((slot + 1u) & 1u);
    ring_sq_doorbell(queue);

    const uint64_t start = host_->now_us();
    for (;;) {
        // 每轮先栅栏再读 CQE：CQ 是普通（非 volatile）DMA 内存，
        // 没有这道屏障编译器可以把 phase 读取提到循环外，导致完成永远看不见。
        mmio_fence();
        const NVMe::command::complete_command_common& cqe = cq[queue.cq_head];
        if (static_cast<bool>(cqe.fields.phase) == queue.cq_phase) {
            const uint16_t status = cqe_status_field(cqe);
            if (cqe_out != nullptr) {
                *cqe_out = cqe;
            }

            queue.cq_head = static_cast<uint16_t>((queue.cq_head + 1u) & 1u);
            if (queue.cq_head == 0) {
                queue.cq_phase = !queue.cq_phase;
            }
            ring_cq_doorbell(queue);

            if (NVMe::status::is_error(status)) {
                return blk::result(blk::status::io_error, status);
            }
            return blk::result();
        }

        if ((regs_->controller_status & csts::CFS) != 0) {
            state_ = NVMe::CTRL_FAULT;
            return blk::result(blk::status::device_fault);
        }
        if ((host_->now_us() - start) >= timeout_us) {
            return blk::result(blk::status::timeout);
        }
        host_->delay_us(1);
    }
}

blk::result controller::wait_ready(bool target, uint64_t timeout_us)
{
    const uint64_t start = host_->now_us();
    for (;;) {
        const uint32_t csts_value = regs_->controller_status;
        if ((csts_value & csts::CFS) != 0) {
            state_ = NVMe::CTRL_FAULT;
            return blk::result(blk::status::device_fault);
        }
        if (((csts_value & csts::RDY) != 0) == target) {
            return blk::result();
        }
        if ((host_->now_us() - start) >= timeout_us) {
            return blk::result(blk::status::timeout);
        }
        host_->delay_us(10);
    }
}

void controller::ring_sq_doorbell(const queue_pair& queue)
{
    auto* base = reinterpret_cast<volatile uint8_t*>(doorbells_);
    mmio_write32(base, (2u * queue.qid) * doorbell_stride_, queue.sq_tail);
}

void controller::ring_cq_doorbell(const queue_pair& queue)
{
    auto* base = reinterpret_cast<volatile uint8_t*>(doorbells_);
    mmio_write32(base, (2u * queue.qid + 1u) * doorbell_stride_, queue.cq_head);
}

// ════════════════════════════════════════════════════════════════
// 单命令 I/O 出口
// ════════════════════════════════════════════════════════════════

blk::result controller::io_transfer(bool is_write, uint32_t nsid,
                                    uint32_t block_bytes, uint64_t lba,
                                    uint32_t blocks, uint64_t data_pa)
{
    if (blocks == 0) {
        return blk::result();
    }
    if (blocks > NLB_MAX_BLOCKS || block_bytes == 0) {
        return blk::result(blk::status::bad_param);
    }

    const uint64_t bytes = static_cast<uint64_t>(blocks) * block_bytes;
    if (bytes > max_io_bytes_) {
        return blk::result(blk::status::bad_param);
    }

    const uint64_t mps = mps_bytes();
    if ((data_pa & (mps - 1ull)) != 0 || (bytes & (mps - 1ull)) != 0) {
        return blk::result(blk::status::bad_param);
    }

    uint64_t prp1 = 0;
    uint64_t prp2 = 0;
    const blk::result pr = prp_.build(data_pa,
                                      static_cast<uint32_t>(bytes >> mps_shift_),
                                      prp1, prp2);
    if (!pr.ok()) {
        return pr;
    }

    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = is_write ? NVMe::command::io_opcode::WRITE
                                 : NVMe::command::io_opcode::READ;
    cmd.fiedls.nsid = nsid;
    cmd.fiedls.DPTR1 = prp1;
    cmd.fiedls.DPTR2 = prp2;
    cmd.dwords[10] = static_cast<uint32_t>(lba & 0xFFFFFFFFull);
    cmd.dwords[11] = static_cast<uint32_t>(lba >> 32);
    cmd.dwords[12] = static_cast<uint32_t>(blocks - 1u) & 0xFFFFu;

    return execute(io_, cmd, IO_COMMAND_TIMEOUT_US);
}

blk::result controller::read(uint32_t nsid, uint32_t block_bytes,
                             uint64_t lba, uint32_t blocks, uint64_t data_pa)
{
    if (state_ != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    if (blocks == 0) {
        return blk::result();
    }
    if (nsid == 0 || block_bytes == 0 || blocks > NLB_MAX_BLOCKS) {
        return blk::result(blk::status::bad_param);
    }

    namespace_device* ns = find_namespace(nsid);
    if (ns == nullptr) {
        return blk::result(blk::status::not_found);
    }
    if (ns->logical_block_size() != block_bytes) {
        return blk::result(blk::status::bad_param);
    }
    if (lba >= ns->block_count() ||
        static_cast<uint64_t>(blocks) > ns->block_count() - lba) {
        return blk::result(blk::status::out_of_range);
    }

    return map_io_result(io_transfer(false, nsid, block_bytes, lba, blocks, data_pa));
}

blk::result controller::write(uint32_t nsid, uint32_t block_bytes,
                              uint64_t lba, uint32_t blocks, uint64_t data_pa)
{
    if (state_ != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    if (blocks == 0) {
        return blk::result();
    }
    if (nsid == 0 || block_bytes == 0 || blocks > NLB_MAX_BLOCKS) {
        return blk::result(blk::status::bad_param);
    }

    namespace_device* ns = find_namespace(nsid);
    if (ns == nullptr) {
        return blk::result(blk::status::not_found);
    }
    if (ns->logical_block_size() != block_bytes) {
        return blk::result(blk::status::bad_param);
    }
    if (lba >= ns->block_count() ||
        static_cast<uint64_t>(blocks) > ns->block_count() - lba) {
        return blk::result(blk::status::out_of_range);
    }

    return map_io_result(io_transfer(true, nsid, block_bytes, lba, blocks, data_pa));
}

blk::result controller::flush(uint32_t nsid)
{
    if (state_ != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    if (find_namespace(nsid) == nullptr) {
        return blk::result(blk::status::not_found);
    }

    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::io_opcode::FLUSH;
    cmd.fiedls.nsid = nsid;
    return execute(io_, cmd, IO_COMMAND_TIMEOUT_US);
}

blk::result controller::discard(uint32_t nsid, uint64_t lba, uint32_t blocks)
{
    if (state_ != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    if (blocks == 0) {
        return blk::result();
    }

    namespace_device* ns = find_namespace(nsid);
    if (ns == nullptr) {
        return blk::result(blk::status::not_found);
    }
    if (!ns->discard_supported_) {
        return blk::result(blk::status::unsupported);
    }
    if (lba >= ns->block_count() ||
        static_cast<uint64_t>(blocks) > ns->block_count() - lba) {
        return blk::result(blk::status::out_of_range);
    }
    if (!scratch_.valid()) {
        return blk::result(blk::status::no_resource);
    }

    // Dataset Management：1 个 Range，描述符放在 scratch_ 前 16 字节。
    zero_bytes(scratch_.va, 16);
    auto* range = static_cast<uint8_t*>(scratch_.va);
    *reinterpret_cast<uint32_t*>(range + 0) = 0;                       // Context Attributes
    *reinterpret_cast<uint32_t*>(range + 4) = blocks - 1u;             // Length (0's based)
    *reinterpret_cast<uint64_t*>(range + 8) = lba;                     // Starting LBA

    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::io_opcode::DATASET_MANAGEMENT;
    cmd.fiedls.nsid = nsid;
    cmd.fiedls.DPTR1 = scratch_.pa;
    cmd.dwords[10] = 0;                          // NR=0（1 个 range）
    cmd.dwords[11] = DSM_ATTR_DEALLOCATE;
    return map_io_result(execute(io_, cmd, IO_COMMAND_TIMEOUT_US));
}

blk::result controller::write_zeroes(uint32_t nsid, uint64_t lba, uint32_t blocks)
{
    if (state_ != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    if (blocks == 0) {
        return blk::result();
    }
    if (blocks > NLB_MAX_BLOCKS) {
        return blk::result(blk::status::bad_param);
    }

    namespace_device* ns = find_namespace(nsid);
    if (ns == nullptr) {
        return blk::result(blk::status::not_found);
    }
    if (!ns->write_zeroes_supported_) {
        return blk::result(blk::status::unsupported);
    }
    if (lba >= ns->block_count() ||
        static_cast<uint64_t>(blocks) > ns->block_count() - lba) {
        return blk::result(blk::status::out_of_range);
    }

    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::io_opcode::WRITE_ZEROES;
    cmd.fiedls.nsid = nsid;
    cmd.dwords[10] = static_cast<uint32_t>(lba & 0xFFFFFFFFull);
    cmd.dwords[11] = static_cast<uint32_t>(lba >> 32);
    cmd.dwords[12] = static_cast<uint32_t>(blocks - 1u) & 0xFFFFu;
    return map_io_result(execute(io_, cmd, IO_COMMAND_TIMEOUT_US));
}

// ════════════════════════════════════════════════════════════════
// 资源释放 / 元数据
// ════════════════════════════════════════════════════════════════

void controller::release_host_resources()
{
    if (host_ == nullptr) {
        return;
    }

    if (admin_.sq.valid()) { host_->dma_free(admin_.sq); }
    if (admin_.cq.valid()) { host_->dma_free(admin_.cq); }
    if (io_.sq.valid())    { host_->dma_free(io_.sq); }
    if (io_.cq.valid())    { host_->dma_free(io_.cq); }
    if (scratch_.valid())  { host_->dma_free(scratch_); }
    if (prp_list_.valid()) { host_->dma_free(prp_list_); }

    admin_ = queue_pair{};
    io_ = queue_pair{};
    scratch_ = dma_buffer{};
    prp_list_ = dma_buffer{};
    prp_.configure(dma_buffer{}, 12);
}

void controller::build_identity(const NVMe::identify_ctrl_t& id)
{
    identity_ = controller_identity{};
    identity_.vid = id.vid;
    identity_.ssvid = id.ssvid;
    identity_.cntlid = id.cntlid;
    identity_.version = id.ver;
    copy_trim(identity_.serial, static_cast<uint32_t>(sizeof(identity_.serial)),
              id.sn, static_cast<uint32_t>(sizeof(id.sn)));
    copy_trim(identity_.model, static_cast<uint32_t>(sizeof(identity_.model)),
              id.mn, static_cast<uint32_t>(sizeof(id.mn)));
    copy_trim(identity_.firmware, static_cast<uint32_t>(sizeof(identity_.firmware)),
              id.fr, static_cast<uint32_t>(sizeof(id.fr)));
}

void controller::set_name(const char* name)
{
    if (name == nullptr) {
        name_[0] = '\0';
        return;
    }

    uint32_t len = 0;
    while (len < static_cast<uint32_t>(sizeof(name_) - 1u) && name[len] != '\0') {
        ++len;
    }
    copy_trim(name_, static_cast<uint32_t>(sizeof(name_)),
              reinterpret_cast<const uint8_t*>(name), len);
}

void controller::format_namespace_name(char* out, uint32_t capacity, uint32_t nsid) const
{
    if (out == nullptr || capacity == 0) {
        return;
    }

    uint32_t pos = 0;
    for (uint32_t i = 0; i < (uint32_t)sizeof(name_) && name_[i] != '\0'; ++i) {
        if ((pos + 1u) >= capacity) {
            out[pos] = '\0';
            return;
        }
        out[pos++] = name_[i];
    }
    if ((pos + 1u) >= capacity) {
        out[pos] = '\0';
        return;
    }
    out[pos++] = 'n';

    char digits[10];
    uint32_t n = 0;
    if (nsid == 0) {
        digits[n++] = '0';
    } else {
        while (nsid != 0 && n < (uint32_t)sizeof(digits)) {
            digits[n++] = static_cast<char>('0' + (nsid % 10u));
            nsid /= 10u;
        }
    }
    while (n > 0 && (pos + 1u) < capacity) {
        out[pos++] = digits[--n];
    }
    out[pos] = '\0';
}

} // namespace nvme
