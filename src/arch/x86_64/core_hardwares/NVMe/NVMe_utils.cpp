#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include <arch/x86_64/cpuid_intel.h>

// ============================================================
// Doorbell 寄存器读写
// NVMe Spec 3.1.2:
//   SQyTDBL @ BAR0 + 1000h + ((2*y)   * (4 << CAP.DSTRD))
//   CQyHDBL @ BAR0 + 1000h + ((2*y+1) * (4 << CAP.DSTRD))
//   stride = 4 << DSTRD (bytes),  = 1 << DSTRD (u32 units)
//
// 写序纪律（BUG_mmio_optimized_away_draft.md §4.2）：
//   队列内存写 → 编译屏障 → doorbell 写 → mfence
// · 编译屏障挡的是**编译器**：doorbell 是 volatile，但队列写是普通内存，
//   没有屏障时 GCC 仍可把 doorbell 挪到队列写之前（"先响铃后填表"）。
// · mfence 挡的是 **CPU**：保证 doorbell 前的写在本核之外可见的次序。
//   两者职责不同，缺一不可；mfence 不挡编译器。
// ============================================================
#define NVME_MMIO_COMPILER_BARRIER() asm volatile("" ::: "memory")

void NVMe_Controller::sq_dorbell_write(u32 qid, u32 value)
{
    NVME_MMIO_COMPILER_BARRIER();
    doorbells[(u32)qid * 2 * doorbell_stride_u32] = value;
    asm volatile("mfence" ::: "memory");
}

void NVMe_Controller::cq_dorbell_write(u32 qid, u32 value)
{
    NVME_MMIO_COMPILER_BARRIER();
    doorbells[((u32)qid * 2 + 1) * doorbell_stride_u32] = value;
    asm volatile("mfence" ::: "memory");
}

u32 NVMe_Controller::sq_dorbell_read(u32 qid)
{
    return doorbells[(u32)qid * 2 * doorbell_stride_u32];
}

u32 NVMe_Controller::cq_dorbell_read(u32 qid)
{
    return doorbells[((u32)qid * 2 + 1) * doorbell_stride_u32];
}

NVMe_Controller::io_counters_t NVMe_Controller::get_io_counters() const
{
    io_counters_t c{};
    if (sqs != nullptr) {
        for (u16 q = 0; q < sq_count; ++q) {
            c.submit += __atomic_load_n(
                &sqs[q].accumulated_submit_cmds_count, __ATOMIC_RELAXED);
            c.processed += __atomic_load_n(
                &sqs[q].accumulated_processed_cmds_count, __ATOMIC_RELAXED);
        }
    }
    if (cqs != nullptr) {
        for (u16 q = 0; q < cq_count; ++q) {
            c.irq += __atomic_load_n(&cqs[q].interrupt_count, __ATOMIC_RELAXED);
        }
    }
    return c;
}
void NVMe_Controller::msix_enable(u32 x2apic_id, u16 msix_vec, u8 cpu_vec)
{
    MSIX_entry_t& entry=this->msix_table[msix_vec];

    // 1. Mask 该 entry，编程期间不触发中断
    entry.vector_control |= 1u;
    asm volatile("mfence" ::: "memory");

    // 2. 编程 MSI-X Address/Data — 严格遵循 d6749eb7 的硬件时序:
    //    upper → addr → upper=0 → data
    u32 addr = 0xfee00000 | ((x2apic_id & 0xff) << 12);
    u32 upper_addr = x2apic_id & ~0xff;
    entry.message_upper_addr = upper_addr;
    entry.message_addr       = addr;
    entry.message_upper_addr = 0;
    entry.message_data       = cpu_vec;
    asm volatile("mfence" ::: "memory");

    // 3. Unmask
    entry.vector_control &= ~1u;
    asm volatile("mfence" ::: "memory");
}
int NVMe_Controller::msix_vec_alloc(u32 processor_id, u16 msix_vec)
{
    // msix_vec 0=Admin CQ, ≥1=IO CQ → 与 cq_count 比较确保不越界
    if (msix_vec >= this->cq_count || processor_id >= logical_processor_count)
        return -EINVAL;

    // ── 构造 interrupt_token ──
    // token_private 编码:
    //   lo 64 bits = NVMe_Controller* (this)
    //   hi 64 bits = CQ ID (= msix_vec, 0=Admin, ≥1=IO CQ)
    // interrupt_handle 从 token_private 提取两者后统一分发到 cq_interrupt_handler(qid)
    __uint128_t token_private = (__uint128_t)(u64)this;
    token_private |= (__uint128_t)(u64)msix_vec << 64;
    interrupt_token_t token = { token_private, 0, NVMe_Controller::interrupt_handle };

    int vec_rc = out_interrupt_vec_alloc(&token, processor_id);
    if (vec_rc < 0)
        return vec_rc;
    u8 vec = static_cast<u8>(vec_rc);

    // 跟踪分配状态（offline → msix_vec_free 时使用）
    if (msix_vec == 0) {
        ADmin_queue_belonged_processor = processor_id;
        ADmin_queue_vec = vec;
    }

    // ── 用 tran_get_x2apic_id 通过 GS slot 获取目标处理器的 x2APIC ID ──
    u32 x2apicid = tran_get_x2apic_id(processor_id);
    if (x2apicid == 0xFFFFFFFF) {
        (void)out_interrupt_vec_free(vec, processor_id);
        return -ENODEV;
    }
    msix_enable(x2apicid, msix_vec, vec);
    return 0;
}

