/**
 * @file mem_kshell_commands.cpp
 * @brief kshell 内存操作命令实现
 *
 * 包含 palloc/pfree/valloc/vfree/pread/pwrite/pmap/punmap/dmap/stackalloc。
 * 零 libc/libc++ 依赖。
 *
 * @note 错误语言：handler 统一 int（0 成功 / 负 errno 失败），直接透传
 *       内存后端的一手负 errno；命令业务层不做分配释放记忆——内存业务层自洽管理。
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
#include "memory/vm_stat.h"
#include "memory/vm_pressure.h"
#include "memory/main_phyaddr_access_window.h"
#include "arch/x86_64/mem_init.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "ummu/kswapd.h"
#include "ummu/ummu.h"
#include "vfs/inode.h"
#include <cerrno>

// ── 辅助 ────────────────────────────────────────────────────────

static bool tok_eq(const token_t& t, const char* s) {
    size_t n = strlen_in_kernel(s);
    return (t.len == n) && (strcmp_in_kernel(t.str, s, n) == 0);
}

// ── palloc ─────────────────────────────────────────────────────

int cmd_palloc(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: palloc <size_bytes> [align_log2] [type]\n");
        return -EINVAL;
    }

    uint64_t size;
    if (!token_to_uint64(line->tokens[1], &size) || (size & 0xFFF) != 0 || size == 0) {
        out.print(klog::level::ERROR, "[ERROR] size must be >0 and page-aligned (4KB multiple)\n");
        return -EINVAL;
    }

    uint64_t align = 0;
    if (line->token_count >= 3) {
        if (!token_to_uint64(line->tokens[2], &align) || align < 12 || align > 30) {
            out.print(klog::level::ERROR, "[ERROR] align_log2 must be 12-30\n");
            return -EINVAL;
        }
    }

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = (uint8_t)align;

    phyaddr_t pa = 0;
    int rc = FreePagesAllocator::alloc(size, params, page_state_t::kernel_pinned, &pa);
    if (rc < 0 || pa == 0) {
        out.print(klog::level::ERROR, "[ERROR] palloc failed rc=%d\n", rc);
        return rc < 0 ? rc : -ENOMEM;
    }

    out.print(klog::level::INFO, "[palloc] phyaddr=0x%llx  size=%llu\n",
              (unsigned long long)pa, (unsigned long long)size);
    return 0;
}

// ── pfree ─────────────────────────────────────────────────────

int cmd_pfree(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: pfree <phyaddr> <size_bytes>\n");
        return -EINVAL;
    }

    uint64_t pa, size;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or size\n");
        return -EINVAL;
    }

    int rc = FreePagesAllocator::free(pa, size);
    if (rc < 0) {
        out.print(klog::level::ERROR, "[ERROR] pfree failed rc=%d\n", rc);
        return rc;
    }

    out.print(klog::level::INFO, "[pfree] Freed phyaddr=0x%llx size=%llu\n",
              (unsigned long long)pa, (unsigned long long)size);
    return 0;
}

// ── valloc ─────────────────────────────────────────────────────

int cmd_valloc(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: valloc <pages_count> [align_log2] [type]\n");
        return -EINVAL;
    }

    uint64_t pages;
    if (!token_to_uint64(line->tokens[1], &pages) || pages == 0 || pages > 0x100000) {
        out.print(klog::level::ERROR, "[ERROR] pages must be 1-1048576\n");
        return -EINVAL;
    }

    uint64_t align = 0;
    if (line->token_count >= 3) {
        if (!token_to_uint64(line->tokens[2], &align) || align > 30) {
            out.print(klog::level::ERROR, "[ERROR] invalid align_log2\n");
            return -EINVAL;
        }
    }

    static uint64_t s_valloc_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_valloc_", ++s_valloc_seq);
    void* va = nullptr;
    int rc = __wrapped_pgs_valloc(&va, pages, page_state_t::kernel_pinned, (uint8_t)align,
                                  interval_name);
    if (rc < 0 || va == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] valloc failed rc=%d\n", rc);
        return rc < 0 ? rc : -ENOMEM;
    }

    out.print(klog::level::INFO, "[valloc] vaddr=0x%llx  pages=%llu\n",
              (unsigned long long)(uint64_t)va, (unsigned long long)pages);
    return 0;
}

// ── vfree ─────────────────────────────────────────────────────

int cmd_vfree(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: vfree <vaddr> <pages_count>\n");
        return -EINVAL;
    }

    uint64_t va, pages;
    if (!token_to_uint64(line->tokens[1], &va) || !token_to_uint64(line->tokens[2], &pages)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or page count\n");
        return -EINVAL;
    }

    int rc = __wrapped_pgs_vfree((void*)va, pages);
    if (rc < 0) {
        out.print(klog::level::ERROR, "[ERROR] vfree failed rc=%d\n", rc);
        return rc;
    }

    out.print(klog::level::INFO, "[vfree] Freed vaddr=0x%llx pages=%llu\n",
              (unsigned long long)va, (unsigned long long)pages);
    return 0;
}

// ── pread ─────────────────────────────────────────────────────

int cmd_pread(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: pread <phyaddr> <size_bytes> [hex/dec/ascii]\n");
        return -EINVAL;
    }

    uint64_t pa, size;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or size\n");
        return -EINVAL;
    }
    if (size != 1 && size != 2 && size != 4 && size != 8) {
        out.print(klog::level::ERROR, "[ERROR] size must be 1/2/4/8 bytes\n");
        return -EINVAL;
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
    static uint64_t s_pread_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_pread_", ++s_pread_seq);
    vaddr_t mapped = 0;
    int map_rc = Kspace_pinterval_alloc_and_map(iv, &mapped, interval_name);
    if (map_rc < 0 || mapped == 0) {
        out.print(klog::level::ERROR, "[ERROR] Failed to map physical address rc=%d\n", map_rc);
        return map_rc < 0 ? map_rc : -ENOMEM;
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
    int unmap_rc = Kspace_phyaddr_direct_unmap(unmap_iv);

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

    if (unmap_rc < 0) return unmap_rc;
    return 0;
}

// ── pwrite ────────────────────────────────────────────────────

int cmd_pwrite(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: pwrite <phyaddr> <value> [size]\n");
        return -EINVAL;
    }

    uint64_t pa, value;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &value)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or value\n");
        return -EINVAL;
    }

    uint64_t size = 4;
    if (line->token_count >= 4) {
        uint64_t sz;
        if (token_to_uint64(line->tokens[3], &sz)) {
            if (sz != 1 && sz != 2 && sz != 4 && sz != 8) {
                out.print(klog::level::ERROR, "[ERROR] size must be 1/2/4/8\n");
                return -EINVAL;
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
    static uint64_t s_pwrite_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_pwrite_", ++s_pwrite_seq);
    vaddr_t mapped = 0;
    int map_rc = Kspace_pinterval_alloc_and_map(iv, &mapped, interval_name);
    if (map_rc < 0 || mapped == 0) {
        out.print(klog::level::ERROR, "[ERROR] Failed to map physical address rc=%d\n", map_rc);
        return map_rc < 0 ? map_rc : -ENOMEM;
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
    int unmap_rc = Kspace_phyaddr_direct_unmap(um);

    out.print(klog::level::INFO, "[pwrite] Wrote 0x%llx to phyaddr=0x%llx (size=%llu)\n",
              (unsigned long long)value, (unsigned long long)pa, (unsigned long long)size);

    if (unmap_rc < 0) return unmap_rc;
    return 0;
}

// ── pmap ──────────────────────────────────────────────────────

int cmd_pmap(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 4) {   // cmd + phyaddr + vaddr + size（之前误写 <3 → 会越界读 tokens[3]）
        out.print(klog::level::ERROR, "[ERROR] Usage: pmap <phyaddr> <vaddr|0> <size_bytes> [access]\n");
        return -EINVAL;
    }

    uint64_t pa, va, size;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &va) ||
        !token_to_uint64(line->tokens[3], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid parameters\n");
        return -EINVAL;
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
    int rc = Kspace_phyaddr_direct_map(iv, interval_name);
    if (rc < 0) {
        out.print(klog::level::ERROR, "[ERROR] pmap failed rc=%d\n", rc);
        return rc;
    }

    out.print(klog::level::INFO, "[pmap] phyaddr=0x%llx → vaddr=0x%llx size=%llu\n",
              (unsigned long long)pa, (unsigned long long)va, (unsigned long long)size);
    return 0;
}

// ── punmap ────────────────────────────────────────────────────

int cmd_punmap(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: punmap <vaddr> <size_bytes>\n");
        return -EINVAL;
    }

    uint64_t va, size;
    if (!token_to_uint64(line->tokens[1], &va) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid parameters\n");
        return -EINVAL;
    }

    pgaccess rd_acc = {1,0,1,0,1,WB};
    vm_interval iv = {
        .vpn = va >> 12,
        .ppn = 0,
        .npages = size >> 12,
        .access = rd_acc
    };
    int rc = Kspace_phyaddr_direct_unmap(iv);
    if (rc < 0) {
        out.print(klog::level::ERROR, "[ERROR] punmap failed rc=%d\n", rc);
        return rc;
    }

    out.print(klog::level::WARNING, "[punmap] Unmapped vaddr=0x%llx size=%llu [WARNING] Accessing this address will page fault\n",
              (unsigned long long)va, (unsigned long long)size);
    return 0;
}

// ── dmap ──────────────────────────────────────────────────────

int cmd_dmap(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: dmap <phyaddr> <size_bytes>\n");
        return -EINVAL;
    }

    uint64_t pa, size;
    if (!token_to_uint64(line->tokens[1], &pa) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid parameters\n");
        return -EINVAL;
    }

    pgaccess rw_acc = {1,1,1,0,1,WB};
    vm_interval iv = {
        .vpn = 0,
        .ppn = pa >> 12,
        .npages = size >> 12,
        .access = rw_acc
    };
    static uint64_t s_dmap_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_dmap_", ++s_dmap_seq);
    vaddr_t mapped = 0;
    int rc = Kspace_pinterval_alloc_and_map(iv, &mapped, interval_name);
    if (rc < 0 || mapped == 0) {
        out.print(klog::level::ERROR, "[ERROR] dmap failed rc=%d\n", rc);
        return rc < 0 ? rc : -ENOMEM;
    }

    out.print(klog::level::INFO, "[dmap] phyaddr=0x%llx → vaddr=0x%llx size=%llu\n",
              (unsigned long long)pa, (unsigned long long)mapped, (unsigned long long)size);
    return 0;
}

// ── stackalloc ────────────────────────────────────────────────

int cmd_stackalloc(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: stackalloc <pages_count>\n");
        return -EINVAL;
    }

    uint64_t pages;
    if (!token_to_uint64(line->tokens[1], &pages) || pages == 0 || pages > 256) {
        out.print(klog::level::ERROR, "[ERROR] pages must be 1-256\n");
        return -EINVAL;
    }

    // 布局（低→高）：
    //   [bottom-4096, bottom)  guard（未映射）
    //   [bottom, top)          可用栈页；top = bottom + pages*4096
    //   top - 64               新线程初始 rsp（kthread_init 同式）
    // stack_alloc 返回 bottom（低地址），不是栈顶——此处曾把方向写反。
    static uint64_t s_stackalloc_seq = 0;
    char interval_name[64];
    interval_name_with_id(interval_name, sizeof(interval_name),
                          "kshell_stackalloc_", ++s_stackalloc_seq);
    vaddr_t stack_bottom = 0;
    int rc = stack_alloc(&stack_bottom, pages, interval_name);
    if (rc < 0 || stack_bottom == 0) {
        out.print(klog::level::ERROR, "[ERROR] stack_alloc failed rc=%d\n", rc);
        return rc < 0 ? rc : -ENOMEM;
    }

    vaddr_t stack_top = stack_bottom + (pages * 4096);
    vaddr_t guard_page = stack_bottom - 4096;

    out.print(klog::level::INFO, "[stackalloc] top=0x%llx  bottom=0x%llx  guard_page=0x%llx\n",
              (unsigned long long)stack_top, (unsigned long long)stack_bottom,
              (unsigned long long)guard_page);
    return 0;
}

// ── kvread ─────────────────────────────────────────────────────

int cmd_kvread(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: kvread <vaddr> <size> [hex/dec/ascii]\n");
        return -EINVAL;
    }

    uint64_t va, size;
    if (!token_to_uint64(line->tokens[1], &va) || !token_to_uint64(line->tokens[2], &size)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or size\n");
        return -EINVAL;
    }
    if (size != 1 && size != 2 && size != 4 && size != 8) {
        out.print(klog::level::ERROR, "[ERROR] size must be 1/2/4/8 bytes\n");
        return -EINVAL;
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
    return 0;
}

// ── kvwrite ────────────────────────────────────────────────────

int cmd_kvwrite(const line_t* line, exec_log_slice& out) {
    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: kvwrite <vaddr> <value> [size]\n");
        return -EINVAL;
    }

    uint64_t va, value;
    if (!token_to_uint64(line->tokens[1], &va) || !token_to_uint64(line->tokens[2], &value)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or value\n");
        return -EINVAL;
    }

    uint64_t size = 4;
    if (line->token_count >= 4) {
        uint64_t sz;
        if (token_to_uint64(line->tokens[3], &sz)) {
            if (sz != 1 && sz != 2 && sz != 4 && sz != 8) {
                out.print(klog::level::ERROR, "[ERROR] size must be 1/2/4/8\n");
                return -EINVAL;
            }
            size = sz;
        }
    }

    uint8_t* dst = (uint8_t*)(uint64_t)va;
    for (uint64_t i = 0; i < size; i++) dst[i] = (uint8_t)((value >> (i*8)) & 0xFF);

    out.print(klog::level::INFO, "[kvwrite] Wrote 0x%llx to vaddr=0x%llx (size=%llu)\n",
              (unsigned long long)value, (unsigned long long)va, (unsigned long long)size);
    return 0;
}

// ── phymem ─────────────────────────────────────────────────────

int cmd_phymem(const line_t* line, exec_log_slice& out) {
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
    return 0;
}

// ── vminfo ─────────────────────────────────────────────────────
// 遍历【内核 VM 区间红黑树】（kspace_vm_table）中序打印实时映射。
// 为什么分轮次而不是一次遍历到底：树节点是堆内存，且 IF=0 的按需映射路径也会
// insert/remove 同一棵树——不能在扛锁/关中断下边遍历边 out.print（切片每条记录都
// operator new，持 IF=0 进堆 = 找死）。故每轮在 snapshot_after 的小临界区内把一批
// kernel_vm_desc 拷到栈上副本，出临界区后再灌进输出切片（复制到副本 → 入链表）。
int cmd_vminfo(const line_t* line, exec_log_slice& out) {
    (void)line;
    if (kspace_vm_table == nullptr) {
        out.print(klog::level::ERROR, "[vminfo] kspace_vm_table not ready\n");
        return -EINVAL;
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
    return 0;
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
    vm_stat_snapshot vm;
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
    vm_stat_snapshot_read(&s->vm);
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

int cmd_meminfo(const line_t* line, exec_log_slice& out)
{
    bool verbose = false;
    for (size_t i = 1; i < line->token_count; ++i) {
        if (tok_eq(line->tokens[i], "-v")) verbose = true;
        else {
            out.print(klog::level::ERROR,
                      "[ERROR] Usage: meminfo [-v]\n");
            return -EINVAL;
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

    /* R5：VM 段（稳定 key=value，单位 4K 页；与水位/vmstat/swapcheck 同源） */
    out.print(klog::level::INFO, "=== VM ===\n");
    out.print(klog::level::INFO,
              "MemTotal_pages=%llu\n"
              "MemFree_pages=%llu\n"
              "SwapTotal_pages=%llu\n"
              "SwapFree_pages=%llu\n"
              "SwapCached_pages=%llu\n"
              "Cached_pages=%llu\n"
              "Dirty_pages=%llu\n"
              "Writeback_pages=%llu\n",
              (unsigned long long)s.vm.mem_total_pages,
              (unsigned long long)s.vm.mem_free_pages,
              (unsigned long long)s.vm.swap_total_pages,
              (unsigned long long)s.vm.swap_free_pages,
              (unsigned long long)s.vm.swap_cached_pages,
              (unsigned long long)s.vm.cached_pages,
              (unsigned long long)s.vm.dirty_pages,
              (unsigned long long)s.vm.writeback_pages);

    return 0;
}

