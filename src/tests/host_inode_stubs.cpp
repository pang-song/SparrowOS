// host_inode_stubs.cpp — 宿主单测共用最小桩（H-2 inode host 接线）
//
// 被测 VFS TU（object.cpp / inode_host.cpp / inode_read.cpp）在 kernel 侧链接
// 真实 UMMU 注册表、FPA 与 PHYACC；宿主单测不链这些重量级模块，这里提供：
//   · main_window_vbase（PHYACC_VA 的基址；桩分配器返回 malloc 指针值当
//     paddr，main_window_vbase=0 时 PHYACC_VA(pa) == pa）；
//   · FreePagesAllocator::alloc/free（malloc 背衬，供 chunk_load 路径兜底）；
//   · ummu_content_tree_publish/unpublish（no-op / 记录不参与断言）；
//   · ummu_fetch_page_success/error（与 ummu.cpp 同码，供错误路径检查）。
// 不含任何内核状态依赖，两个宿主测试（vfs_host_test / tmpfs_host_test）共用。

#include <cstdlib>
#include <cstdint>

#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "ummu/ummu.h"
#include "abi/os_error_definitions.h"

uint64_t main_window_vbase = 0;

/* H-4：宿主 FPA 桩的未归还帧计数（private_file_t 懒播种/释放测试用）。 */
int g_host_fpa_frames_outstanding = 0;

phyaddr_t FreePagesAllocator::alloc(uint64_t size, buddy_alloc_params params,
                                    page_state_t interval_type, KURD_t& kurd)
{
    (void)params;
    (void)interval_type;
    void* p = std::malloc(static_cast<size_t>(size));
    if (!p) return 0;
    ++g_host_fpa_frames_outstanding;
    kurd = KURD_t(result_code::SUCCESS, 0, module_code::MEMORY, 0, 0,
                  level_code::INFO, err_domain::CORE_MODULE);
    return static_cast<phyaddr_t>(reinterpret_cast<uintptr_t>(p));
}

KURD_t FreePagesAllocator::free(phyaddr_t base, uint64_t size, bool exact)
{
    (void)size;
    (void)exact;
    if (base != 0) {
        std::free(reinterpret_cast<void*>(static_cast<uintptr_t>(base)));
        --g_host_fpa_frames_outstanding;
    }
    return KURD_t(result_code::SUCCESS, 0, module_code::MEMORY, 0, 0,
                  level_code::INFO, err_domain::CORE_MODULE);
}

bool ummu_content_tree_publish(content_tree* t)
{
    (void)t;
    return true;
}

void ummu_content_tree_unpublish(content_tree* t)
{
    (void)t;
}

KURD_t ummu_fetch_page_success()
{
    return KURD_t(result_code::SUCCESS, 0, module_code::VMM, 34, 7,
                  level_code::INFO, err_domain::CORE_MODULE);
}

KURD_t ummu_fetch_page_error(uint16_t reason)
{
    return KURD_t(result_code::FAIL, reason, module_code::VMM, 34, 7,
                  level_code::ERROR, err_domain::CORE_MODULE);
}
