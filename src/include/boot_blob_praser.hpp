#pragma once
#include <stdint.h>

#include "abi/boot_cfg_blob.h"

// ════════════════════════════════════════════════════════════════
// boot_blob_praser — boot_cfg_blob 的只读解析器（OOP 外观）
//
// 本头只放数据结构与类结构声明，不放实现。实现放独立 .cpp，
// 便于 init.elf / kernel.elf / panic.elf / 宿主测试共用同一份代码。
//
// 构造契约：
//   · fvbase 指向一段**完整连续加载**的 blob（至少 header.file_bytes 字节）；
//   · 构造函数会把整段字节读一遍（故意趟雷 #PF，验证映射确实覆盖全文件）；
//   · 校验 magic / version / 头部尺寸 / 偏移表 / 两个 FNV-1a 64 校验和；
//   · 校验 canonical text 的每条 `key=value\n` 语法、key 字符集与升序；
//   · 任何不变量失败都只写错误码，不抛异常、不 halt；
//   · res 非空时写回结果；解析器自身同时保存一份 check_res。
//
// 使用方式：
//
//   int rc = 0;
//   blob_praser cfg((const boot_cfg_blob_header*)blob_va, &rc);
//   if (!cfg.ok()) { ...按 rc 降级... }
//
//   const char* v = cfg.find_by_key("panic.dump");
//   int mode = 0;
//   if (v && blob_praser::get_int(cfg, "panic.dump", &mode)) { ... }
//
//   blob_uuid vol{};
//   if (blob_praser::get_uuid(cfg, "panic.dump.target_volume_uuid", &vol)) {
//       ...
//   }
//
// 注意：blob 里的 value 以 '\n' 结束，**不是 NUL 结尾**。
// find_by_key() 返回的是 value 首字节；静态转换函数按 '\n' 定界，
// 因此调用方不需要（也不应该）假设 value 是 C 字符串。
//
// ── 并发契约（2026-12-11，Docs/boot_cfg_decentralize_draft.md §4.2）──
// 本类设计为「构造一次、多核共享只读」。四条，缺一不可：
//
//   1. blob 字节在构造之后只读。唯一写者是 init 解包期的单线程 memmove
//      （src/init/util/init_boot_cfg.cpp），发生在任何构造之前；页标
//      panic_property，此后再无人写。
//   2. 调用方发布实例时必须保证「构造完成 → 才发布」。推荐做法是构造落在
//      单线程 boot 点、发布指针写在构造语句之后；不要在查询点懒构造
//      （构造期故意趟雷 #PF，落进中断/AP 上下文才是真麻烦）。
//      check_res 是最后一个成员：读者见到 ok 就一定见到了全部其它成员。
//   3. find_by_key() 返回值指向窗内只读字节。映射由 panic_property 页 +
//      全局 main_window_vbase（PHYACC_VA）保证恒在；不得跨窗口重映射缓存。
//   4. 查询接口全 const、类内无 mutable / static 可变状态、文件级无全局
//      可变状态 ⇒ 多核并发读同一个已构造实例是安全的，**不需要锁**。
//
// 本类只持有指向 blob 的 const 指针，连误写都做不到（R1/R2 整改）。
// ════════════════════════════════════════════════════════════════

/// RavenFS volume UUID 的二进制形态（16 字节，小端/网络序由使用方约定）。
struct blob_uuid {
    uint8_t bytes[16];
};

class blob_praser {
public:
    /// 构造/校验结果。0 = ok；负值/正值由实现统一，调用方只需与 ok 比较。
    enum class prase_status : int {
        ok = 0,
        err_argument,         ///< fvbase 为空 / 尺寸不足
        err_magic,            ///< magic 不匹配
        err_version,          ///< version 不是本解析器支持的版本
        err_header,           ///< header_bytes / flags / reserved 不合法
        err_file_size,        ///< file_bytes 与头部/实际区间不一致
        err_table,            ///< 偏移表位置/长度/元素不合法
        err_table_checksum,   ///< 偏移表 FNV-1a 64 校验失败
        err_file_checksum,    ///< 整文件 FNV-1a 64 校验失败
        err_text,             ///< canonical text 语法错误
        err_key_order,        ///< key 不是严格升序
        err_value_syntax,     ///< key/value 切分或字符集不合法
    };

    /// 校验并建立只读索引。失败时对象仍可安全构造，但 find_by_key 返回 nullptr。
    /// 只读：实参不会被修改，类内也只保存 const 指针（见头注并发契约）。
    blob_praser(const boot_cfg_blob_header* fvbase, int* res);

