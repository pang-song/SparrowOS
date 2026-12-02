#pragma once
/**
 * net_device.h — 以太网设备的纯虚接口（e1000e / r8169 共用，SpDB 操作面）
 *
 * 定位
 * ----
 *   `src/net/spdb/` 及其它协议前端只依赖本文件，不依赖任何具体网卡驱动。
 *   驱动（`e1000e_device_v1_t` / `r8169_device_v1_t`）实现本接口，
 *   由装配层（kshell / boot 配置 / 将来的网络栈）决定把哪个实例交给前端。
 *
 * 为什么是纯虚类
 * --------------
 *   两个驱动的寄存器、描述符、中断模型完全不同（e1000e 有 DD/RDT，
 *   r8169 是 DescOwn/逐格交还），但**数据面契约相同**：
 *     收：硬件环 → 帧级校验 → 14 B 分类 → 外部 sink 回调（ISR 上下文）；
 *     发：一批线性帧 → 一个完成 handle → 阻塞等完成。
 *   把这条缝定成纯虚接口，SpDB 就不需要 `#ifdef` 或 `dynamic_cast`
 *   （本内核也禁用 RTTI）。
 *
 * 对象生命周期与存放
 * ----------------
 *   · **没有虚析构**：所有驱动实例都是静态存储、永不 `delete`。
 *     虚析构会让 GCC 生成 deleting destructor 并引用 `operator delete`，
 *     而本内核 `-nostdlib` 不提供该符号（链接期未定义）。
 *   · 驱动对象仍必须 placement new 构造（禁止全局 C++ 构造函数）；
 *     基类无数据成员，vptr 由派生类构造函数写入。
 *   · 接口指针只能指向**已经 online / 已 ready** 的实例；本接口不负责
 *     上电（e1000e 的 `probe()` 与 r8169 的 `online(fw)` 参数不同，
 *     固件/BDF 的决策属于装配层，不属于协议前端）。
 *
 * 上下文纪律（所有实现都必须遵守）
 * ------------------------------
 *   · `rx_sink_ops::deliver` 在 **ISR（IF=0）** 执行：禁止分配 / 阻塞 /
 *     睡眠 / 打印；只允许取前端自己的叶锁、拷贝、推游标、取走一个
 *     `task*`，**出锁后**再 `bq_flush_pending`。
 *   · `send_frame_async` / `tx_wait_on` / `rx_start` / `rx_stop` 是线程
 *     上下文接口（可睡眠），禁止在 ISR / panic 路径调用。
 */
#include <stdint.h>

#include "abi/src_loc.h"          // loc_code_t / SRC_LOC()
#include "memory/memory_base.h"   // phyaddr_t

namespace net {

/// 链路状态。数值 0 = 未知，便于零初始化。
enum class link_state_t : uint8_t {
    unknown = 0,
    down,
    up,
};

/**
 * 五类 EtherType（两驱动共用）。
 * VLAN 一律剥到内层再归类；`other` 是兜底桶，不是错误。
 */
enum class rx_class_t : uint8_t {
    arp = 0,
    ipv4,
    ipv6,
    spdb,
    other,
    count,      ///< = other + 1，仅用于数组尺寸
};

/// 分类桶数量（`unhandled[]` 的长度来源，不写魔法数）。
inline constexpr uint32_t kRxClassCount = static_cast<uint32_t>(rx_class_t::count);

/**
 * 一帧的只读视图。
 *   · `data` 从 14 B 以太头起，**不含** FCS；
 *   · VLAN tag 留在帧内，`flags` bit0 表示有标签，`ethertype` 已剥到内层；
 *   · `data` **只在 deliver 回调期间有效**：回调返回后驱动立刻交还
 *     描述符，下一帧随时可能覆盖同一块 DMA 缓冲；要留存必须自己拷。
 */
struct rx_frame_view_t {
    const uint8_t* data;      ///< 14 B 以太头起；回调返回后失效
    uint16_t       len;       ///< 不含 FCS
    uint16_t       ethertype; ///< VLAN 已剥到内层
    uint16_t       vlan_tci;  ///< 有标签时有效
    uint8_t        flags;     ///< bit0 = 有 VLAN
};

/// `deliver` 返回值：本次投递真的取走并唤醒了前端等待者。
/// 驱动见到它就把 `TOKEN_FLAG_MASK_TOKEN_SCHEDULE` 并进 ISR 返回值。
inline constexpr uint32_t kRxSinkWoke = 1u << 0;

/// 单类别单消费者。要多消费者就在 deliver 内部再分发，驱动不管。
struct rx_sink_ops {
    /// 投递一帧（ISR 上下文）。返回 `kRxSinkWoke` 表示唤醒了消费者。
    uint32_t (*deliver)(void* ctx, const rx_frame_view_t* f);
    /// `rx_stop()` 时调用：叫醒本前端所有等待者（可为 nullptr）。
    void (*quiesce)(void* ctx);
};

/**
 * 一帧的物理视图（TX 提交）。缓冲归调用方：驱动不复制、不分配、
 * 不回收帧内存，调用方必须保证这段物理内存在批次完成前不被复用。
 */
struct frame_descriptor_t {
    phyaddr_t frame_base;   ///< 从 14 B 以太头开始的**物理**地址
    uint16_t  len;          ///< 含 14 B 头、**不含** FCS
};

/**
 * 以太网设备接口。
 *
 * 分工：
 *   · 上电 / 下电（probe / online）、寄存器诊断、PHY、固件 —— 驱动私有，
 *     不进本接口；
 *   · 收（sink 注册 + 生命周期）、发（异步提交 + 完成等待）、身份与链路
 *     —— 本接口，协议前端只看这些。
 */
class device {
public:
    device() = default;
    device(const device&) = delete;
    device& operator=(const device&) = delete;

