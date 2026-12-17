#pragma once

/* bdev_test_cfg.h — bdev 测试 app 共用的 /tests/audit.cfg.blob 读 key 薄层
 *
 * 复用 0.1 自有 boot_blob_praser（与内核源字节一致的副本），无 libc/STL。
 * 只读一个字符串 key（value 不以 NUL 结束，按 find 切片校验后拷入 out）。
 * 返回 0 成功；负值表示失败阶段（-1 open, -2 stat, -3 size, -4 read,
 * -5 parse, -6 key 缺失/非法）。
 */

#include "user_runtime.h"
#include "user_string.h"
#include "boot_blob_praser.hpp"
#include "abi/boot_cfg_blob.h"

namespace bdev_test_cfg {

alignas(8) inline unsigned char g_raw[BOOT_CFG_BLOB_MAX_BYTES];
inline char g_path[] = "/tests/audit.cfg.blob";

inline int load_device(const char* key, char* out, unsigned long cap)
{
    const long fd = user_openat(AT_FDCWD, g_path, O_RDONLY, 0);
    if (fd < 0) return -1;

    sparrow_stat st{};
    if (user_fstat(static_cast<int>(fd), &st) != 0) {
        (void)user_close(static_cast<int>(fd));
        return -2;
    }
    if (st.st_size < static_cast<long>(sizeof(boot_cfg_blob_header)) ||
        st.st_size > static_cast<long>(BOOT_CFG_BLOB_MAX_BYTES)) {
        (void)user_close(static_cast<int>(fd));
        return -3;
    }
    const unsigned long want = static_cast<unsigned long>(st.st_size);
    unsigned long got = 0;
    while (got < want) {
        const long r = user_read(static_cast<int>(fd), g_raw + got, want - got);
        if (r <= 0) {
            (void)user_close(static_cast<int>(fd));
            return -4;
        }
        got += static_cast<unsigned long>(r);
    }
    (void)user_close(static_cast<int>(fd));

    const boot_cfg_blob_header* hp =
        reinterpret_cast<const boot_cfg_blob_header*>(g_raw);
    if (hp->file_bytes != want) return -3;
    int rc = 0;
    blob_praser pr(hp, &rc);
    if (rc != static_cast<int>(blob_praser::prase_status::ok)) return -5;

    const char* v = nullptr;
    uint32_t vl = 0;
    if (!pr.find(key, &v, &vl) || v == nullptr || vl == 0 || vl >= cap)
        return -6;
    if (v[0] != '/') return -6;
    for (uint32_t i = 0; i < vl; ++i) {
        const unsigned char ch = static_cast<unsigned char>(v[i]);
        if (ch < 0x21 || ch > 0x7e) return -6;
    }
    memcpy(out, v, vl);
    out[vl] = '\0';
    return 0;
}

} // namespace bdev_test_cfg