    /// 只读二分查找 key，返回该 key 的 value 首字节（指向 fvbase 内部）。
    /// 未找到 / 对象校验失败 / key 为空时返回 nullptr。
    /// 返回值是**只读**的：blob 页虽是可写 RAM，但共享实例下任何写入都是
    /// 对全体读者的数据竞争，因此不提供非 const 重载（R1，旧重载零使用者）。
    const char* find_by_key(const char* key) const;

    /// 二分查找 key，返回 value 切片（首字节 + 长度；不含结尾 '\n'）。
    /// 这是去中心化消费点的主入口：拿切片后由调用方自己解释类型 / 默认值 /
    /// 范围。长度按 file_bytes 有界扫描，不依赖 NUL（blob 里的 value 不以
    /// NUL 结束）。成功时写 value / value_len（各自可为 nullptr）；
    /// 未找到 / 校验失败返回 false，输出参数不动。
    bool find(const char* key, const char** value, uint32_t* value_len) const;

    /// 记录总数（构造校验失败时为 0）。
    uint32_t count() const;

    /// 顺序取第 index 条记录（按 key 升序 —— 也就是偏移表顺序）。
    /// key/value 都指向 fvbase 内部，value 不以 NUL 结束，长度到 '\n' 为止。
    /// 用于“按 schema 遍历”的消费者（如 /boot.cfg）；按 key 取值请用
    /// find_by_key()。失败（对象未通过校验 / index 越界）返回 false，
    /// 输出参数不动。
    bool entry_at(uint32_t index, const char** key, uint32_t* key_len,
                  const char** value, uint32_t* value_len) const;

    /// 校验结果 → 稳定短名（日志用；未知值返回 "err_unknown"）。
    static const char* status_name(int status);

    /// 静态便利函数：内部先 find_by_key()，再按 value 语义转换。
    /// get_int  : 十进制无符号/有符号整数（实现层按目标类型收窄并检查越界）。
    /// get_uuid : 规范 8-4-4-4-12 文本 → 16 字节二进制。
    /// 返回 false = key 不存在 / value 语法不合法 / 越界。
    static bool get_int(const blob_praser& self, const char* key, int* out);
    static bool get_uuid(const blob_praser& self, const char* key,
                         blob_uuid* out);

    /// 构造后的校验结果。
    int result() const;
    bool ok() const;

private:
    // ── 构造期校验 ────────────────────────────────────────────────
    // 全部只读：实参 const 化，让「不改 blob」成为编译期保证（R2）。
    static int validate(const boot_cfg_blob_header* base,
                        uint32_t* out_file_bytes);
    static int validate_text(const uint8_t* file,
                             const boot_cfg_blob_header& h);
    static int validate_key_records(const uint8_t* file,
                                    const boot_cfg_blob_header& h);

    // ── 查找辅助 ──────────────────────────────────────────────────
    const uint8_t* key_record_at(uint32_t index) const;
    const char* key_record_begin(uint32_t index) const;
    const char* value_begin(uint32_t index) const;
    static const char* value_begin_of_record(const char* key_record);

    static uint32_t cstr_len(const char* s);
    static int key_compare(const char* a, uint32_t a_len,
                           const char* b, uint32_t b_len);
    static uint32_t key_len_until_equal(const char* key_record,
                                        const char* limit);

    // ── 值转换辅助（实现放 .cpp） ─────────────────────────────────
    static bool parse_int_value(const char* value, const char* limit, int* out);
    static bool parse_uuid_value(const char* value, const char* limit,
                                 blob_uuid* out);

private:
    // ── 只持有指向 blob 的 const 指针（R2）：连误写都做不到 ──────
    const boot_cfg_blob_header* base;    ///< 调用方给出的 blob 起点
    const uint8_t* file;                 ///< 同 base，按字节视图保存
    uint32_t file_bytes;           ///< header.file_bytes 校验后的值
    uint32_t key_count;            ///< header.key_count
    uint32_t table_off;            ///< header.key_off_table_off
    uint32_t table_bytes;          ///< header.key_off_table_bytes
    uint32_t text_off;             ///< header.text_off
    uint32_t text_bytes;           ///< file_bytes - text_off

    // 必须是**最后一个**成员（R3）：构造函数体的最后一句才写它，所以读者
    // 一旦见到 ok，就一定已经见到了上面全部成员。配合「构造在单线程 boot 点、
    // 发布指针写在构造语句之后」，多核共享时的 happens-before 就成立了，
    // 不需要原子操作、不需要锁。声明序变了，构造函数初始化列表要跟着变
    // （否则 -Wreorder）。
    int check_res;                 ///< 构造校验结果（prase_status 原值）
};