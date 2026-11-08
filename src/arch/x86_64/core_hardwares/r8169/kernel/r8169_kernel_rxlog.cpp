/**
 * r8169_kernel_rxlog.cpp — 四个订阅者的纯文本落盘（M1a 第 3 笔）
 *
 * 数据流：
 *   subscriber → rx_text_ring[i]（内存，§10.3）
 *   kshell（sub stats / sub stop）→ 逐行取出 → 追加到
 *     <kshell_log 目录>/r8169_<salt>_r<run>_rx<i>_<class>.txt
 *
 * 只在这里做格式化/拼路径/开文件；订阅者线程永远不碰 FS。
 * 每块 append 都是 open → lseek(end) → write → close（close 提交 inode），
 * 崩溃最多丢最后一个未提交块；没有 footer 的文件就是没写完。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rxlog.h"

#include "ktime.h"
#include "log/aux_text_log.h"
#include "log/vprintkv2.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_board.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx_sub.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx_text.h"

namespace r8169 {
namespace kernel {

namespace {

struct file_state {
    bool     enabled = false;
    bool     dead = false;
    bool     capture_written = false;
    uint64_t bytes = 0;
    char     stem[64] = {};
    char     path[aux_text_log::kPathMax] = {};
};

file_state g_files[kRxSubCount];
bool       g_active = false;
uint32_t   g_run_seq = 0;   ///< boot 内递增；重复跑不覆盖
uint32_t   g_run = 0;
char       g_salt[24] = {};
uint64_t   g_start_us = 0;

/// 拼接多行后再写盘；只有 kshell 线程用，不需要锁。
alignas(16) char g_buf[8192];

void copy_str(char* dst, uint32_t cap, const char* src)
{
    if (dst == nullptr || cap == 0) return;
    uint32_t i = 0;
    if (src != nullptr) {
        for (; src[i] != '\0' && i + 1 < cap; ++i)
            dst[i] = src[i];
    }
    dst[i] = '\0';
}

uint64_t vformat(char* dst, uint32_t cap, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const uint64_t r = klog::vprintkv2(fmt, ap, dst, cap);
    va_end(ap);
    return r;
}

void bdf_text(char* out, uint32_t cap)
{
    const pcie_cfg::bdf_t* bdf = current_bdf();
    if (bdf == nullptr) {
        copy_str(out, cap, "offline");
        return;
    }
    (void)vformat(out, cap, "%04x:%02x:%02x.%x",
                  (unsigned)bdf->seg, (unsigned)bdf->bus,
                  (unsigned)bdf->dev, (unsigned)bdf->func);
}

void make_stem(uint32_t idx)
{
    (void)vformat(g_files[idx].stem, (uint32_t)sizeof(g_files[idx].stem),
                  "r8169_%s_r%u_rx%u_%s",
                  g_salt, (unsigned)g_run, (unsigned)idx,
                  rx_sub_name(idx));
}

bool append_bytes(platform& plat, uint32_t idx, const char* data, uint32_t len)
{
    if (len == 0) return true;

    const aux_text_log::result r =
        aux_text_log::append(g_files[idx].stem, data, len);
    if (r.code != aux_text_log::result_code::ok) {
        g_files[idx].dead = true;
        plat.log(log_level::error,
                 "rxlog: [%s] append failed code=%u detail=%s — 停止该文件",
                 rx_sub_name(idx), (unsigned)r.code, r.detail);
        return false;
    }

    g_files[idx].bytes += len;
    if (g_files[idx].path[0] == '\0')
        copy_str(g_files[idx].path, (uint32_t)sizeof(g_files[idx].path), r.path);
    return true;
}

bool flush_class(platform& plat, uint32_t idx, uint32_t len)
{
    return append_bytes(plat, idx, g_buf, len);
}

/// 每类首帧的全帧 hex（capture 由 worker 在归还描述符前拷好）。
/// 只写一次；capture 的 seq 是 release 存、这里 acquire 读，字节已可见。
void write_capture(platform& plat, uint32_t idx)
{
    if (g_files[idx].capture_written || g_files[idx].dead)
        return;

    r8169_board* b = board();
    if (b == nullptr)
        return;

    const rx_l2_capture& c = b->l2.capture[idx];
    const uint64_t seq = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
    if (seq == ~0ull)
        return;

    uint32_t len = __atomic_load_n(&c.len, __ATOMIC_RELAXED);
    if (len > kL2CaptureBytes) len = kL2CaptureBytes;
    const uint32_t trunc =
        (__atomic_load_n(&c.flags, __ATOMIC_RELAXED) & kL2FlagCaptureTrunc) ? 1u : 0u;

    const uint64_t packed = vformat(g_buf, (uint32_t)sizeof(g_buf),
                                    "full seq=%llu len=%u trunc=%u hex=",
                                    (unsigned long long)seq,
                                    (unsigned)len, (unsigned)trunc);
    uint32_t used = (uint32_t)(packed & 0xFFFFFFFFull);
    if (used + len * 2u + 2u > (uint32_t)sizeof(g_buf))
        return;

    static const char kHex[] = "0123456789abcdef";
    for (uint32_t i = 0; i < len; ++i) {
        g_buf[used++] = kHex[(c.data[i] >> 4) & 0x0F];
        g_buf[used++] = kHex[c.data[i] & 0x0F];
    }
    g_buf[used++] = '\n';

    if (append_bytes(plat, idx, g_buf, used))
        g_files[idx].capture_written = true;
}

void drain_class(platform& plat, uint32_t idx, bool echo_samples)
{
    if (!g_files[idx].enabled || g_files[idx].dead)
        return;

    r8169_board* b = board();
    if (b == nullptr)
        return;

    char line[kRxLineBytes];
    uint32_t n = 0;
    uint32_t used = 0;
    uint32_t shown = 0;

    while (rx_text_pop(b->rx_text[idx], line, (uint32_t)sizeof(line), &n)) {
        if (echo_samples && shown < 4) {
            plat.log(log_level::info, "  [%s] %s", rx_sub_name(idx), line);
            ++shown;
        }

        if (used + n + 1 > (uint32_t)sizeof(g_buf)) {
            if (!flush_class(plat, idx, used))
                return;
            used = 0;
        }
        for (uint32_t i = 0; i < n; ++i)
            g_buf[used++] = line[i];
        g_buf[used++] = '\n';
    }

    if (used != 0)
        (void)flush_class(plat, idx, used);

    write_capture(plat, idx);
}

void write_footer(platform& plat, uint32_t idx)
{
    r8169_board* b = board();
    if (b == nullptr)
        return;

    const rx_sub_state& st = b->subs[idx];
    char ftr[384];
    const uint64_t packed = vformat(
        ftr, (uint32_t)sizeof(ftr),
        "# end_us=%lu status=complete matched=%lu logged=%lu dropped=%lu "
        "lost=%lu torn=%lu bad=%lu trunc=%lu start=%lu cursor=%lu "
        "last_seq=%lu last_n=%lu\n",
        (unsigned long)ktime::get_microsecond_stamp(),
        (unsigned long)st.matched, (unsigned long)st.logged,
        (unsigned long)b->rx_text[idx].dropped,
        (unsigned long)st.lost, (unsigned long)st.torn,
        (unsigned long)st.bad, (unsigned long)st.truncated,
        (unsigned long)st.start_seq, (unsigned long)st.cursor,
        (unsigned long)st.last_seq, (unsigned long)st.last_n);

    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= (uint32_t)sizeof(ftr)) n = (uint32_t)sizeof(ftr) - 1u;

    if (append_bytes(plat, idx, ftr, n))
        plat.log(log_level::info, "rxlog: [%s] footer=ok bytes=%lu path=%s",
                 rx_sub_name(idx), (unsigned long)g_files[idx].bytes,
                 g_files[idx].path);
}

}  // namespace

bool rxlog_begin(platform& plat)
{
    char dir[64];
    char salt[24];
    if (!aux_text_log::available(dir, (uint32_t)sizeof(dir),
                                 salt, (uint32_t)sizeof(salt))) {
        plat.log(log_level::warn,
                 "rxlog: disabled (kshell_log not READY) — 只保留内存环与屏幕 sample");
        g_active = false;
        return false;
    }

    ++g_run_seq;
    g_run = g_run_seq;
    copy_str(g_salt, (uint32_t)sizeof(g_salt), salt);
    g_start_us = ktime::get_microsecond_stamp();

    char bdf[24];
    bdf_text(bdf, (uint32_t)sizeof(bdf));

    for (uint32_t i = 0; i < kRxSubCount; ++i) {
        g_files[i].enabled = false;
        g_files[i].dead = false;
        g_files[i].capture_written = false;
        g_files[i].bytes = 0;
        g_files[i].path[0] = '\0';
        make_stem(i);

        char hdr[512];
        const uint64_t packed = vformat(
            hdr, (uint32_t)sizeof(hdr),
            "# r8169 rxlog v1\n"
            "# run=%u salt=%s bdf=%s class=%s ethertype=0x%04x sub=%u\n"
            "# start_us=%lu l2_cap=%u\n"
            "# fields: n seq len i head hash ktime_us wake_us desc status vlan\n",
            (unsigned)g_run, g_salt, bdf, rx_sub_name(i),
            (unsigned)kRxSubEtherTypes[i], (unsigned)i,
            (unsigned long)g_start_us, (unsigned)kL2Capacity);

        uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
        if (n >= (uint32_t)sizeof(hdr)) n = (uint32_t)sizeof(hdr) - 1u;

        const aux_text_log::result r =
            aux_text_log::append(g_files[i].stem, hdr, n);
        if (r.code == aux_text_log::result_code::ok) {
            g_files[i].enabled = true;
            g_files[i].bytes = n;
            copy_str(g_files[i].path, (uint32_t)sizeof(g_files[i].path), r.path);
            plat.log(log_level::info, "rxlog: [%s] %s",
                     rx_sub_name(i), g_files[i].path);
        } else {
            g_files[i].dead = true;
            plat.log(log_level::error,
                     "rxlog: [%s] header failed code=%u detail=%s",
                     rx_sub_name(i), (unsigned)r.code, r.detail);
        }
    }

    g_active = true;
    plat.log(log_level::info, "rxlog: run=%u salt=%s dir=%s",
             (unsigned)g_run, g_salt, dir);
    return true;
}

void rxlog_drain(platform& plat, bool echo_samples)
{
    if (!g_active) return;
    for (uint32_t i = 0; i < kRxSubCount; ++i)
        drain_class(plat, i, echo_samples);
}

void rxlog_finish(platform& plat, bool ok)
{
    if (!g_active) return;

    rxlog_drain(plat, true);

    if (!ok) {
        plat.log(log_level::warn,
                 "rxlog: run=%u status=orphaned — footer skipped（文件应按不完整处理）",
                 (unsigned)g_run);
        g_active = false;
        return;
    }

    for (uint32_t i = 0; i < kRxSubCount; ++i) {
        if (!g_files[i].enabled || g_files[i].dead)
            continue;
        write_footer(plat, i);
    }

    g_active = false;
}

bool rxlog_active() { return g_active; }

const char* rxlog_path(uint32_t idx)
{
    if (idx >= kRxSubCount) return "";
    return g_files[idx].path;
}

uint32_t rxlog_run() { return g_run; }

}  // namespace kernel
}  // namespace r8169
