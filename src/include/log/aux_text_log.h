#pragma once
/**
 * aux_text_log.h — kshell_log 卷上的“辅助文本文件”机制（M1a 落盘用）
 *
 * 定位（Docs/r8169/interrupt_test_draft.md §10.3）：
 *   · 只负责「往 kshell_log 同一卷、同一目录追加一个纯文本块」；
 *   · 命名策略（stem）、内容格式、何时写，全部归调用方（r8169 层）；
 *   · 不新开卷、不新增配置键、不取租约——卷租约仍由 kshell_log 持有。
 *
 * 为什么每次 append 都 open → lseek(end) → write → close：
 *   · `ravenfs_entity_t::open()` 对同一 inode 已有打开句柄返回 -RC_ERR_BUSY；
 *   · `close()` 才是 inode 的唯一提交点。短块提交 = 崩溃最多丢最后一块，
 *     也不需要在 `shutdown` 时额外处理未关闭句柄。
 *
 * 线程契约：**只允许 kshell 线程调用**（RavenFS 是 kshell 单线程独占）。
 * 任何 IRQ / worker / subscriber 线程都不得碰本接口。
 *
 * 失败语义：日志卷不可用（DISABLED / NO_DEVICE / MOUNT_FAILED / IO_ERROR）
 * 不是错误，是正常降级——返回 not_ready，调用方跳过落盘即可。
 */
#include <stdint.h>

namespace aux_text_log {

constexpr uint32_t kPathMax = 128;

enum class result_code : uint8_t {
    ok = 0,
    not_ready,      ///< kshell_log 不是 READY（无卷/未挂载/IO_ERROR）
    bad_name,       ///< stem 为空、含 '/' / ':'，或拼出的路径过长
    open_failed,    ///< entity.open 失败（含权限/空间/文件系统错误）
    write_failed,   ///< lseek / write 失败或短写
    close_failed,   ///< close 提交失败（数据块已写，inode 未提交）
};

struct result {
    result_code code = result_code::not_ready;
    char        path[kPathMax] = {};   ///< ok 时 = "<X:>/abs/...txt"
    char        detail[48] = {};       ///< 失败原因（rc_* / 阶段名）
};

/// 日志卷当前是否 READY；ready 时把目录与 boot salt 拷出（可传 nullptr）。
bool available(char* dir, uint32_t dir_cap, char* salt, uint32_t salt_cap);

/// 只算路径、不碰盘：ok 时 out = "<X:>/<dir>/<stem>.txt"。
result compose_path(const char* stem, char* out, uint32_t cap);

/**
 * 把 `text[0..len)` 追加到 `<X:>/<dir>/<stem>.txt`（不存在则创建）。
 * 同一 kshell 线程串行调用；每块独立提交。
 */
result append(const char* stem, const char* text, uint32_t len);

}  // namespace aux_text_log
