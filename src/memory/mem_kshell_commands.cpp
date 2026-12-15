/**
 * @file mem_kshell_commands.cpp
 * @brief kshell 内存操作命令实现
 *
 * 包含 palloc/pfree/valloc/vfree/pread/pwrite/pmap/punmap/dmap/stackalloc。
 * 零 libc/libc++ 依赖。
 *
 * @note KURD 纪律：所有调用内存后端的命令直接返回后端的一手 KURD，
 *       不使用 INFR_LOCATIONS::KSHELL 封装伪造的 KURD。
 *       命令业务层不做分配释放记忆——内存业务层自洽管理。
 *
 * @note kshell_v2 适配：命令输出改走 exec_log_slice（每条命令一片），
 *       级别用 klog::level_t，不再用 kio::kout 流式拼接。
 */
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "util/lock.h"
#include "util/OS_utils.h"
#include "memory/FreePagesAllocator.h"
#include "memory/all_pages_arr.h"
#include "memory/kpoolmemmgr.h"
#include "memory/AddresSpace.h"
#include "memory/pgtable_page.h"
#include "ummu/fault.h"                 // 测试注入：ummu_fault_inject_set
#include "ummu/ummu.h"                  // 测试钩子：ummu_anon_max_order_set

// ── 辅助 ────────────────────────────────────────────────────────

static bool tok_eq(const token_t& t, const char* s) {
    size_t n = strlen_in_kernel(s);
    return (t.len == n) && (strcmp_in_kernel(t.str, s, n) == 0);
}

// ── palloc ─────────────────────────────────────────────────────

KURD_t cmd_palloc(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: palloc <size_bytes> [align_log2] [type]\n");
        return KURD_t{};
    }

    uint64_t size;
    if (!token_to_uint64(line->tokens[1], &size) || (size & 0xFFF) != 0 || size == 0) {
        out.print(klog::level::ERROR, "[ERROR] size must be >0 and page-aligned (4KB multiple)\n");
        return KURD_t{};
    }

    uint64_t align = 0;
    if (line->token_count >= 3) {
        if (!token_to_uint64(line->tokens[2], &align) || align < 12 || align > 30) {
            out.print(klog::level::ERROR, "[ERROR] align_log2 must be 12-30\n");
            return KURD_t{};
        }
    }

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = (uint8_t)align;

    KURD_t kurd;
    phyaddr_t pa = FreePagesAllocator::alloc(size, params, page_state_t::kernel_pinned, kurd);
    if (pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        out.print(klog::level::ERROR, "[ERROR] palloc failed (result=%u reason=%u)\n",
                  (unsigned)kurd.result, (unsigned)kurd.reason);
        return kurd;
    }

    out.print(klog::level::INFO, "[palloc] phyaddr=0x%llx  size=%llu\n",
              (unsigned long long)pa, (unsigned long long)size);
    return kurd;
}

// ── pfree ─────────────────────────────────────────────────────

KURD_t cmd_pfree(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: pfree <phyaddr> <size_bytes>\n");
        return KURD_t{};
    }

    uint64_t pa, size;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or size\n");
        return KURD_t{};
    }

    KURD_t kr = FreePagesAllocator::free(pa, size);
    if (error_kurd(kr)) {
        out.print(klog::level::ERROR, "[ERROR] pfree failed (reason=%u)\n", (unsigned)kr.reason);
        return kr;
    }

    out.print(klog::level::INFO, "[pfree] Freed phyaddr=0x%llx size=%llu\n",
              (unsigned long long)pa, (unsigned long long)size);
    return kr;
}

// ── valloc ─────────────────────────────────────────────────────

KURD_t cmd_valloc(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: valloc <pages_count> [align_log2] [type]\n");
        return KURD_t{};
    }

    uint64_t pages;
    if (!token_to_uint64(line->tokens[1], &pages) || pages == 0 || pages > 0x100000) {
        out.print(klog::level::ERROR, "[ERROR] pages must be 1-1048576\n");
        return KURD_t{};
    }

    uint64_t align = 0;
    if (line->token_count >= 3) {
        if (!token_to_uint64(line->tokens[2], &align) || align > 30) {
            out.print(klog::level::ERROR, "[ERROR] invalid align_log2\n");
            return KURD_t{};
        }
    }

    KURD_t kurd;
    static uint64_t s_valloc_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_valloc_", ++s_valloc_seq);
    void* va = __wrapped_pgs_valloc(&kurd, pages, page_state_t::kernel_pinned, (uint8_t)align,
                                    interval_name);
    if (error_kurd(kurd) || va == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] valloc failed (result=%u reason=%u)\n",
                  (unsigned)kurd.result, (unsigned)kurd.reason);
        return kurd;
    }

    out.print(klog::level::INFO, "[valloc] vaddr=0x%llx  pages=%llu\n",
              (unsigned long long)(uint64_t)va, (unsigned long long)pages);
    return kurd;
}

// ── vfree ─────────────────────────────────────────────────────

