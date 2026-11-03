#pragma once
/**
 * block_device.h — init.elf / panic.elf 世界的“块设备纯接口类”
 *
 * 定位：
 *   · 与 kernel 侧 `src/include/block_device.h`（C 结构体 + ops 函数指针）**互不相干**，
 *     两者不共享 ABI，也不互相包含。
 *   · 本接口只服务“一次性顺序执行”的早期世界：同步、阻塞、无回调、无异步、无线程。
 *   · RavenFS fork 的 init_blk / panic_nvme 后端最终把 io 回调绑到本接口的实现上。
 *
 * 纪律：
 *   · 所有方法必须在调用线程内同步完成；返回即表示本次 I/O 已经结束。
 *   · 不提供中断、完成队列、事件回调、异步提交等任何并发语义。
 *   · 调用方必须自行串行化（init.elf / panic.elf 天然单线程）。
 *
 * 数据地址契约（read / write 的 pa 参数）：
 *   · pa 是**物理地址**，即设备 DMA 直接看到的地址，不是虚拟地址。
 *     驱动内部不做 VA→PA 翻译；调用方自己准备「已知 PA 的物理连续缓冲」
 *     再传进来（init_v4 非恒等：物理页由 page_allocator_v2 分配，
 *     CPU 侧经 PHYACC_VA 窗口读写；panic.elf 走恒等窗时 VA == PA）。
 *   · 数据区必须**物理连续**，起点按 dma_alignment() 对齐，长度
 *     （count * logical_block_size()）必须是 dma_alignment() 的整数倍；
 *     不满足时实现返回 status::bad_param，绝不静默降级。
 *   · 数据区容量至少为 count * logical_block_size() 字节。
 *   · **地址合法性 = 调用方责任**。驱动不校验 pa 是否落在 RAM、是否与
 *     MMIO / 设备寄存器窗口重叠、是否已映射。传错地址是 UB：设备 DMA 会
 *     直接打穿那块物理地址。驱动不兜底、不返回 bad_param、不做 bounce buffer。
 *
 * 传输长度契约：
 *   · read / write 单次调用**没有长度上限**，count 为 64 位逻辑块数；
 *   · 实现内部按设备单命令上限分片（NVMe 按 MDTS 与 PRP 容量现场计算，
 *     见 controller::max_io_bytes()），逐片同步提交；调用方不需要、也不应该
 *     按上限自行切分；
 *   · 分片按 LBA 升序、严格串行（单命令在飞），不重排、不并发；
 *   · count == 0 是合法空操作：返回 ok，不产生任何设备命令。
 *
 * 失败语义：
 *   · 先检查整段 LBA 范围（lba + count 是否越过 block_count()），越界返回
 *     out_of_range，此时一个块都没动；
 *   · 分片执行到第 k 片失败 → 立即停止并返回该片的错误；此时
 *     [lba, lba + 已完成块数) 可能已经生效，**不回滚**（设备没有事务语义）；
 *   · 需要「全有或全无」的调用方自行重试整个区间（覆盖写天然幂等）。
 */
#include <stdint.h>

namespace blk {

/**
 * 块设备操作的通用结果。
 *
 * 设计取向：
 *   · 不依赖 KURD / SRC_LOC —— 本头文件要能被 panic.elf、init.elf、宿主侧同时包含；
 *   · code 表达“调用方该怎么做”，detail 保留设备原生状态供日志/取证；
 *   · stage 由驱动自定义，用于把“初始化第几步失败”带回去（NVMe 填 init_stage）。
 */
enum class status : uint8_t {
    ok = 0,
    unsupported,    ///< 设备/命名空间不支持该操作
    bad_param,      ///< 参数非法（地址未按 dma_alignment 对齐、长度非整数倍）
    out_of_range,   ///< LBA 超出设备容量
    timeout,        ///< 命令在超时窗口内没有完成
    io_error,       ///< 设备返回了非成功状态（detail = 原生状态码）
    device_fault,   ///< 控制器级故障（CSTS.CFS / 未就绪 / 状态机非法）
    no_resource,    ///< 主机侧资源不足（DMA 页 / PRP 容量）
    bad_crc,        ///< 盘上结构自校验失败（GPT 头/项数组的 CRC32 不匹配）
    not_ready,      ///< 设备尚未初始化完成
    not_found,      ///< 找不到目标对象（控制器 / 命名空间）
    busy,           ///< 有未完成的操作（本驱动为单命令在飞，重复初始化会返回它）
    internal,       ///< 驱动内部不变量被破坏
};

inline const char* status_name(status s)
{
    switch (s) {
    case status::ok:           return "ok";
    case status::unsupported:  return "unsupported";
    case status::bad_param:    return "bad_param";
    case status::out_of_range: return "out_of_range";
    case status::timeout:      return "timeout";
    case status::io_error:     return "io_error";
    case status::device_fault: return "device_fault";
    case status::no_resource:  return "no_resource";
    case status::bad_crc:      return "bad_crc";
    case status::not_ready:    return "not_ready";
    case status::not_found:    return "not_found";
    case status::busy:         return "busy";
    case status::internal:     return "internal";
    }
    return "unknown";
}

struct result {
    status   code = status::ok;
    uint8_t  stage = 0;    ///< 驱动自定义阶段号（NVMe: init_stage）
    uint16_t detail = 0;   ///< 设备原生状态（NVMe: 15-bit 完成状态字段）