    // 无虚析构，理由见文件头。

    // ── 身份 / 观测 ─────────────────────────────────────────────
    /// 驱动的短名（`"e1000e"` / `"r8169"`）：日志与诊断用，不参与判据。
    virtual const char* name() const = 0;

    /// 数据面是否全开（TX + RX）。`false` 时所有数据面调用都应被拒绝。
    virtual bool ready() const = 0;

    /// 站 MAC（6 字节）。返回 false = 缓存尚无效（还没成功 online）。
    virtual bool station_mac(uint8_t out[6]) const = 0;

    virtual bool   link_up() const = 0;
    virtual uint32_t link_speed_mbps() const = 0;
    virtual bool   link_full_duplex() const = 0;

    // ── RX ──────────────────────────────────────────────────────
    /**
     * 建 RX 环并开 RX 中断。已 ready 时幂等返回 0。
     * 线程上下文、允许睡眠；失败返回 `SRC_LOC()`。
     */
    virtual loc_code_t rx_start() = 0;

    /**
     * 停 RX：先断新 DMA → 摘 RX 掩码 → 有界等 in-flight ISR →
     * 等 in-flight DMA → 逐 sink `quiesce()`（**拆环之前**叫醒消费者）
     * → 释放环。幂等；未 start 时返回 0。
     */
    virtual loc_code_t rx_stop() = 0;

    virtual bool rx_ready() const = 0;

    /**
     * 注册某类 EtherType 的 sink（线程上下文）。
     *
     * 允许 RX 运行期注册/注销：驱动保证 `deliver` 与注册/注销在同一把
     * sink 锁内串行，**注销返回后没有在飞 `deliver` 还拿着该 ctx**。
     * 前端必须先把消费者建好再注册，先注销再释放 ctx。
     * 同一类别重复注册相同 (ops, ctx) 幂等成功，不同则失败。
     */
    virtual loc_code_t rx_sink_register(rx_class_t cls,
                                        const rx_sink_ops* ops,
                                        void* ctx) = 0;
    virtual loc_code_t rx_sink_unregister(rx_class_t cls) = 0;

    // ── TX ──────────────────────────────────────────────────────
    /**
     * 把 N 帧从前到后倾倒到 TX 环，写完门铃立即返回；
     * 整批 handle 写入 `*out_wait_token`（编码由驱动定义）。
     *
     * 前置检查失败（未 ready / 参数非法 / 环满）返回 `SRC_LOC()`，
     * 环与 `*out_wait_token` 保持不变；成功返回 0 之后才可等待。
     */
    virtual loc_code_t send_frame_async(frame_descriptor_t* desc_arr,
                                        uint16_t descs_count,
                                        uint64_t* out_wait_token) = 0;

    /**
     * 等待 handle 对应的批次完成。真阻塞（无超时出口）：
     *   返回 0       = 已完成；
     *   返回 SRC_LOC = 参数非法，或 phase 已离开 ready（说明被 offline
     *                  放弃，不是成功）。
     */
    virtual loc_code_t tx_wait_on(uint64_t wait_token) = 0;

    /// 当前可用 TX 槽数（已扣掉留空那一个）。诊断用。
    virtual uint16_t tx_free_slots() = 0;
};

}  // namespace net