KURD_t cmd_vfree(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: vfree <vaddr> <pages_count>\n");
        return KURD_t{};
    }

    uint64_t va, pages;
    if (!token_to_uint64(line->tokens[1], &va) || !token_to_uint64(line->tokens[2], &pages)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or page count\n");
        return KURD_t{};
    }

    KURD_t kr = __wrapped_pgs_vfree((void*)va, pages);
    if (error_kurd(kr)) {
        out.print(klog::level::ERROR, "[ERROR] vfree failed (reason=%u)\n", (unsigned)kr.reason);
        return kr;
    }

    out.print(klog::level::INFO, "[vfree] Freed vaddr=0x%llx pages=%llu\n",
              (unsigned long long)va, (unsigned long long)pages);
    return kr;
}

// ── pread ─────────────────────────────────────────────────────

KURD_t cmd_pread(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: pread <phyaddr> <size_bytes> [hex/dec/ascii]\n");
        return KURD_t{};
    }

    uint64_t pa, size;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or size\n");
        return KURD_t{};
    }
    if (size != 1 && size != 2 && size != 4 && size != 8) {
        out.print(klog::level::ERROR, "[ERROR] size must be 1/2/4/8 bytes\n");
        return KURD_t{};
    }

    numer_system_select fmt = HEX;
    if (line->token_count >= 4 && tok_eq(line->tokens[3], "dec")) fmt = DEC;

    // 通过临时只读映射读取物理地址
    pgaccess rd_acc = {1,0,1,0,1,WB};  // kernel, R, no X
    vm_interval iv = {
        .vpn = 0,
        .ppn = (pa & ~0xFFFULL) >> 12,
        .npages = 2,
        .access = rd_acc
    };
    KURD_t map_kurd;
    static uint64_t s_pread_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_pread_", ++s_pread_seq);
    vaddr_t mapped = Kspace_pinterval_alloc_and_map(iv, &map_kurd, interval_name);
    if (mapped == 0 || error_kurd(map_kurd)) {
        out.print(klog::level::ERROR, "[ERROR] Failed to map physical address\n");
        return map_kurd;
    }

    uint64_t offset = pa & 0xFFF;
    uint64_t value = 0;
    uint8_t* src = (uint8_t*)(mapped + offset);
    for (uint64_t i = 0; i < size; i++) {
        value |= ((uint64_t)src[i]) << (i * 8);
    }

    vm_interval unmap_iv = {
        .vpn = mapped >> 12,
        .ppn = iv.ppn,
        .npages = 2,
        .access = rd_acc
    };
    KURD_t unmap_kurd = Kspace_phyaddr_direct_unmap(unmap_iv);

    if (fmt == HEX) {
        out.print(klog::level::INFO, "[pread] phyaddr=0x%llx (size=%llu): 0x%llx\n",
                  (unsigned long long)pa, (unsigned long long)size, (unsigned long long)value);
    } else if (fmt == DEC) {
        out.print(klog::level::INFO, "[pread] phyaddr=0x%llx (size=%llu): %llu\n",
                  (unsigned long long)pa, (unsigned long long)size, (unsigned long long)value);
    } else {
        char txt[9];
        for (uint64_t i = 0; i < size; i++) {
            char c = (char)((value >> (i * 8)) & 0xFF);
            txt[i] = (c >= 0x20 && c < 0x7F) ? c : '.';
        }
        txt[size] = '\0';
        out.print(klog::level::INFO, "[pread] phyaddr=0x%llx (size=%llu): %s\n",
                  (unsigned long long)pa, (unsigned long long)size, txt);
    }

    if (error_kurd(unmap_kurd)) return unmap_kurd;
    return map_kurd;
}

// ── pwrite ────────────────────────────────────────────────────

KURD_t cmd_pwrite(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: pwrite <phyaddr> <value> [size]\n");
        return KURD_t{};
    }

    uint64_t pa, value;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &value)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or value\n");
        return KURD_t{};
    }

    uint64_t size = 4;
    if (line->token_count >= 4) {
        uint64_t sz;
        if (token_to_uint64(line->tokens[3], &sz)) {
            if (sz != 1 && sz != 2 && sz != 4 && sz != 8) {
                out.print(klog::level::ERROR, "[ERROR] size must be 1/2/4/8\n");
                return KURD_t{};
            }
            size = sz;
        }
    }

    pgaccess rw_acc = {1,1,1,0,1,WB};  // kernel, RW, no X
    vm_interval iv = {
        .vpn = 0,
        .ppn = (pa & ~0xFFFULL) >> 12,
        .npages = 2,
        .access = rw_acc
    };
    KURD_t mk;
    static uint64_t s_pwrite_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_pwrite_", ++s_pwrite_seq);
    vaddr_t mapped = Kspace_pinterval_alloc_and_map(iv, &mk, interval_name);
    if (mapped == 0 || error_kurd(mk)) {
        out.print(klog::level::ERROR, "[ERROR] Failed to map physical address\n");
        return mk;
    }

    uint64_t offset = pa & 0xFFF;
    uint8_t* dst = (uint8_t*)(mapped + offset);
    for (uint64_t i = 0; i < size; i++) {
        dst[i] = (uint8_t)((value >> (i * 8)) & 0xFF);
    }

    vm_interval um = {
        .vpn = mapped >> 12,
        .ppn = iv.ppn,
        .npages = 2,
        .access = rw_acc
    };
    KURD_t umk = Kspace_phyaddr_direct_unmap(um);

    out.print(klog::level::INFO, "[pwrite] Wrote 0x%llx to phyaddr=0x%llx (size=%llu)\n",
              (unsigned long long)value, (unsigned long long)pa, (unsigned long long)size);

    if (error_kurd(umk)) return umk;
    return mk;
}