// ── vmstat ────────────────────────────────────────────────────
// 只读全局累计事件（R5）：稳定 key=<4K pages> 行。数据源唯一：
// vm_stat_snapshot_read；不扫树、不分配（先采样后打印）。
int cmd_vmstat(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 1) {
        out.print(klog::level::ERROR, "[ERROR] Usage: vmstat\n");
        return -EINVAL;
    }
    vm_stat_snapshot s{};
    vm_stat_snapshot_read(&s);
    out.print(klog::level::INFO,
              "pswpin=%llu\n"
              "pswpout=%llu\n"
              "kswapd_steal=%llu\n",
              (unsigned long long)s.pswpin_pages,
              (unsigned long long)s.pswpout_pages,
              (unsigned long long)s.kswapd_steal_pages);
    return 0;
}

// ── ummu ──────────────────────────────────────────────────────
// 0.2.3 阶段 9C：只读 UMMU 诊断（SAFE）。
//   ummu stat           聚合各 klass 的 host/chunk 计数 + INODE 异常明细
//   ummu inode [<ino>]  只列 INODE 明细（含 swapped 或 nlink==0；给 ino 时
//                       精确过滤该 inode，不论是否满足异常条件）
// 纪律：经 ummu_tree_registry_scan 短快照并持 host 引用（锁序沿用
// g_tree_registry[b].lock > host.lock），先拷贝到栈上、锁外/put 后打印；
// 不持任何锁打印、不分配（除 kshell 切片自身）、不睡眠、不改状态。
struct ummu_klass_agg_t {
    uint64_t hosts = 0;
    ummu_chunk_diag chunks{};
};

