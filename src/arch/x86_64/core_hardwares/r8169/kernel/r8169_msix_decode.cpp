/**
 * r8169_msix_decode.cpp — MSI-X 能力结构的纯解码（宿主可编、内核可编）
 *
 * 本文件**只依赖 <stdint.h> 与自己那个头**：不碰 PCIe 访问层、不碰平台、
 * 不打日志。宿主单测与 kernel.elf 编的是同一份源码。
 *
 * ── 逐字段为什么这么写（都是抄错一次的坑）─────────────────────────
 *   · cap 链起点在 `0x34`，且**只有 Status.CapList(bit4)=1 才有意义**；
 *     该位为 0 时 0x34 是保留值，跟进去会读到垃圾。
 *   · `next` 在 cap 的第一个 16 位字的**高字节**，且 bit1:0 保留、必须清掉
 *     （`next & 0xFC`）。不清的话奇地址会把链带歪。
 *   · 合法 cap 偏移 >= 0x40 且 4 字节对齐（规范）；否则视为坏链。
 *   · MSI-X 的 `Message Control`：bit15 Enable、bit14 Function Mask、
 *     bits10:0 = **Table Size - 1**。向量数是 `+1`。
 *   · `Table Offset/BIR`：bits 31:3 是偏移、bits 2:0 是 **BIR**（哪根 BAR）。
 *     把整个 32 位当偏移用，会把表映射到"BAR 号当偏移"的错误地址。
 *   · `PBA Offset/BIR` 同理。
 *   · cap 体是 12 字节（含 id/next），必须整块落在快照内才认 —— 否则读到的
 *     是快照外的字节。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_msix_decode.h"

namespace r8169 {
namespace kernel {

namespace {

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

}  // namespace

msix_decode_status msix_decode(const uint8_t* cfg, uint32_t len, msix_layout* out)
{
    if (out == nullptr) return msix_decode_status::empty_input;
    *out = msix_layout{};

    if (cfg == nullptr || len < kPciFirstCapOffset)
        return msix_decode_status::empty_input;

    // Status 在 0x06；CapList 是 bit4。
    const uint16_t status = rd16(cfg + 0x06);
    if ((status & 0x0010u) == 0)
        return msix_decode_status::no_cap_list;

    uint8_t cap = (uint8_t)(cfg[kPciCapPtrOffset] & 0xFCu);
    uint32_t hops = 0;

    while (cap != 0) {
        // 偏移合法性：>= 0x40、4 字节对齐、cap 体整块在快照内。
        if (cap < kPciFirstCapOffset || (cap & 0x3u) != 0)
            return msix_decode_status::bad_chain;
        if ((uint32_t)cap + 2u > len)
            return msix_decode_status::bad_chain;

        const uint8_t id = cfg[cap];
        const uint8_t next = (uint8_t)(cfg[cap + 1] & 0xFCu);
        ++hops;

        if (id == kPciCapIdMsix) {
            if ((uint32_t)cap + kMsixCapBytes > len)
                return msix_decode_status::bad_chain;

            const uint16_t ctrl = rd16(cfg + cap + 2);
            const uint32_t table = rd32(cfg + cap + 4);
            const uint32_t pba = rd32(cfg + cap + 8);

            out->present = true;
            out->cap_offset = cap;
            out->ctrl = ctrl;
            out->enabled = (ctrl & 0x8000u) != 0;
            out->function_masked = (ctrl & 0x4000u) != 0;
            out->vectors = (uint16_t)((ctrl & 0x07FFu) + 1u);
            out->table_bir = (uint8_t)(table & 0x7u);
            out->table_offset = table & ~0x7u;
            out->pba_bir = (uint8_t)(pba & 0x7u);
            out->pba_offset = pba & ~0x7u;
            out->hops = hops;
            return msix_decode_status::ok;
        }

        // 成环 / 过长：两种都说明链不可信。
        if (next == cap || hops >= kPciCapChainMaxHops)
            return msix_decode_status::bad_chain;

        cap = next;
    }

    return msix_decode_status::not_found;
}

}  // namespace kernel
}  // namespace r8169