// ── pmap ──────────────────────────────────────────────────────

KURD_t cmd_pmap(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 4) {   // cmd + phyaddr + vaddr + size（之前误写 <3 → 会越界读 tokens[3]）
        out.print(klog::level::ERROR, "[ERROR] Usage: pmap <phyaddr> <vaddr|0> <size_bytes> [access]\n");
        return KURD_t{};
    }

    uint64_t pa, va, size;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &va) ||
        !token_to_uint64(line->tokens[3], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid parameters\n");
        return KURD_t{};
    }

    pgaccess access = KspacePageTable::PG_RW;
    if (line->token_count >= 5) {
        const token_t& a = line->tokens[4];
        if (tok_eq(a, "R"))    access = KspacePageTable::PG_R;
        else if (tok_eq(a, "RX")) {
            access = KspacePageTable::PG_RW;
            access.is_executable = 1;
            access.is_writeable = 0;
            access.is_readable = 1;
        }
        else if (tok_eq(a, "RW"))  access = KspacePageTable::PG_RW;
        else if (tok_eq(a, "RWX")) access = KspacePageTable::PG_RWX;
    }

    vm_interval iv = {
        .vpn = va >> 12,
        .ppn = pa >> 12,
        .npages = size >> 12,
        .access = access
    };
    static uint64_t s_pmap_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_pmap_", ++s_pmap_seq);
    KURD_t mk = Kspace_phyaddr_direct_map(iv, interval_name);
    if (error_kurd(mk)) {
        out.print(klog::level::ERROR, "[ERROR] pmap failed\n");
        return mk;
    }

    out.print(klog::level::INFO, "[pmap] phyaddr=0x%llx → vaddr=0x%llx size=%llu\n",
              (unsigned long long)pa, (unsigned long long)va, (unsigned long long)size);
    return mk;
}

// ── punmap ────────────────────────────────────────────────────

KURD_t cmd_punmap(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: punmap <vaddr> <size_bytes>\n");
        return KURD_t{};
    }

    uint64_t va, size;
    if (!token_to_uint64(line->tokens[1], &va) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid parameters\n");
        return KURD_t{};
    }

    pgaccess rd_acc = {1,0,1,0,1,WB};
    vm_interval iv = {
        .vpn = va >> 12,
        .ppn = 0,
        .npages = size >> 12,
        .access = rd_acc
    };
    KURD_t kr = Kspace_phyaddr_direct_unmap(iv);
    if (error_kurd(kr)) {
        out.print(klog::level::ERROR, "[ERROR] punmap failed (reason=%u)\n", (unsigned)kr.reason);
        return kr;
    }

    out.print(klog::level::WARNING, "[punmap] Unmapped vaddr=0x%llx size=%llu [WARNING] Accessing this address will page fault\n",
              (unsigned long long)va, (unsigned long long)size);
    return kr;
}

// ── dmap ──────────────────────────────────────────────────────

KURD_t cmd_dmap(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: dmap <phyaddr> <size_bytes>\n");
        return KURD_t{};
    }

    uint64_t pa, size;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid parameters\n");
        return KURD_t{};
    }

    pgaccess rw_acc = {1,1,1,0,1,WB};
    vm_interval iv = {
        .vpn = 0,
        .ppn = pa >> 12,
        .npages = size >> 12,
        .access = rw_acc
    };
    KURD_t mk;
    static uint64_t s_dmap_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_dmap_", ++s_dmap_seq);
    vaddr_t mapped = Kspace_pinterval_alloc_and_map(iv, &mk, interval_name);
    if (mapped == 0 || error_kurd(mk)) {
        out.print(klog::level::ERROR, "[ERROR] dmap failed\n");
        return mk;
    }

    out.print(klog::level::INFO, "[dmap] phyaddr=0x%llx → vaddr=0x%llx size=%llu\n",
              (unsigned long long)pa, (unsigned long long)mapped, (unsigned long long)size);
    return mk;
}

// ── stackalloc ────────────────────────────────────────────────