struct ummu_inode_diag_t {
    uint64_t ino = 0;
    uint32_t mode = 0;
    uint32_t nlink = 0;
    uint64_t i_count = 0;
    uint32_t i_flags = 0;
    uint64_t i_size = 0;
    uint64_t host_ref = 0;
    uint32_t dying = 0;
    uint64_t private_files = 0;
    ummu_chunk_diag chunks{};
};

static bool ummu_snapshot_inode(content_host_t* h, ummu_inode_diag_t* d)
{
    if (h == nullptr || d == nullptr || h->klass != CONTENT_INODE) return false;
    inode_t* ino = reinterpret_cast<inode_t*>(h);
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        d->ino = ino->i_ino;
        d->mode = ino->i_mode;
        d->nlink = ino->i_nlink;
        d->i_flags = ino->i_flags;
        d->i_size = ino->i_size;
        d->private_files = ino->i_private_files.size();
    }
    d->i_count = __atomic_load_n(&ino->i_count, __ATOMIC_ACQUIRE);
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        d->host_ref = host_refcount_load(&ino->host);
        d->dying = ino->host.dying;
        ummu_host_chunk_diag_locked(&ino->host, &d->chunks);
    }
    return true;
}

static void ummu_print_inode(exec_log_slice& out, const ummu_inode_diag_t& d)
{
    out.print(klog::level::INFO,
              "ummu inode ino=%llu mode=0%o nlink=%u i_count=%llu i_size=%llu "
              "host.refcount=%llu dying=%u private_files=%llu "
              "resident=%llu swapped=%llu busy=%llu faulting=%llu borrowed=%llu "
              "pin=%llu borrow=%llu map=%llu on_dma=%llu\n",
              (unsigned long long)d.ino, (unsigned)d.mode,
              (unsigned)d.nlink, (unsigned long long)d.i_count,
              (unsigned long long)d.i_size,
              (unsigned long long)d.host_ref, (unsigned)d.dying,
              (unsigned long long)d.private_files,
              (unsigned long long)d.chunks.resident,
              (unsigned long long)d.chunks.swapped,
              (unsigned long long)d.chunks.busy,
              (unsigned long long)d.chunks.faulting,
              (unsigned long long)d.chunks.borrowed,
              (unsigned long long)d.chunks.pin_sum,
              (unsigned long long)d.chunks.borrow_sum,
              (unsigned long long)d.chunks.map_sum,
              (unsigned long long)d.chunks.on_dma);
}

