#pragma once
/**
 * 这是内核日志环形缓冲区模块头文件，负责把启动时的调试信息保存下来，易于启动后观察，gdb调试时查看。
 */
#include "stdint.h"
#include "util/lock.h"
#include "abi/boot.h"
#include "abi/kring_soul.h"   // DmesgRingBuffer_soul（环之灵魂，已下沉 ABI 层，多环共用）

// —— 时间戳纪律（2026-12-02 设计方拍板）——
// 本头文件【不再声明】now_ts_us()：DmesgRingBuffer_v2 剥夺内部时间采样权，
// record_add / write_record 的 ts 一律由调用点显式传入（尾参、无默认值）。
// 时基符号的正典声明在 log/printk.h（extern "C"，谁接入谁提供）。
// 动机：commit_slice_to_ring 曾因环内重采样把切片创建时刻全部覆盖成
// commit 时刻，日志时间整体漂移到命令收尾点（见 kshell_v2.cpp 该函数头注）。

// —— 记录头 magic 锚点（magic1→magic2 固定距离 13B，供扫描定位）——
static constexpr uint8_t LOG_REC_MAGIC1 = 0xA5;
static constexpr uint8_t LOG_REC_MAGIC2 = 0x5A;
// 紧凑布局（恰 17B）。注意：记录基址的 8 字节对齐是【环编排时】的不变量
// （record_add 负责把 tail_offset 上对齐到 8），不是结构体自身尺寸属性。
struct log_record_head_t{
uint16_t len;
uint8_t level;
uint8_t magic1;
uint32_t record_seq;
uint64_t ts_us;
uint8_t magic2;
} __attribute__((packed));
static_assert(sizeof(log_record_head_t) == 17, "log_record_head_t must be 17 bytes");
struct log_record_head_compressed
{
uint64_t ts_us;
uint32_t record_seq;
};

// 环快照（锁内一次性取出的几何 + 拷贝结果）。
//   valid = min(mileage, buff_size)，即按时间顺序线性化后的字节数。
//   拷贝缓冲里是「从最老有效字节到写点」的连续字节流，不带尾绕。
struct DmesgRing_snapshot {
    uint64_t buff_size;   ///< 环几何（字节），快照时不变
    uint64_t mileage;     ///< 快照里程（写点累计字节数）
    uint64_t records;     ///< 快照累计记录数
    uint64_t valid;       ///< 实际拷贝出的字节数
};

// DmesgRingBuffer_soul（转生结构体）已下沉至 abi/kring_soul.h —— 多环共用同一份「环之灵魂」。
class DmesgRingBuffer_v2{
    private:
    // `{}` 让隐式默认 ctor 成为 constexpr（POD 成员值初始化）→ 全局实例
    // （init.elf 的 ring_log）走【常量初始化】，编译器不再生成
    // `_GLOBAL__sub_I_ring_log` 这种动态构造器（宪法 §3.4）。
    // 语义不变：全零 == soul 未绑定 + UNLOCKED。
    DmesgRingBuffer_soul working_soul{};
public:
    // ── 本环唯一的写者锁 / 快照读锁（叶锁）──
    // 纪律（Docs/LockDiscipline.md §五）：
    //   · 所有写路径统一走 write_record()（内部 irq-save 取锁）；禁止调用点
    //     各自包锁，更禁止裸调 record_add/putsk 写共享环。
    //   · 所有读/拷贝走 snapshot_valid()（锁内拷贝）；get_soul() 只允许在
    //     锁内或单线程窗口使用。
    //   · 临界区内不 I/O、不 printk、不解析、不分配。
    //   · panic 旁路不取锁（NMI 门闩保证单写者），见 klog::panic_printk。
    // 常量初始化：spinlock_cpp_t 的 ctor 是 constexpr → 本对象落 BSS 即
    // UNLOCKED，不依赖 .init_array（宪法 §3.4）。
    spinlock_cpp_t lock;
    void Reincarnate(DmesgRingBuffer_soul*soul);
    // ts_us：本条记录的采样时间戳（微秒），由调用点采样后传入；环只负责
    // 落头，【无默认值】—— 所有调用点必须显式适配，禁止回退到内部采样。
    log_record_head_compressed record_add(uint16_t len,uint8_t level,uint64_t ts_us);//working_soul.tail_offset插入一个新的log_record_head_t，不过会自动从对齐为8的地址开始，并且会绕尾，而后再更新accumulate_record_count以及tail_offset，根据是否回绕选择性更新overwrite_count
    void putsk(char *str,uint16_t len_in_bytes);//从tail_offset开始向后写这个字符缓冲区，会自动处理回绕计数以及tail_offset
    const DmesgRingBuffer_soul*get_soul();//灵魂泄露出去，自己看着办拿不拿锁，比如panic时分不拿锁，要获取内核缓冲区的时候自己拿锁尽可能短的缓冲区快速搬走内存，而后锁外自己文本化解析
    // 一次拿锁写完整条记录（record_add + putsk 的原子组合）：
    //   ts_us 同 record_add：调用点采样、显式传入、无默认值。
    //   返回记录身份 {ts_us, record_seq}；环未绑定时空转（返回 {0,0}）。
    //   这是共享环（kernel_ring / 全局 ring_log）唯一允许的写入口。
    log_record_head_compressed write_record(const char* body, uint16_t len, uint8_t level, uint64_t ts_us);
    // 锁内把「有效前缀」按时间顺序线性化拷进 dst（≤ cap 字节），同时给出
    // 同一临界区内的几何 + mileage + records。返回 false = 环未绑定 / cap 不足。
    // 这条 API 是 kglog（二进制与文本）唯一允许的读入口。
    bool snapshot_valid(void* dst, uint64_t cap, DmesgRing_snapshot* out);
};

// debug_tmp_ring_buff（裸文本暂存环）已隔离到 log/debug_tmp_ring_buff.h ——
// 它是调试场景的长青件，不再与上面两件罕见底层原语同处一室。