KURD_t cmd_stackalloc(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: stackalloc <pages_count>\n");
        return KURD_t{};
    }

    uint64_t pages;
    if (!token_to_uint64(line->tokens[1], &pages) || pages == 0 || pages > 256) {
        out.print(klog::level::ERROR, "[ERROR] pages must be 1-256\n");
        return KURD_t{};
    }

    // 布局（低→高）：
    //   [bottom-4096, bottom)  guard（未映射）
    //   [bottom, top)          可用栈页；top = bottom + pages*4096
    //   top - 64               新线程初始 rsp（kthread_init 同式）
    // stack_alloc 返回 bottom（低地址），不是栈顶——此处曾把方向写反。
    KURD_t kurd;
    static uint64_t s_stackalloc_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_stackalloc_", ++s_stackalloc_seq);
    vaddr_t stack_bottom = stack_alloc(&kurd, pages, interval_name);
    if (error_kurd(kurd) || stack_bottom == 0) {
        out.print(klog::level::ERROR, "[ERROR] stack_alloc failed (result=%u reason=%u)\n",
                  (unsigned)kurd.result, (unsigned)kurd.reason);
        return kurd;
    }

    vaddr_t stack_top = stack_bottom + (pages * 4096);
    vaddr_t guard_page = stack_bottom - 4096;

    out.print(klog::level::INFO, "[stackalloc] top=0x%llx  bottom=0x%llx  guard_page=0x%llx\n",
              (unsigned long long)stack_top, (unsigned long long)stack_bottom,
              (unsigned long long)guard_page);
    return kurd;
}

// ── kvread ─────────────────────────────────────────────────────

KURD_t cmd_kvread(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: kvread <vaddr> <size> [hex/dec/ascii]\n");
        return KURD_t{};
    }

    uint64_t va, size;
    if (!token_to_uint64(line->tokens[1], &va) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or size\n");
        return KURD_t{};
    }
    if (size != 1 && size != 2 && size != 4 && size != 8) {
        out.print(klog::level::ERROR, "[ERROR] size must be 1/2/4/8 bytes\n");
        return KURD_t{};
    }

    enum { HEX, DEC, ASCII } fmt = HEX;
    if (line->token_count >= 4) {
        if (tok_eq(line->tokens[3], "dec"))   fmt = DEC;
        else if (tok_eq(line->tokens[3], "ascii")) fmt = ASCII;
    }

    uint8_t* src = (uint8_t*)(uint64_t)va;
    uint64_t value = 0;
    for (uint64_t i = 0; i < size; i++) value |= ((uint64_t)src[i]) << (i * 8);

    if (fmt == HEX) {
        out.print(klog::level::INFO, "[kvread] vaddr=0x%llx (size=%llu): 0x%llx\n",
                  (unsigned long long)va, (unsigned long long)size, (unsigned long long)value);
    } else if (fmt == DEC) {
        out.print(klog::level::INFO, "[kvread] vaddr=0x%llx (size=%llu): %llu\n",
                  (unsigned long long)va, (unsigned long long)size, (unsigned long long)value);
    } else {
        char txt[9];
        for (uint64_t i = 0; i < size; i++) {
            char c = (char)((value >> (i*8)) & 0xFF);
            txt[i] = (c >= 0x20 && c < 0x7F) ? c : '.';
        }
        txt[size] = '\0';
        out.print(klog::level::INFO, "[kvread] vaddr=0x%llx (size=%llu): %s\n",
                  (unsigned long long)va, (unsigned long long)size, txt);
    }
    return KURD_t{};
}

// ── kvwrite ────────────────────────────────────────────────────

KURD_t cmd_kvwrite(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: kvwrite <vaddr> <value> [size]\n");
        return KURD_t{};
    }

    uint64_t va, value;
    if (!token_to_uint64(line->tokens[1], &va) || !token_to_uint64(line->tokens[2], &value)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or value\n");
        return KURD_t{};
    }

    uint64_t size = 4;
    if (line->token_count >= 4) {
        uint64_t sz;
        if (token_to_uint64(line->tokens[3], &sz)) {
            if (sz != 1 && sz != 2 && sz != 4 && sz != 8) {
                out.print(klog::level::ERROR, "[ERROR] size must be 1/2/4/8\n");
                return KURD_t{};
            }
            size = sz;
        }
    }

    uint8_t* dst = (uint8_t*)(uint64_t)va;
    for (uint64_t i = 0; i < size; i++) dst[i] = (uint8_t)((value >> (i*8)) & 0xFF);

    out.print(klog::level::INFO, "[kvwrite] Wrote 0x%llx to vaddr=0x%llx (size=%llu)\n",
              (unsigned long long)value, (unsigned long long)va, (unsigned long long)size);
    return KURD_t{};
}

// ── phymem ─────────────────────────────────────────────────────