/* ── ummu peek（只读失败现场取证）───────────────────────────────
 * `ummu peek <tid> <va> [word]`：解析 tid → 用户进程（leader/pid）→ AS/VM，
 * 只读快照该 VA 的四级原始页表项、命中物理帧的 8 个 u64 / 指定 word / 整页
 * FNV，以及（若可得）对应 interval/binding/chunk 元数据。
 *
 * 只读/扰动口径：
 *   · 页表 walk 走 AddressSpace::peek_low_half_va（AS 读锁内快照原始项，
 *     不改 PTE/TLB、不拍 shootdown、不分配）；
 *   · 每一级页表读取与物理帧读取都经 phymem_segments 的 RAM 段判定
 *     （mem_type_is_dumpable_ram），越界/MMIO/洞不解引用；
 *   · 物理帧读取走内核 [0, dram_top) 主窗口直映射（PHYACC_VA），不做临时映射、
 *     不动内核 VM 表/页表、不分配；
 *   · UMMU 元数据在 vm.lock(read) → host.lock 既有锁序内只拷贝字段；
 *     不取新锁、不调用 FPA/AS/回收路径、不分配；
 *   · 打印全部在锁外完成；不修改目标进程任何状态。
 *   · 仅对存活 / 已 park / hold 中 tid 调用（依赖 kshell 串行收尸，复用
 *     wait/kill 前提；不保证与并发 reap 竞争安全）。
 */
struct ummu_peek_meta_t {
    /* 仅应查询存活 / 已 park / hold 中的 tid：依赖 kshell 串行收尸前提，
     * 不保证与并发 reap 竞争安全（与 wait/kill 相同边界）。 */
    uint8_t have_iv = 0;
    uint8_t have_binding = 0;
    uint8_t have_chunk = 0;
    uint64_t iv_vbase = 0;
    uint64_t iv_vend = 0;
    pgaccess iv_prot{};
    uint64_t b_vbase = 0;
    uint64_t b_bytes = 0;
    uint64_t b_host_off = 0;
    pgaccess b_prot{};
    uint8_t host_klass = 0;
    uint64_t host_off = 0;
    uint64_t chunk_off = 0;
    uint8_t order = 0;
    uint8_t state = 0;
    uint16_t flags = 0;
    uint32_t map_count = 0;
    uint32_t pin_count = 0;
    uint32_t borrow_count = 0;
    uint64_t real_address = 0;
};

