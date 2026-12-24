/* ════════════════════════════════════════════════════════════════════════
 * audit_main.cpp — guest audit app 入口（0.1 runtime / uelf）
 *
 * 配置：/tests/audit.cfg.blob（boot_cfg_blob v1；由 boot_cfg_blob_builder
 *       从 configs/audit.cfg 生成，经 scripts/build_image.sh 打包进 initramfs）。
 *   必需 key：audit.device=/dev/...   （块设备节点路径；不得写死机器路径）
 *   缺失/损坏/缺键 → 明确失败 exit 2（与 audit verdict io=2 对齐），不静默回退。
 *
 * 运行形态（draft §5.1 / 2026-12-17 设计方硬约束）：
 *   · 0.1 uelf 入口无 argc/argv，因此本 app 不提供、也不接受 --trace / -t / -v；
 *     无论何时都只输出默认摘要（[AUDIT] 行），trace 宏已在编译期裁成 no-op。
 *   · 目标设备 open(O_RDONLY) + mmap(PROT_READ, MAP_SHARED|MAP_NORESERVE)，
 *     只读审计，不产生 dirty/writeback。
 *   · 退出码 = audit verdict：0 pass / 1 HAS_ERROR / 2 IO|CFG / 3 FAIL_FAST。
 * ════════════════════════════════════════════════════════════════════════ */

#include "audit.hpp"
#include "boot_blob_parser.hpp"
#include "abi/boot_cfg_blob.h"

namespace {

alignas(8) unsigned char g_cfg_raw[BOOT_CFG_BLOB_MAX_BYTES];
char g_dev_path[128];
char g_cfg_path[] = "/tests/audit.cfg.blob";

[[noreturn]] void cfg_fail(const char *stage, const char *key, long rc)
{
    if (key != nullptr && rc != 0)
        audit_fprintf(2, "[audit-app] CFG_FAIL %s key=%s rc=%ld\n", stage, key, rc);
    else if (key != nullptr)
        audit_fprintf(2, "[audit-app] CFG_FAIL %s key=%s\n", stage, key);
    else if (rc != 0)
        audit_fprintf(2, "[audit-app] CFG_FAIL %s rc=%ld\n", stage, rc);
    else
        audit_fprintf(2, "[audit-app] CFG_FAIL %s\n", stage);
    user_exit(2);
}

void load_device_path()
{
    const long fd = user_openat(AT_FDCWD, g_cfg_path, O_RDONLY, 0);
    if (fd < 0) cfg_fail("cfg_open", g_cfg_path, fd);

    sparrow_stat st{};
    if (user_fstat(static_cast<int>(fd), &st) != 0) {
        (void)user_close(static_cast<int>(fd));
        cfg_fail("cfg_stat", nullptr, 0);
    }
    if (st.st_size < static_cast<long>(sizeof(boot_cfg_blob_header)) ||
        st.st_size > static_cast<long>(BOOT_CFG_BLOB_MAX_BYTES)) {
        (void)user_close(static_cast<int>(fd));
        cfg_fail("cfg_size", nullptr, static_cast<long>(st.st_size));
    }

    const unsigned long want = static_cast<unsigned long>(st.st_size);
    unsigned long got = 0;
    while (got < want) {
        const long r = user_read(static_cast<int>(fd), g_cfg_raw + got, want - got);
        if (r <= 0) {
            (void)user_close(static_cast<int>(fd));
            cfg_fail("cfg_read", nullptr, r);
        }
        got += static_cast<unsigned long>(r);
    }
    (void)user_close(static_cast<int>(fd));

    const boot_cfg_blob_header *hp =
        reinterpret_cast<const boot_cfg_blob_header *>(g_cfg_raw);
    if (hp->file_bytes != want) cfg_fail("cfg_size", nullptr, static_cast<long>(hp->file_bytes));

    int rc = 0;
    blob_parser pr(hp, &rc);
    if (rc != static_cast<int>(blob_parser::parse_status::ok)) {
        audit_fprintf(2, "[audit-app] CFG_FAIL cfg_parse rc=%d status=%s\n",
                      rc, blob_parser::status_name(rc));
        user_exit(2);
    }

    const char *v = nullptr;
    uint32_t vl = 0;
    if (!pr.find("audit.device", &v, &vl) || v == nullptr || vl == 0 ||
        vl >= sizeof(g_dev_path)) {
        cfg_fail("cfg_key", "audit.device", 0);
    }
    if (v[0] != '/') cfg_fail("cfg_value", "audit.device", 0);
    for (uint32_t i = 0; i < vl; ++i) {
        const unsigned char ch = static_cast<unsigned char>(v[i]);
        if (ch < 0x21 || ch > 0x7e) cfg_fail("cfg_value", "audit.device", 0);
    }
    memcpy(g_dev_path, v, vl);
    g_dev_path[vl] = '\0';
}

} /* namespace */

int main(int, char**)
{
    load_device_path();
    uprintf("[audit-app] device=%s\n", g_dev_path);
    const rfs_audit::verdict_t vd =
        rfs_audit::run_audit(g_dev_path, 1, rfs_audit::verbosity_t::normal, nullptr);
    user_exit(static_cast<int>(vd));
}