KURD_t cmd_phymem(const line_t* line, exec_log_slice& out) {
    (void)line;

    out.print(klog::level::INFO, "=== Physical Memory Segments (%llu) ===\n",
              (unsigned long long)phymem_segments_count);
    for (uint64_t i = 0; i < phymem_segments_count; i++) {
        const auto& s = phymem_segments[i];
        const char* type_str = "?";
        switch (s.type) {
            case freeSystemRam: type_str = "Free RAM"; break;
            case OS_ALLOCATABLE_MEMORY: type_str = "Allocatable"; break;
            case OS_KERNEL_DATA: type_str = "Kernel Data"; break;
            case OS_KERNEL_CODE: type_str = "Kernel Code"; break;
            case OS_KERNEL_STACK: type_str = "Kernel Stack"; break;
            case OS_HARDWARE_GRAPHIC_BUFFER: type_str = "Graphic Buf"; break;
            case OS_PGTB_SEGS: type_str = "Page Tables"; break;
            case OS_RESERVED_MEMORY: type_str = "Reserved"; break;
            case OS_MEMSEG_HOLE: type_str = "Hole"; break;
            case EFI_BOOT_SERVICES_CODE: type_str = "EFI BSC"; break;
            case EFI_BOOT_SERVICES_DATA: type_str = "EFI BSD"; break;
            case EFI_RUNTIME_SERVICES_CODE: type_str = "EFI RTC"; break;
            case EFI_RUNTIME_SERVICES_DATA: type_str = "EFI RTD"; break;
            case EFI_ACPI_RECLAIM_MEMORY: type_str = "ACPI Recl"; break;
            case EFI_ACPI_MEMORY_NVS: type_str = "ACPI NVS"; break;
            case EFI_MEMORY_MAPPED_IO: type_str = "MMIO"; break;
            case EFI_LOADER_CODE: type_str = "Loader Code"; break;
            case EFI_LOADER_DATA: type_str = "Loader Data"; break;
            default: type_str = "Other"; break;
        }
        out.print(klog::level::INFO, "  [%llu]  base=0x%llx  size=%llu  %s\n",
                  (unsigned long long)i, (unsigned long long)s.start,
                  (unsigned long long)s.size, type_str);
    }
    return KURD_t{};
}

// ── vminfo ─────────────────────────────────────────────────────
// 遍历【内核 VM 区间红黑树】（kspace_vm_table）中序打印实时映射。
// 为什么分轮次而不是一次遍历到底：树节点是堆内存，且 IF=0 的按需映射路径也会
// insert/remove 同一棵树——不能在扛锁/关中断下边遍历边 out.print（切片每条记录都
// operator new，持 IF=0 进堆 = 找死）。故每轮在 snapshot_after 的小临界区内把一批
// kernel_vm_desc 拷到栈上副本，出临界区后再灌进输出切片（复制到副本 → 入链表）。
KURD_t cmd_vminfo(const line_t* line, exec_log_slice& out) {
    (void)line;
    if (kspace_vm_table == nullptr) {
        out.print(klog::level::ERROR, "[vminfo] kspace_vm_table not ready\n");
        return KURD_t{};
    }

    constexpr uint32_t BATCH = 32;               // 每轮临界区拷多少条（短小临界区）
    kernel_vm_desc batch[BATCH];

    out.print(klog::level::INFO,
              "=== Kernel VM Intervals (kspace_vm_table, in-order) ===\n");

    uint64_t total  = 0;
    vaddr_t  cursor = 0;                          // 上批最后一条的 start（严格 > 断点）
    bool     first  = true;
    while (true) {
        const uint32_t n = kspace_vm_table->snapshot_after(cursor, first, batch, BATCH);
        if (n == 0) break;                        // 已到末尾
        for (uint32_t i = 0; i < n; ++i) {
            const kernel_vm_desc& d = batch[i];
            const vaddr_t  d_start = d.core_map.vbase();
            const uint64_t d_bytes = d.core_map.byte_cnt();
            out.print(klog::level::INFO,
                      "  [%llu]  0x%llx-0x%llx  size=%llu  phys=0x%llx  name=%s  "
                      "palloc=%u  full=%u  acc=%c%c%c%c%c  cache=%u\n",
                      (unsigned long long)(total + i),
                      (unsigned long long)d_start,
                      (unsigned long long)(d_start + d_bytes),
                      (unsigned long long)d_bytes,
                      (unsigned long long)d.core_map.pbase(),
                      d.interval_name ? d.interval_name : "-",
                      (unsigned)d.is_pinterval_alloced,
                      (unsigned)d.committed_full,
                      d.core_map.access.is_kernel ? 'K' : 'U',
                      d.core_map.access.is_readable ? 'R' : '-',
                      d.core_map.access.is_writeable ? 'W' : '-',
                      d.core_map.access.is_executable ? 'X' : '-',
                      d.core_map.access.is_global ? 'G' : '-',
                      (unsigned)d.core_map.access.cache_strategy);
        }
        total += n;
        cursor = batch[n - 1].core_map.vbase();   // 下一轮从此 start 之后继续
        first  = false;
        if (n < BATCH) break;                     // 本批未装满 → 树已枚举完
    }

    out.print(klog::level::INFO, "--- total %llu intervals ---\n",
              (unsigned long long)total);
    return KURD_t{};
}