static void ummu_peek_snapshot_meta(process_vm_table* vm, uint64_t va,
                                    ummu_peek_meta_t* m)
{
    if (vm == nullptr || m == nullptr) return;
    *m = ummu_peek_meta_t{};
    const uint64_t va_page = va & ~0xFFFull;

    spinrwlock_interrupt_about_read_guard vmg(vm->lock);
    ummu_interval_t* iv = vm->find_by_vaddr(va);
    if (iv == nullptr) return;

    m->have_iv = 1;
    m->iv_vbase = iv->vbase;
    m->iv_vend = iv->vend;
    m->iv_prot = iv->prot;

    binding_t* b = iv->find_binding(va);
    if (b == nullptr || b->host == nullptr) return;
    m->have_binding = 1;
    m->b_vbase = b->vbase;
    m->b_bytes = b->bytes;
    m->b_host_off = b->host_off;
    m->b_prot = b->prot;

    content_host_t* host = b->host;
    m->host_klass = static_cast<uint8_t>(host->klass);
    m->host_off = b->host_off + (va_page - b->vbase);

    {
        spinlock_interrupt_about_guard hg(host->lock);
        uint64_t chunk_off = 0;
        chunk* c = content_host_tree(host)->pages.find_with_key(m->host_off,
                                                                &chunk_off);
        if (c == nullptr) return;
        m->have_chunk = 1;
        m->chunk_off = chunk_off;
        m->order = c->order();
        m->state = static_cast<uint8_t>(c->state());
        m->flags = c->flags();
        m->map_count = c->map_count;
        m->pin_count = c->pin_count;
        m->borrow_count = c->borrow_count;
        m->real_address = c->real_address;
    }
}

