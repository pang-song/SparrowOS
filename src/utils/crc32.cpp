/**
 * crc32.cpp — 反射多项式 0xEDB88320 的 CRC32（唯一实现）
 *
 * 搬家来源：`src/init/ravenfs/rfs_mount.cpp` 的匿名命名空间。
 * 算法逐字节保持不变，只把「表 + 一次性计算」拆成「流式状态机」，
 * 使 GPT 项数组可以按块读、边读边算而不必一次分配整张表。
 *
 * 注意：这是**反射** CRC32（低位先行，多项式 0xEDB88320），
 * 与 zlib/IEEE 802.3 同族。不要换成 0x04C11DB7 的正向写法。
 */
#include "abi/base_types.h"
#include "util/crc32.h"

namespace crc32 {

namespace {

/* 零初始化静态数组 + 惰性建表：不产生全局 C++ 构造函数。 */
u32 table[256];
bool     ready = false;

void init_table()
{
    for (u32 i = 0; i < 256; ++i) {
        u32 c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
        }
        table[i] = c;
    }
    ready = true;
}

} // namespace

u32 begin()
{
    if (!ready) init_table();
    return 0xFFFFFFFFu;
}

u32 update(u32 state, const void* data, u64 len)
{
    if (!ready) init_table();

    const auto* p = static_cast<const u8*>(data);
    for (u64 i = 0; i < len; ++i) {
        state = table[(state ^ p[i]) & 0xFFu] ^ (state >> 8);
    }
    return state;
}

u32 finish(u32 state)
{
    return state ^ 0xFFFFFFFFu;
}

u32 compute(const void* data, u64 len)
{
    return finish(update(begin(), data, len));
}

} // namespace crc32