// ── meminfo ───────────────────────────────────────────────────
//
// 观测 offline 效果的三本账：FPA（物理页）、heap（kpoolmemmgr）、MMU（内核
// 虚拟区间 + 页表页）。
//
// 关键口径（不在输出里展开，写在这里给维护者）：
//   · 先采样、后打印：exec_log_slice::print 每条都会 operator new，边打边采
//     等于把观测工具自己的噪音算进结果；
//   · FPA free 是无锁扫描（get_free_bytes 头注已声明“只在静默时有意义”），
//     多核运行中是近似值 → 输出加 '~'；
//   · 堆 used/total 同样是无锁快照；
//   · 页表页计数只覆盖 kernel.elf 侧 pgtable_page_alloc 之后分配（init.elf 建
//     的早期页表不在内）。

struct mem_sample_t {
    uint64_t    fpa_total;
    uint64_t    fpa_free;
    fpa_stats   fpa;
    kpool_usage_t heap;
    uint64_t    kernel_occupied;
    uint64_t    vm_count;
    uint64_t    vm_bytes;
    uint64_t    vm_phys_bytes;
    uint64_t    pgtable_pages;
};

void sample_memory(mem_sample_t* s)
{
    s->fpa_total = FreePagesAllocator::get_total_budget_bytes();
    s->fpa_free  = FreePagesAllocator::get_free_bytes();
    s->fpa       = FreePagesAllocator::get_fpa_stats_all();
    s->heap      = kpoolmemmgr_t::get_usage();
    s->kernel_occupied = gKernelSpace ? gKernelSpace->get_occupyied_size() : 0;
    s->pgtable_pages   = pgtable_page_live_count();

    s->vm_count = 0;
    s->vm_bytes = 0;
    s->vm_phys_bytes = 0;

    if (kspace_vm_table == nullptr)
        return;

    constexpr uint32_t BATCH = 32;
    kernel_vm_desc batch[BATCH];
    vaddr_t cursor = 0;
    bool    first  = true;
    for (;;) {
        const uint32_t n = kspace_vm_table->snapshot_after(cursor, first, batch, BATCH);
        if (n == 0) break;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t bytes = batch[i].core_map.byte_cnt();
            s->vm_bytes += bytes;
            if (batch[i].is_pinterval_alloced)
                s->vm_phys_bytes += bytes;
        }
        s->vm_count += n;
        cursor = batch[n - 1].core_map.vbase();
        first  = false;
    }
}

void print_pct(uint64_t used, uint64_t total, exec_log_slice& out)
{
    if (total == 0) {
        out.print(klog::level::INFO, "  (ratio: n/a)\n");
        return;
    }
    const uint64_t pct_x100 = (used * 10000ull) / total;
    out.print(klog::level::INFO, "  ratio = %llu.%02llu%%\n",
              (unsigned long long)(pct_x100 / 100),
              (unsigned long long)(pct_x100 % 100));
}