static int cmd_ummu_peek(const line_t* line, exec_log_slice& out)
{
    uint64_t tid = 0;
    uint64_t va = 0;
    uint64_t word = 0;
    if (line == nullptr ||
        (line->token_count != 4 && line->token_count != 5) ||
        !token_to_uint64(line->tokens[2], &tid) ||
        !token_to_uint64(line->tokens[3], &va) ||
        (line->token_count == 5 && !token_to_uint64(line->tokens[4], &word))) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: ummu peek <tid> <va> [word]\n");
        return -EINVAL;
    }
    if (word >= 512) {
        out.print(klog::level::ERROR,
                  "[ERROR] ummu peek: word=%llu out of 4K page (0..511)\n",
                  (unsigned long long)word);
        return -EINVAL;
    }

    int find_rc = 0;
    task* t = task_pool::get_by_tid(tid, find_rc);
    if (t == nullptr) {
        out.print(klog::level::ERROR,
                  "[ERROR] ummu peek: tid=%llu not found rc=%d\n",
                  (unsigned long long)tid, find_rc);
        return find_rc < 0 ? find_rc : -ESRCH;
    }
    process* p = (t->uctx != nullptr) ? t->uctx->proc : nullptr;
    if (p == nullptr || p->as == nullptr || p->vm == nullptr) {
        out.print(klog::level::ERROR,
                  "[ERROR] ummu peek: tid=%llu is not a user process\n",
                  (unsigned long long)tid);
        return -EINVAL;
    }
    if (va >= USER_VA_ARENA_TOP) {
        out.print(klog::level::ERROR,
                  "[ERROR] ummu peek: va=0x%llx outside user low half\n",
                  (unsigned long long)va);
        return -EINVAL;
    }

    const uint64_t leader_tid = p->pid;
    AddressSpace* as = p->as;
    process_vm_table* vm = p->vm;
    const uint64_t page_va = va & ~0xFFFull;
    const uint64_t page_off = va & 0xFFFull;

    vm_peek_result_t walk{};
    const int wrc = as->peek_low_half_va(va, &walk);
    if (wrc < 0) {
        out.print(klog::level::ERROR,
                  "[ERROR] ummu peek: page-table walk failed rc=%d\n", wrc);
        return wrc;
    }

    ummu_peek_meta_t meta{};
    ummu_peek_snapshot_meta(vm, va, &meta);

    /* 若命中 present 叶子，经主窗口直映射只读整页 4K：
     *   · 取 w0..w7 与指定 word（默认 0）；
     *   · 计算整页 FNV-1a（u64 混合）供与 swap_islands 期望页对拍；
     *   · RAM 段表 + 主窗口边界双检查，越界/MMIO/洞一律不解引用。 */
    const uint64_t frame_pa = walk.paddr & ~0xFFFull;
    uint64_t frame_words[8] = {};
    uint64_t word_val = 0;
    uint64_t frame_fnv = 1469598103934665603ull;
    bool frame_ok = false;
    if (walk.present) {
        const uint64_t wlo = Kspace_phyaddr_access_window.pbase();
        const uint64_t wbytes = Kspace_phyaddr_access_window.byte_cnt();
        if (main_window_vbase != 0 && wbytes >= 4096 &&
            frame_pa >= wlo && frame_pa <= wlo + wbytes - 4096 &&
            phys_range_is_dumpable_ram(frame_pa, 4096)) {
            const volatile uint64_t* ptr =
                reinterpret_cast<const volatile uint64_t*>(
                    main_window_vbase + frame_pa);
            for (uint32_t i = 0; i < 512; ++i) {
                const uint64_t v = ptr[i];
                if (i < 8) frame_words[i] = v;
                if ((uint64_t)i == word) word_val = v;
                frame_fnv = (frame_fnv ^ v) * 1099511628211ull;
            }
            frame_ok = true;
        }
    }

    out.print(klog::level::INFO,
              "ummu peek tid=%llu leader=%llu pid=%llu as=0x%llx "
              "root=0x%llx va=0x%llx page_va=0x%llx offset=0x%llx\n",
              (unsigned long long)tid,
              (unsigned long long)leader_tid,
              (unsigned long long)p->pid,
              (unsigned long long)(uint64_t)as,
              (unsigned long long)as->get_root_table_phybase(),
              (unsigned long long)va,
              (unsigned long long)page_va,
              (unsigned long long)page_off);

    out.print(klog::level::INFO,
              "ummu peek tid=%llu pml4e=0x%016llx pdpte=0x%016llx "
              "pde=0x%016llx pte=0x%016llx\n",
              (unsigned long long)tid,
              (unsigned long long)walk.pml4e,
              (unsigned long long)walk.pdpte,
              (unsigned long long)walk.pde,
              (unsigned long long)walk.pte);

    uint64_t leaf_raw = 0;
    if (walk.present) {
        if (walk.page_size_log2 == 12) leaf_raw = walk.pte;
        else if (walk.page_size_log2 == 21) leaf_raw = walk.pde;
        else if (walk.page_size_log2 == 30) leaf_raw = walk.pdpte;
    }
    out.print(klog::level::INFO,
              "ummu peek tid=%llu present=%u large=%u page_size=%llu "
              "bad_table=%u levels=%u%u%u%u user=%u rw=%u nx=%u pwt=%u pcd=%u "
              "accessed=%u dirty=%u global=%u\n",
              (unsigned long long)tid,
              (unsigned)walk.present,
              (unsigned)walk.large,
              (unsigned long long)(walk.page_size_log2 == 0
                                       ? 0ull
                                       : (1ull << walk.page_size_log2)),
              (unsigned)walk.bad_table,
              (unsigned)walk.have_pml4e,
              (unsigned)walk.have_pdpte,
              (unsigned)walk.have_pde,
              (unsigned)walk.have_pte,
              (unsigned)((leaf_raw & PageTableEntry::US_MASK) != 0),
              (unsigned)((leaf_raw & PageTableEntry::RW_MASK) != 0),
              (unsigned)((leaf_raw & PageTableEntry::XD_MASK) != 0),
              (unsigned)((leaf_raw & PageTableEntry::PWT_MASK) != 0),
              (unsigned)((leaf_raw & PageTableEntry::PCD_MASK) != 0),
              (unsigned)((leaf_raw & PageTableEntry::A_MASK) != 0),
              (unsigned)((leaf_raw & PDE::D_MASK) != 0),
              (unsigned)((leaf_raw & PDE::G_MASK) != 0));

    if (walk.present) {
        out.print(klog::level::INFO,
                  "ummu peek tid=%llu pfn=0x%llx pa=0x%llx frame_pa=0x%llx "
                  "offset=0x%llx word=%llu\n",
                  (unsigned long long)tid,
                  (unsigned long long)(walk.paddr >> 12),
                  (unsigned long long)walk.paddr,
                  (unsigned long long)frame_pa,
                  (unsigned long long)page_off,
                  (unsigned long long)word);
        if (frame_ok) {
            out.print(klog::level::INFO,
                      "ummu peek tid=%llu frame=w0:0x%016llx w1:0x%016llx "
                      "w2:0x%016llx w3:0x%016llx w4:0x%016llx "
                      "w5:0x%016llx w6:0x%016llx w7:0x%016llx\n",
                      (unsigned long long)tid,
                      (unsigned long long)frame_words[0],
                      (unsigned long long)frame_words[1],
                      (unsigned long long)frame_words[2],
                      (unsigned long long)frame_words[3],
                      (unsigned long long)frame_words[4],
                      (unsigned long long)frame_words[5],
                      (unsigned long long)frame_words[6],
                      (unsigned long long)frame_words[7]);
            out.print(klog::level::INFO,
                      "ummu peek tid=%llu word=%llu word_val=0x%016llx "
                      "fnv=0x%016llx\n",
                      (unsigned long long)tid,
                      (unsigned long long)word,
                      (unsigned long long)word_val,
                      (unsigned long long)frame_fnv);
        } else {
            out.print(klog::level::WARNING,
                      "ummu peek tid=%llu frame_pa=0x%llx frame_read=unavailable\n",
                      (unsigned long long)tid,
                      (unsigned long long)frame_pa);
        }
    }

    if (!meta.have_iv) {
        out.print(klog::level::INFO,
                  "ummu peek tid=%llu map=none\n",
                  (unsigned long long)tid);
    } else if (!meta.have_binding) {
        out.print(klog::level::INFO,
                  "ummu peek tid=%llu iv=0x%llx-0x%llx iv_prot=%u%u%u%u "
                  "map_binding=none\n",
                  (unsigned long long)tid,
                  (unsigned long long)meta.iv_vbase,
                  (unsigned long long)meta.iv_vend,
                  (unsigned)meta.iv_prot.is_readable,
                  (unsigned)meta.iv_prot.is_writeable,
                  (unsigned)meta.iv_prot.is_executable,
                  (unsigned)meta.iv_prot.is_kernel);
    } else if (!meta.have_chunk) {
        out.print(klog::level::INFO,
                  "ummu peek tid=%llu iv=0x%llx-0x%llx b=0x%llx-0x%llx "
                  "b_host_off=0x%llx host_klass=%u host_off=0x%llx chunk=none\n",
                  (unsigned long long)tid,
                  (unsigned long long)meta.iv_vbase,
                  (unsigned long long)meta.iv_vend,
                  (unsigned long long)meta.b_vbase,
                  (unsigned long long)(meta.b_vbase + meta.b_bytes),
                  (unsigned long long)meta.b_host_off,
                  (unsigned)meta.host_klass,
                  (unsigned long long)meta.host_off);
    } else {
        uint8_t swap_area = 0xFFu;
        uint64_t swap_slot = 0;
        if (meta.state == (uint8_t)ummu::chunk_state::swapped) {
            swap_area = static_cast<uint8_t>((meta.real_address >> 56) & 0xFFu);
            swap_slot = meta.real_address & ((1ull << 56) - 1ull);
        }
        out.print(klog::level::INFO,
                  "ummu peek tid=%llu iv=0x%llx-0x%llx b=0x%llx-0x%llx "
                  "b_host_off=0x%llx host_klass=%u host_off=0x%llx "
                  "chunk_off=0x%llx order=%u state=%u flags=0x%x "
                  "map_count=%u pin_count=%u borrow_count=%u "
                  "real_address=0x%llx swap_area=%u swap_slot=%llu\n",
                  (unsigned long long)tid,
                  (unsigned long long)meta.iv_vbase,
                  (unsigned long long)meta.iv_vend,
                  (unsigned long long)meta.b_vbase,
                  (unsigned long long)(meta.b_vbase + meta.b_bytes),
                  (unsigned long long)meta.b_host_off,
                  (unsigned)meta.host_klass,
                  (unsigned long long)meta.host_off,
                  (unsigned long long)meta.chunk_off,
                  (unsigned)meta.order,
                  (unsigned)meta.state,
                  (unsigned)meta.flags,
                  (unsigned)meta.map_count,
                  (unsigned)meta.pin_count,
                  (unsigned)meta.borrow_count,
                  (unsigned long long)meta.real_address,
                  (unsigned)swap_area,
                  (unsigned long long)swap_slot);
    }
    return 0;
}

