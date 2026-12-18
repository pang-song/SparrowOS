/**
 * nvme_prp_test.cpp — prp_builder 的宿主单测（W1 TCG 位图漏页的根因回归）
 *
 * 契约（init/core_hardwares/nvme/nvme_prp.h）：
 *   · 1 页 → 仅 PRP1；2 页 → PRP1+PRP2 直连；
 *   · ≥3 页 → PRP1 覆盖第 1 页，PRP2 = List 页，List[i] 覆盖第 i+2 页；
 *   · List 末项保留给链指针，必须为 0；
 *   · 4K MPS 下单条命令最多 512 页（PRP1 + 511 个 list entry）。
 *
 * 历史 bug：list_entries = data_pages - 2，导致每片 ≥3 页漏掉最后一个数据页。
 * RavenFS W1 读 32GiB 卷的 1MiB block bitmap（256×4K，16 页/片）时最后一块为 0，
 * 位图自检在 bit=8388351 失败（RC_ERR_BITMAP_SELF）。本测试锁死该回归。
 *
 * 编译（宿主）：
 *   g++ -std=c++23 -I src/include tests/host/nvme_prp_test.cpp \
 *       src/init/core_hardwares/nvme_prp.cpp -o /tmp/nvme_prp_test
 *   /tmp/nvme_prp_test
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "init/core_hardwares/nvme/nvme_prp.h"

int main()
{
    alignas(4096) static uint64_t list[512];
    memset(list, 0, sizeof(list));

    nvme::dma_buffer buf{};
    buf.va    = list;
    buf.pa    = (uint64_t)(uintptr_t)list;
    buf.bytes = sizeof(list);

    nvme::prp_builder b;
    b.configure(buf, 12);
    if (!b.configured() || b.capacity_pages() != 512) {
        printf("configure/cap fail: cap=%u\n", b.capacity_pages());
        return 1;
    }

    const uint64_t base_pa = 0x100000;
    for (unsigned pages = 3; pages <= 512; ++pages) {
        memset(list, 0, sizeof(list));
        uint64_t p1 = 0, p2 = 0;
        const blk::result r = b.build(base_pa, pages, p1, p2);
        if (!r.ok() || p1 != base_pa || p2 != (uint64_t)(uintptr_t)list) {
            printf("build fail pages=%u\n", pages);
            return 2;
        }
        /* List[0..pages-2] 覆盖第 2..pages 页；List[pages-1] 是链槽。 */
        for (unsigned i = 0; i + 1 < pages; ++i) {
            const uint64_t want = base_pa + (uint64_t)(i + 1) * 4096;
            if (list[i] != want) {
                printf("entry fail pages=%u i=%u got=0x%llx want=0x%llx\n",
                       pages, i, (unsigned long long)list[i],
                       (unsigned long long)want);
                return 3;
            }
        }
        if (list[pages - 1] != 0) {
            printf("chain slot fail pages=%u got=0x%llx\n", pages,
                   (unsigned long long)list[pages - 1]);
            return 4;
        }
    }

    printf("PRP OK cap=%u\n", b.capacity_pages());
    return 0;
}