KURD_t cmd_meminfo(const line_t* line, exec_log_slice& out)
{
    bool verbose = false;
    for (size_t i = 1; i < line->token_count; ++i) {
        if (tok_eq(line->tokens[i], "-v")) verbose = true;
        else {
            out.print(klog::level::ERROR,
                      "[ERROR] Usage: meminfo [-v]\n");
            return KURD_t{};
        }
    }

    mem_sample_t s{};
    sample_memory(&s);                 // 必须在任何 print 之前

    const uint64_t fpa_used = s.fpa_total > s.fpa_free ? s.fpa_total - s.fpa_free : 0;

    out.print(klog::level::INFO, "=== FPA (FreePagesAllocator) ===\n");
    out.print(klog::level::INFO,
              "  budget = %llu bytes (0x%llx)\n"
              "  free  ~= %llu bytes   used ~= %llu bytes\n",
              (unsigned long long)s.fpa_total, (unsigned long long)s.fpa_total,
              (unsigned long long)s.fpa_free, (unsigned long long)fpa_used);
    print_pct(fpa_used, s.fpa_total, out);
    out.print(klog::level::INFO,
              "  calls: alloc=%llu free=%llu fail=%llu lock_try_fail=%llu "
              "bcb_scan_max=%llu\n",
              (unsigned long long)s.fpa.alloc_count,
              (unsigned long long)s.fpa.free_count,
              (unsigned long long)s.fpa.alloc_fail,
              (unsigned long long)s.fpa.lock_try_fail,
              (unsigned long long)s.fpa.bcb_scan_max);

    if (verbose && FreePagesAllocator::BCBS != nullptr) {
        for (uint64_t i = 0; i < FreePagesAllocator::BCB_count; ++i)
            out.print(klog::level::INFO, "  bcb[%llu] free=%llu bytes\n",
                      (unsigned long long)i,
                      (unsigned long long)FreePagesAllocator::BCBS[i].free_bytes());
    }

    out.print(klog::level::INFO, "=== HEAP (kpoolmemmgr) ===\n");
    out.print(klog::level::INFO,
              "  heaps: online=%u / capacity=%u\n"
              "  used=%llu bytes / total=%llu bytes\n",
              (unsigned)s.heap.heap_online, (unsigned)s.heap.heap_capacity,
              (unsigned long long)s.heap.used_bytes,
              (unsigned long long)s.heap.total_bytes);
    print_pct(s.heap.used_bytes, s.heap.total_bytes, out);
    out.print(klog::level::INFO,
              "  calls: alloc=%llu free=%llu fail=%llu oom=%llu\n",
              (unsigned long long)s.heap.stat_alloc,
              (unsigned long long)s.heap.stat_free,
              (unsigned long long)s.heap.stat_alloc_fail,
              (unsigned long long)s.heap.stat_oom);

    if (verbose) {
        kpool_heap_info_t infos[64];
        const uint32_t n = kpoolmemmgr_t::get_usage_detail(infos,
                            sizeof(infos) / sizeof(infos[0]));
        for (uint32_t i = 0; i < n; ++i) {
            out.print(klog::level::INFO,
                      "  heap[%u] used=%llu / %llu  alloc=%llu free=%llu fail=%llu oom=%llu\n",
                      (unsigned)infos[i].idx,
                      (unsigned long long)infos[i].used_bytes,
                      (unsigned long long)infos[i].total_bytes,
                      (unsigned long long)infos[i].stat_alloc,
                      (unsigned long long)infos[i].stat_free,
                      (unsigned long long)infos[i].stat_alloc_fail,
                      (unsigned long long)infos[i].stat_oom);
        }
        if (n == sizeof(infos) / sizeof(infos[0]))
            out.print(klog::level::INFO, "  (heap detail truncated at 64)\n");
    }

    out.print(klog::level::INFO, "=== MMU (kernel virtual space) ===\n");
    out.print(klog::level::INFO,
              "  gKernelSpace mapped = %llu bytes\n"
              "  vm intervals = %llu, span = %llu bytes, physical-mapped = %llu bytes\n"
              "  page-table pages live = %llu (since kernel.elf) = %llu bytes\n",
              (unsigned long long)s.kernel_occupied,
              (unsigned long long)s.vm_count,
              (unsigned long long)s.vm_bytes,
              (unsigned long long)s.vm_phys_bytes,
              (unsigned long long)s.pgtable_pages,
              (unsigned long long)(s.pgtable_pages * 4096ull));

    return KURD_t{};
}

// ── ummu_inject —— 测试专用：按 VMA 页序号注入补页失败 ────────────
// 用法：ummu_inject <page_index|off>
//   命中时 ummu_fault_default 在取页前走 ummu_fault_kill_current，
//   用于覆盖 user_fault_kill_from_uctx 终止出口（见 ummu/fault.h）。
KURD_t cmd_ummu_inject(const line_t* line, exec_log_slice& out) {
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::ERROR, "Usage: ummu_inject <page_index|off>\n");
        return KURD_t{};
    }
    int32_t idx = -1;
    if (!tok_eq(line->tokens[1], "off")) {
        uint64_t v = 0;
        if (!token_to_uint64(line->tokens[1], &v) || v > 4096) {
            out.print(klog::level::ERROR,
                      "ummu_inject: page_index must be 0..4096 or 'off'\n");
            return KURD_t{};
        }
        idx = (int32_t)v;
    }
    ummu_fault_inject_set(idx);
    out.print(klog::level::NOTICE, "ummu_inject: page_index=%d (%s)\n",
              (int)idx, idx < 0 ? "off" : "armed");
    return KURD_t{};
}

// ── ummu_order_max —— 测试专用：anon 预取 order 上限（#PF A/B 对照）──
// 用法：ummu_order_max [0..18]（无参 = 打印当前值）
//   3 = 偏好 32 KiB（默认）；0 = 退回逐页分配。与 excstat 配合：
//   reset → uexec 探路程序 → 比较 vec14 user 计数。
KURD_t cmd_ummu_order_max(const line_t* line, exec_log_slice& out) {
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::NOTICE, "ummu_order_max: %u (2^order pages/fault)\n",
                  (unsigned)ummu_anon_max_order_get());
        return KURD_t{};
    }
    uint64_t v = 0;
    if (!token_to_uint64(line->tokens[1], &v) || v > 18) {
        out.print(klog::level::ERROR, "ummu_order_max: order must be 0..18\n");
        return KURD_t{};
    }
    ummu_anon_max_order_set((uint8_t)v);
    out.print(klog::level::NOTICE, "ummu_order_max: set to %llu (%llu pages/fault)\n",
              (unsigned long long)v, (unsigned long long)(1ull << v));
    return KURD_t{};
}