/* stat/inode 查询体独立成函数：其 ~6.7 KiB 栈帧只在 stat/inode 路径付出，
 * 不让只读 peek 路径（cmd_ummu_peek 仅 ~0.5 KiB 帧）连带承担。 */
static int cmd_ummu_query(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: ummu stat | ummu inode [<ino>] | "
                  "ummu peek <tid> <va> [word]\n");
        return -EINVAL;
    }
    bool stat_mode = false;
    bool filter_ino = false;
    uint64_t want_ino = 0;
    if (tok_eq(line->tokens[1], "stat") && line->token_count == 2) {
        stat_mode = true;
    } else if (tok_eq(line->tokens[1], "inode") &&
               (line->token_count == 2 || line->token_count == 3)) {
        if (line->token_count == 3) {
            if (!token_to_uint64(line->tokens[2], &want_ino)) {
                out.print(klog::level::ERROR, "[ERROR] ummu inode: invalid ino\n");
                return -EINVAL;
            }
            filter_ino = true;
        }
    } else {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: ummu stat | ummu inode [<ino>] | "
                  "ummu peek <tid> <va> [word]\n");
        return -EINVAL;
    }

    ummu_klass_agg_t agg[4]{};
    ummu_tree_cursor cur{};
    ummu_tree_cursor_reset(&cur);
    constexpr uint32_t kHostBatch = 16;
    bool done = false;
    int scan_err = 0;

    struct host_snap_t {
        uint8_t klass = 0;
        bool is_inode = false;
        ummu_chunk_diag chunks{};
        ummu_inode_diag_t inode{};
    };
    host_snap_t snaps[kHostBatch];
    ummu_inode_diag_t shown[16];
    uint32_t shown_n = 0;

    if (stat_mode) {
        out.print(klog::level::INFO, "=== UMMU content hosts ===\n");
    } else {
        out.print(klog::level::INFO, "=== UMMU INODE detail ===\n");
    }

    while (!done) {
        content_host_t* hosts[kHostBatch] = {};
        uint32_t n = 0;
        const int src = ummu_tree_registry_scan(&cur, hosts, kHostBatch, &n,
                                                &done);
        if (src < 0) {
            scan_err = src;
            break;
        }
        /* 先在宿主锁内快照字段，再归还引用；打印在锁外完成。 */
        for (uint32_t i = 0; i < n; ++i) {
            content_host_t* h = hosts[i];
            snaps[i] = host_snap_t{};
            if (h == nullptr) continue;
            snaps[i].klass = static_cast<uint8_t>(h->klass);
            if (h->klass == CONTENT_INODE) {
                snaps[i].is_inode = ummu_snapshot_inode(h, &snaps[i].inode);
            } else {
                spinlock_interrupt_about_guard g(h->lock);
                ummu_host_chunk_diag_locked(h, &snaps[i].chunks);
            }
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (hosts[i] != nullptr) (void)ummu_host_put(hosts[i]);
        }

        for (uint32_t i = 0; i < n; ++i) {
            const ummu_chunk_diag& c =
                snaps[i].is_inode ? snaps[i].inode.chunks : snaps[i].chunks;
            if (snaps[i].klass < 4) {
                ++agg[snaps[i].klass].hosts;
                ummu_chunk_diag& a = agg[snaps[i].klass].chunks;
                a.chunks += c.chunks;
                a.resident += c.resident;
                a.swapped += c.swapped;
                a.faulting += c.faulting;
                a.borrowed += c.borrowed;
                a.pin_sum += c.pin_sum;
                a.borrow_sum += c.borrow_sum;
                a.map_sum += c.map_sum;
                a.on_dma += c.on_dma;
                a.busy += c.busy;
            }
            if (!snaps[i].is_inode) continue;
            const ummu_inode_diag_t& d = snaps[i].inode;
            if (filter_ino) {
                if (d.ino != want_ino) continue;
            } else if (!(d.chunks.swapped > 0 || d.nlink == 0)) {
                continue;
            }
            if (shown_n < 16) {
                shown[shown_n++] = d;
            } else {
                for (uint32_t k = 0; k < shown_n; ++k) ummu_print_inode(out, shown[k]);
                shown_n = 0;
                shown[shown_n++] = d;
            }
        }
    }

    if (stat_mode) {
        static const char* const kNames[4] = {
            "anon", "private", "inode", "block"};
        for (uint32_t k = 0; k < 4; ++k) {
            const ummu_chunk_diag& c = agg[k].chunks;
            out.print(klog::level::INFO,
                      "ummu klass=%s(%u) hosts=%llu chunks=%llu resident=%llu "
                      "swapped=%llu faulting=%llu borrowed=%llu pin=%llu "
                      "borrow=%llu map=%llu on_dma=%llu busy=%llu\n",
                      kNames[k], (unsigned)k,
                      (unsigned long long)agg[k].hosts,
                      (unsigned long long)c.chunks,
                      (unsigned long long)c.resident,
                      (unsigned long long)c.swapped,
                      (unsigned long long)c.faulting,
                      (unsigned long long)c.borrowed,
                      (unsigned long long)c.pin_sum,
                      (unsigned long long)c.borrow_sum,
                      (unsigned long long)c.map_sum,
                      (unsigned long long)c.on_dma,
                      (unsigned long long)c.busy);
        }
        out.print(klog::level::INFO,
                  "=== UMMU INODE detail (swapped>0 or nlink==0) ===\n");
    }
    for (uint32_t k = 0; k < shown_n; ++k) ummu_print_inode(out, shown[k]);
    if (filter_ino && shown_n == 0 && scan_err == 0) {
        out.print(klog::level::NOTICE, "ummu inode %llu: not found\n",
                  (unsigned long long)want_ino);
    }
    return scan_err;
}