    constexpr result() = default;
    constexpr result(status c) : code(c) {}
    constexpr result(status c, uint16_t d, uint8_t st = 0)
        : code(c), stage(st), detail(d) {}

    constexpr bool ok() const { return code == status::ok; }
    constexpr explicit operator bool() const { return ok(); }
};

/**
 * 设备视图的种类。
 *
 * 存在理由只有一个：`blk::partition_device` 的父设备必须是**真实设备**，
 * 不能是另一个分区视图。禁 RTTI（CONSTITUTION §3.4），所以不能用
 * dynamic_cast 判断；用一条非纯虚函数返回种类，既有实现（namespace_device、
 * 宿主 fake_device）不需要改一行代码。
 */
enum class device_kind : uint8_t {
    whole = 0,      ///< 真实设备（NVMe namespace / 宿主 fake）
    partition = 1,  ///< 某个真实设备上的分区视图
};

/**
 * 块设备纯接口。
 *
 * 生命周期：
 *   · 具体对象由驱动持有（例如 nvme::namespace_device 是 nvme::controller 的成员），
 *     调用方只拿 blk::device*；
 *   · 驱动拆除后指针立即失效，调用方不得缓存跨 shutdown 的指针。
 *
 * 注意：本类有虚析构，因此具体对象**不得作为全局/静态对象**构造
 *       （freestanding 下全局 C++ 构造函数顺序未定义）。请在 init_main /
 *       panic 流程内用栈对象或 placement new 构造。
 */
class device {
public:
    virtual ~device() = default;

    /// 供日志/取证的可读名字（如 "nvme0n1"），生命周期与设备对象一致。
    virtual const char* name() const = 0;

    /// 视图种类。默认 whole：既有实现不写这一条也保持“真实设备”语义。
    virtual device_kind kind() const { return device_kind::whole; }

    virtual uint32_t logical_block_size() const = 0;
    virtual uint64_t block_count() const = 0;

    /// DMA 颗粒度（字节，2 的幂，NVMe 为 MPS，通常 4096）。
    /// 数据区起点必须按它对齐，传输长度必须是它的整数倍。
    virtual uint32_t dma_alignment() const = 0;

    /// 单条设备命令的字节上限（诊断/取证用）。
    /// 仅描述实现内部的分片粒度，**不是本接口的调用上限**：
    /// read/write 传多长都行，切分由实现完成。
    virtual uint64_t max_transfer_bytes() const = 0;

    virtual bool flush_supported() const = 0;
    virtual bool discard_supported() const = 0;

    /// 读 count 个逻辑块到物理地址 pa。count 无上限，内部自行分片。
    virtual result read(uint64_t lba, uint64_t count, uint64_t pa) = 0;

    /// 从物理地址 pa 写 count 个逻辑块。count 无上限，内部自行分片。
    virtual result write(uint64_t lba, uint64_t count, uint64_t pa) = 0;

    /// 把此前所有 write 刷到非易失介质（NVMe: Flush）。返回 ok 即为持久化完成。
    virtual result flush() = 0;

    /// 可选操作：不支持时返回 status::unsupported。
    /// 与 read/write 一样不限长度，内部按同样粒度分片。
    virtual result discard(uint64_t lba, uint64_t count) = 0;
    virtual result write_zeroes(uint64_t lba, uint64_t count) = 0;
};

} // namespace blk
