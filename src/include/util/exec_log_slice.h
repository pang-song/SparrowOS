#pragma once
/**
 * exec_log_slice.h —— kshell_v2 的「命令执行期业务日志切片」承载器（draft）
 *
 * 定位（与相邻两件的亲缘）：
 *   · DmesgRingBuffer_v2  —— 全局持久层：结构化记录 + 允许回绕。→ 会话跨命令的日志。
 *   · debug_tmp_ring_buff —— 裸文本暂存环：无记录头 + 无情覆盖。→ 调试黑匣子。
 *   · exec_log_slice（本件）—— 「切片承载器」：结构化记录 + 【不回绕】 + 【链表】。
 *     亲缘更近 debug_tmp_ring_buff（同为 util/ 下的"写侧薄件"、锁不属本类），
 *     但保留 DmesgRingBuffer_v2 的记录头语义（level / ts / seq / len）。
 *
 * 为什么走链表而非定容环：
 *   本对象只在【内核线程上下文】使用（kshell 非热点），内存分配不是原罪 ——
 *   遂放弃定容环的复杂度，改「每记录一次分配 + 单链追加」：
 *     · 天然【不回绕】→ 信息完整性优先（切片 = 一条命令的完整日志，可判满、可审计）；
 *     · 天然【无容量上限】→ 无需粘性溢出标志（写侧收窄为 reset + print，读侧见下）；
 *     · 代价 = 每条记录一次堆分配（已接受：非热点线程的固有开销）。
 *
 * 线程 / 锁契约（重要）：
 *   · 【单线程 by construction】：一个切片对象只在【拥有它的那一个会话线程】上被
 *     访问（print / reset / 读取）。因此【无锁】——本类不声明、不获取任何锁。
 *   · 【禁止】在任何 IRQ 上下文、或其它线程上触碰切片。要跨线程传递，请先把内容
 *     落进持久层记录，而不是把切片递给别人。
 *
 * 记录序号（seq）—— 与持久层"条目计数继承"：
 *   · 构造 / reset 时由所有者喂入 base_record_count（= 会话持久层当前
 *     soul.accumulate_record_count）；此后每条记录 seq = base + 本切片已写条数 + 1。
 *   · 目的：切片内记录与持久层记录共享同一套单调序号，便于前端 / CI 做跨层对齐与
 *     切片间合并；切片自身不维护全局计数（那是持久层的职责）。
 *
 * 对外能力（public = print + 只读遍历）：
 *   · handler 拿到「可打印」(print)；输出前端拿到「整片只读遍历」(record_count/for_each)。
 *   · 为何读接口也 public：kshell 的输出单元是【一次命令运行的完整切片】，前端要能
 *     把整片读走（而非逐行）。读是无害能力——handler 虽也能读，内核代码可信，无碍。
 *   · reset / 生命周期 仍归【所有者】（见 friend），不对外。
 *
 * 内存噪音说明（写给内存 profile 命令的作者）：
 *   每条 print 会做一次堆分配 → 命令与命令之间、乃至同一条命令内都会扰动分配器。
 *   对「瞬时态」内存 profile：请在【调用本切片 print 之前】取快照，或接受"测量窗口
 *   内允许抖动"；切片不做任何补偿（那是上层约定）。
 */
#include <stdint.h>
#include <stddef.h>
#include "util/printk.h"   // klog::level_t（复用内核统一日志级别）

// ════════════════════════════════════════════════════════════════
// 记录只读视图 exec_log_record —— 遍历（for_each）交给前端时的形态，不暴露内部节点。
// （原挂在 kshell_v2.h 的 kshell_v2_record，随"整片输出"设计下放至此。）
// ════════════════════════════════════════════════════════════════
struct exec_log_record
{
    uint32_t    seq;    // 会话内全局单调序号（与持久层同口径）
    uint64_t    ts_us;  // 记录时间戳（微秒；0 = 无时基）
    uint16_t    len;    // body 字节数
    uint8_t     level;  // klog::level_t
    const char* body;   // 正文字节（不保证 NUL 结尾；按 len 读）
};

class exec_log_slice
{
public:
    // ── 唯一对外的「功能」接口：追加一条业务日志记录 ──
    //   level : 复用内核日志级别（INFO / NOTICE / WARNING / ERROR / FATAL）
    //   fmt   : printf 风格格式串（核心为 klog::vprintkv2；不支持 %f）
    //   契约  : 仅可在【本切片的会话线程】调用；不取锁；不回绕；无上限。
    //   注：成员函数的 format 属性把隐式 this 记为第 1 参数 → (3,4)（自由函数才是 (2,3)）。
    void print(klog::level_t level, const char* fmt, ...)
        __attribute__((format(printf, 3, 4)));

    // ══ 读侧（输出前端用）：整片只读遍历 —— 一次命令运行 = 一个原子输出单元 ══
    //   body 指向节点内联内存，仅在【本次遍历期间】有效 —— 当场消费，别持有。
    size_t record_count() const;
    void   for_each(void (*visit)(const exec_log_record* rec, void* ud), void* ud) const;

private:
    // ── 记录节点：单链 + 内联变长 body ──
    // 【为何用变长尾(FAM)而非 char* 指针】（防后人"顺手改成指针"）：
    //   · 变长尾：一次 operator new(sizeof(node)+len) 头体同块；读一条记录只碰一条
    //     cache line；body 不会被浅拷贝带走 → 无别名 / 无二次释放坑。
    //   · char* 指针：头体两次分配 + 两处堆元数据（加倍内存噪音/碎片）；每读一条多一次
    //     指针追逐；浅拷贝即两 node 共享 body → 双重释放。
    //   本对象只在非热点内核线程使用，"每记录一次分配"已接受，但没必要翻倍成两次。
    //   注：C++ 标准无 FAM，`body[]` 是 GCC/Clang 扩展（项目未开 -pedantic，无碍）。
    //   故不能 `new node`，须裸 `operator new(sizeof(node)+len)` + 手工填字段。
    //   字段序刻意把 8B 的 ts_us 前置，令 sizeof(node)=24B（否则尾部多 8B padding）。
    struct node
    {
        node*    next;        // 单链后继
        uint64_t ts_us;       // 记录时间戳（微秒；now_ts_us()，0 = 无时基）
        uint32_t record_seq;  // 会话内全局单调序号（= base + 已写条数 + 1）
        uint16_t len;         // body 字节数（不含结尾 NUL）
        uint8_t  level;       // klog::level_t
        uint8_t  _rsv;        // 对齐保留
        char     body[];      // 变长正文字节
    };

    node*    head_;      // 链首（无记录则 nullptr）
    node*    tail_;      // 链尾（便于 O(1) 追加）
    uint32_t count_;     // 本切片已写记录数
    uint64_t seq_base_;  // 运行前继承的条目计数（seq 起点）

    // ── 以下全部归【所有者】；对外一律不可见 ──
    // 所有者 = kshell_v2（纯静态核心，见 util/kshell_v2.h）。
    friend class kshell_v2;
    // 宿主发烟测试以同名"会话驱动"类扮演所有者（仅测试用，无生产实现）。
    friend class kshell_v2_session;

    exec_log_slice();
    ~exec_log_slice();
    exec_log_slice(const exec_log_slice&)            = delete;
    exec_log_slice& operator=(const exec_log_slice&) = delete;

    // 每次命令执行前调用：清空链表（释放全部节点）、以持久层条目计数为 seq 基准。
    void reset(uint64_t base_record_count);

    // 只读游走（仅所有者 / 持久层提交用）：链首节点。
    const node* head() const { return head_; }
};