int NVMe_Controller::msix_vec_free(u16 msix_vec)
{
    MSIX_entry_t& entry = this->msix_table[msix_vec];

    // ── 从 MSI-X entry 还原 IDT vector 和目标 x2APIC ID ──
    u8 vec = (u8)entry.message_data;
    u32 apic_id = (entry.message_upper_addr << 8)
                      | ((entry.message_addr >> 12) & 0xff);

    // ── 用 tran_get_processor_id 通过 GS slot 查表: x2apic_id → processor_id ──
    u32 processor_id = tran_get_processor_id(apic_id);
    if (processor_id == 0xFFFFFFFF)
        return -ENODEV;

    int free_rc = out_interrupt_vec_free(vec, processor_id);
    if (free_rc < 0)
        return free_rc;

    if (msix_vec == 0) {
        ADmin_queue_belonged_processor = ~0;
        ADmin_queue_vec = 0xff;
    }
    // Mask entry
    entry.vector_control |= 1u;
    return 0;
}

// ============================================================
// PCIe 枚举回调：NVMe 设备发现
// ============================================================
namespace {
    // 临时存储扫描到的 NVMe 设备（最大 64 个）
    static constexpr u32 NVME_DISCOVERY_MAX = 64;
    static struct {
        u16 seg;
        u8  bus;
        u8  dev;
        u8  func;
        vaddr_t  ecam_va;
    } nvme_discovered[NVME_DISCOVERY_MAX];
    static u32 nvme_discovered_count = 0;
}

void pcie_nvme_on_device(u16 seg, u8 bus, u8 dev, u8 func,
                         vaddr_t ecam_va)
{
    if (nvme_discovered_count >= NVME_DISCOVERY_MAX) return;
    u32 i = nvme_discovered_count;
    nvme_discovered[i].seg     = seg;
    nvme_discovered[i].bus     = bus;
    nvme_discovered[i].dev     = dev;
    nvme_discovered[i].func    = func;
    nvme_discovered[i].ecam_va = ecam_va;
    nvme_discovered_count = i + 1;
}

void pcie_nvme_scan_complete()
{
    u32 count = nvme_discovered_count;
    if (count == 0) return;

    NVMe_Controller::node_array = new NVMe_Controller::node[count]();
    NVMe_Controller::controllers_count = count;

    for (u32 i = 0; i < count; i++) {
        NVMe_Controller::node_array[i].pcie_seg  = nvme_discovered[i].seg;
        NVMe_Controller::node_array[i].pcie_bus  = nvme_discovered[i].bus;
        NVMe_Controller::node_array[i].pcie_dev  = nvme_discovered[i].dev;
        NVMe_Controller::node_array[i].pcie_func = nvme_discovered[i].func;
        NVMe_Controller::node_array[i].ecam_va  = nvme_discovered[i].ecam_va;
        NVMe_Controller::node_array[i].controller = nullptr;
    }
}

bool NVMe_Controller::identity_verify(const Identity* t) const
{
    if (!t) return false;
    if (identity.vid    != t->vid)    return false;
    if (identity.did    != t->did)    return false;
    if (identity.ssvid  != t->ssvid)  return false;
    if (identity.cntlid != t->cntlid) return false;
    for (int i = 0; i < 20; i++)
        if (identity.serial[i] != t->serial[i]) 
            return false;
    for (int i = 0; i < 40; i++)
        if (identity.model[i]  != t->model[i])  
            return false;
    return true;
}