// ── tlbstat ──────────────────────────────────────────────────
// 用户态 AddressSpace 定向 TLB shootdown 只读观测（tlbstat [reset]）。
// 稳定 key=value 行，供脚本解析 delta；reset 清零全局 last_* 与每核计数。
KURD_t cmd_tlbstat(const line_t* line, exec_log_slice& out) {
    if (line == nullptr) return KURD_t{};
    if (line->token_count >= 2) {
        if (line->token_count == 2 && tok_eq(line->tokens[1], "reset")) {
            utlb_stats_reset();
            out.print(klog::level::NOTICE, "tlbstat: counters cleared\n");
            return KURD_t{};
        }
        out.print(klog::level::ERROR, "tlbstat: usage: tlbstat [reset]\n");
        return KURD_t{};
    }

    utlb_stats_snapshot_t s{};
    utlb_stats_snapshot(&s);
    out.print(klog::level::INFO,
              "utlb_shootdown_total=%llu\n",
              (unsigned long long)s.shootdown_total);
    out.print(klog::level::INFO,
              "utlb_last_target_mask=0x%llx\n",
              (unsigned long long)s.last_target_mask);
    out.print(klog::level::INFO,
              "utlb_last_range_pages=%llu\n",
              (unsigned long long)s.last_range_pages);
    out.print(klog::level::INFO,
              "utlb_last_epoch=%llu\n",
              (unsigned long long)s.last_epoch);
    for (uint32_t p = 0; p < s.cpu_count; ++p) {
        out.print(klog::level::INFO,
                  "utlb_cpu%u handled=%llu miss=%llu\n",
                  (unsigned)p,
                  (unsigned long long)s.ipi_handled[p],
                  (unsigned long long)s.ipi_miss[p]);
    }
    return KURD_t{};
}

// ════════════════════════════════════════════════════════════════
// kshell_v2 命令表 + 登记函数//   （原先集中在 utils/kshell_commands_regist.cpp 的 g_mem_command_table
//     搬来此处；风险等级/确认取自原表，保持不变。）
// ════════════════════════════════════════════════════════════════

static const kshell_v2_cmd_t g_mem_v2_command_table[] = {
    {"palloc",     "Allocate physical pages [size align_log2]",
        cmd_palloc,      command_risk_level_t::SAFE, false},
    {"pfree",      "Free physical pages <phyaddr> <size>",
        cmd_pfree,       command_risk_level_t::SAFE, false},
    {"valloc",     "Allocate virtual pages [count align_log2]",
        cmd_valloc,      command_risk_level_t::SAFE, false},
    {"vfree",      "Free virtual pages <vaddr> <count>",
        cmd_vfree,       command_risk_level_t::SAFE, false},
    {"pread",      "Read physical memory <phyaddr> <size> [hex/dec/ascii]",
        cmd_pread,       command_risk_level_t::SAFE, false},
    {"pwrite",     "Write physical memory <phyaddr> <value> [size]",
        cmd_pwrite,      command_risk_level_t::SAFE, false},
    {"pmap",       "Map physical→virtual <phyaddr> <vaddr|0> <size> [access]",
        cmd_pmap,        command_risk_level_t::SAFE, false},
    {"punmap",     "Unmap virtual mapping <vaddr> <size>",
        cmd_punmap,      command_risk_level_t::SAFE, false},
    {"dmap",       "Direct physical map <phyaddr> <size>",
        cmd_dmap,        command_risk_level_t::SAFE, false},
    {"stackalloc", "Allocate kernel stack <pages_count>",
        cmd_stackalloc,  command_risk_level_t::SAFE, false},
    {"kvread",      "Read kernel virtual memory <vaddr> <size> [fmt]",
        cmd_kvread,      command_risk_level_t::DANGEROUS, true},
    {"kvwrite",     "Write kernel virtual memory <vaddr> <value> [size]",
        cmd_kvwrite,     command_risk_level_t::DANGEROUS, true},
    {"phymem",      "Print physical memory segment table",
        cmd_phymem,      command_risk_level_t::SAFE, false},
    {"vminfo",      "Print VM interval mapping table",
        cmd_vminfo,      command_risk_level_t::SAFE, false},
    {"meminfo",     "Memory resource snapshot: FPA / heap / MMU [-v for detail]",
        cmd_meminfo,     command_risk_level_t::SAFE, false},
    {"ummu_inject", "Test-only: fail lazy #PF fetch on VMA page <n|off>",
        cmd_ummu_inject, command_risk_level_t::WARNING, false},
    {"ummu_order_max", "Test-only: anon #PF prefetch order cap [0..18]",
        cmd_ummu_order_max, command_risk_level_t::WARNING, false},
    {"tlbstat",    "User AS targeted TLB shootdown stats: tlbstat [reset]",
        cmd_tlbstat,     command_risk_level_t::SAFE, false},
};

static constexpr size_t MEM_V2_CMD_COUNT =
    sizeof(g_mem_v2_command_table) / sizeof(g_mem_v2_command_table[0]);

void register_mem_kshell_v2_commands() {
    kshell_v2::command_register_table(g_mem_v2_command_table, MEM_V2_CMD_COUNT);
}