/* ummu 顶层分派：只做参数守卫 + peek/stat-inode 分流，本函数自身不分配
 * 大局部数组，确保 peek 路径栈峰值独立于 stat/inode 的批量快照数组。 */
int cmd_ummu(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: ummu stat | ummu inode [<ino>] | "
                  "ummu peek <tid> <va> [word]\n");
        return -EINVAL;
    }
    if (tok_eq(line->tokens[1], "peek")) {
        return cmd_ummu_peek(line, out);
    }
    return cmd_ummu_query(line, out);
}

// ── kswapd ────────────────────────────────────────────────────
// 运行期控制/观测（阶段 7）：`kswapd` / `kswapd stat` 只读打印线程状态、
// 水位与回收统计；`kswapd start` 幂等拉起内核线程（swapon 成功也会自动拉）。
int cmd_kswapd(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count > 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: kswapd [start|stat]\n");
        return -EINVAL;
    }
    if (line->token_count == 2) {
        if (tok_eq(line->tokens[1], "start")) {
            const int rc = kswapd_start();
            if (rc < 0) {
                out.print(klog::level::ERROR,
                          "kswapd start: rc=%d\n", rc);
                return rc;
            }
            out.print(klog::level::INFO, "kswapd start: ok\n");
            return 0;
        }
        if (!tok_eq(line->tokens[1], "stat")) {
            out.print(klog::level::ERROR,
                      "[ERROR] Usage: kswapd [start|stat]\n");
            return -EINVAL;
        }
    }
    kswapd_stats st{};
    kswapd_stats_read(&st);
    vm_watermark_config wm{};
    vm_pressure_get(&wm);
    out.print(klog::level::INFO,
              "kswapd running=%u wakeups=%llu rounds=%llu batches=%llu "
              "host_calls=%llu reclaimed_pages=%llu empty_skips=%llu "
              "low_pages=%llu high_pages=%llu total_pages=%llu\n",
              (unsigned)(st.running ? 1u : 0u),
              (unsigned long long)st.wakeups,
              (unsigned long long)st.rounds,
              (unsigned long long)st.batches,
              (unsigned long long)st.host_calls,
              (unsigned long long)st.reclaimed_pages,
              (unsigned long long)st.empty_skips,
              (unsigned long long)wm.low_pages,
              (unsigned long long)wm.high_pages,
              (unsigned long long)wm.total_pages);
    return 0;
}

// ── tlbstat ──────────────────────────────────────────────────
// 用户态 AddressSpace 定向 TLB shootdown 只读观测（tlbstat [reset]）。
// 稳定 key=value 行，供脚本解析 delta；reset 清零全局 last_* 与每核计数。
int cmd_tlbstat(const line_t* line, exec_log_slice& out) {
    if (line == nullptr) return 0;
    if (line->token_count >= 2) {
        if (line->token_count == 2 && tok_eq(line->tokens[1], "reset")) {
            utlb_stats_reset();
            out.print(klog::level::NOTICE, "tlbstat: counters cleared\n");
            return 0;
        }
        out.print(klog::level::ERROR, "tlbstat: usage: tlbstat [reset]\n");
        return -EINVAL;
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
    return 0;
}

// ════════════════════════════════════════════════════════════════
// kshell_v2 命令表 + 登记函数//   （原先集中在 utils/kshell_commands_regist.cpp 的 g_mem_command_table
//     搬来此处；风险等级/确认取自原表，保持不变。）
// ════════════════════════════════════════════════════════════════

namespace {
}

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
    {"meminfo",     "Memory resource snapshot: FPA / heap / MMU / VM [-v for detail]",
        cmd_meminfo,     command_risk_level_t::SAFE, false},
    {"vmstat",      "Read-only global VM/Swap counters <vmstat>",
        cmd_vmstat,      command_risk_level_t::SAFE, false},
    {"ummu",        "Read-only UMMU diagnostic <ummu stat|inode [ino]|peek <tid> <va> [word]>",
        cmd_ummu,        command_risk_level_t::SAFE, false},
    {"kswapd",      "kswapd control/status <kswapd [start|stat]>",
        cmd_kswapd,      command_risk_level_t::WARNING, false},
    {"tlbstat",    "User AS targeted TLB shootdown stats: tlbstat [reset]",
        cmd_tlbstat,     command_risk_level_t::SAFE, false},
};

static constexpr size_t MEM_V2_CMD_COUNT =
    sizeof(g_mem_v2_command_table) / sizeof(g_mem_v2_command_table[0]);

void register_mem_kshell_v2_commands() {
    kshell_v2::command_register_table(g_mem_v2_command_table, MEM_V2_CMD_COUNT);
}
