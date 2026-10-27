#pragma once
/**
 * nvme_controller.h — 平台中立 NVMe 控制器（init.elf / panic.elf 专用）
 *
 * ════════════════════════════════════════════════════════════════
 * 一句话
 * ════════════════════════════════════════════════════════════════
 * 面向“一次性顺序执行环境”的同步 NVMe 驱动：
 *   · 无中断、无 MSI-X、无异步提交、无线程、无锁；
 *   · Admin 队列一对（SQ/CQ 各 2 条目）；
 *   · I/O 队列一对（SQ/CQ 各 2 条目，qid = 1）；
 *   · 任一时刻每对队列最多 1 条命令在飞，提交后轮询完成。
 *
 * ════════════════════════════════════════════════════════════════
 * 复用边界
 * ════════════════════════════════════════════════════════════════
 * 复用：
 *   `arch/x86_64/core_hardwares/NVMe/base.h`            硬件寄存器/命令/状态契约
 *   `arch/x86_64/core_hardwares/NVMe/Identify_structues.h` Identify 数据结构
 *
 * 不参考、不复用：
 *   `NVMe_surface.h` 的 NVMe_Controller（线程上下文运行时：锁、block_queue、
 *   MSI-X、每 CPU 队列、并行初始化）。
 *
 * ════════════════════════════════════════════════════════════════
 * 生命周期（显式两段式，禁止全局对象）
 * ════════════════════════════════════════════════════════════════
 *   nvme::controller ctrl;                       // 栈 / placement new
 *   blk::result r = ctrl.init(platform, dev);    // 失败时自动回滚全部主机资源
 *   ...
 *   blk::device* disk = ctrl.block_device_at(0); // 交给 RavenFS init_blk 后端
 *   ...
 *   ctrl.shutdown();                             // 显式拆除
 *
 *  · 全局/静态对象会触发 freestanding 下的全局 C++ 构造（vptr/NSDMI），
 *    本项目禁止，故 controller 与 namespace_device 都必须在运行时构造。
 *  · init() 失败返回带 stage 的 blk::result，且保证不泄漏 DMA / 映射。
 *  · shutdown() 幂等；可在 init 失败后再次调用。
 *
 * ════════════════════════════════════════════════════════════════
 * 平台边界
 * ════════════════════════════════════════════════════════════════
 *   · PCIe 枚举 / ECAM / BAR 尺寸与 PA：平台层职责，驱动只消费
 *     pci_device_info（不做破坏性 BAR 探测）。
 *   · 控制器寄存器布局直接使用 `NVMe::head_regs_t`（base.h），
 *     驱动不再维护任何私有寄存器偏移表。
 *   · BAR0 映射、DMA 分配、VA→PA、时间、日志：全部经 nvme::platform。
 *   · 驱动不包含任何 PCIe 总线扫描代码。
 *
 * ════════════════════════════════════════════════════════════════
 * I/O 数据地址契约
 * ════════════════════════════════════════════════════════════════
 *   · namespace_device::read/write 收的是**物理地址**（uint64_t pa），
 *     不是虚拟地址；驱动不提供任何 VA→PA 翻译，调用方自己准备
 *     已知 PA 的物理连续缓冲（page_allocator_v2 + PHYACC_VA）；
 *   · 物理连续，起点按 MPS 对齐，长度按 MPS 取整（4K MPS 时即 4K 对齐）；
 *   · 地址合法性（是否 RAM / 是否撞 MMIO / 是否映射）由调用方负责，
 *     驱动不校验，错地址是 UB；
 *   · 单次调用长度**无上限**：namespace_device 按 max_io_bytes()
 *     （min(MDTS, PRP 容量)）分片，逐片同步提交，调用方不用切分；
 *   · 分片串行、LBA 升序；某片失败即返回，已完成分片不回滚；
 *   · 不做 bounce buffer：对齐/长度不满足契约直接返回 status::bad_param。
 */
#include <stdint.h>
#include "arch/x86_64/core_hardwares/NVMe/base.h"
#include "arch/x86_64/core_hardwares/NVMe/Identify_structues.h"
#include "init/core_hardwares/block_device.h"
#include "init/core_hardwares/nvme/nvme_hw_contract.h"
#include "init/core_hardwares/nvme/nvme_platform.h"
#include "init/core_hardwares/nvme/nvme_prp.h"

namespace nvme {

// 一个控制器最多暴露多少个命名空间对象。
// panic/init 场景通常只有 1 个；16 足够覆盖常见开发机，且内存占用固定。
inline constexpr uint32_t MAX_NAMESPACES = 16;

// 命令超时（微秒）。
// Admin 命令用于 bring-up；I/O 命令给 panic 场景留更宽裕的余量。
inline constexpr uint32_t ADMIN_COMMAND_TIMEOUT_US = 5'000'000;
inline constexpr uint32_t IO_COMMAND_TIMEOUT_US    = 30'000'000;

// CAP.TO == 0 时的控制器就绪等待兜底值（规范建议 500ms 起步，这里取 5s）。
inline constexpr uint64_t READY_TIMEOUT_FALLBACK_US = 5'000'000;

/// init() 失败时回填到 blk::result.stage，便于日志定位。
enum class init_stage : uint8_t {
    none = 0,
    pci_enable,
    bar_map,
    controller_reset,
    controller_config,
    admin_queues,
    controller_enable,
    identify_controller,
    io_queues,
    identify_namespaces,
    ready,
};

/// 便于日志/取证的可读身份（从 Identify Controller 拷贝并去尾空格）。
struct controller_identity {
    uint16_t vid = 0;
    uint16_t ssvid = 0;
    uint16_t cntlid = 0;
    uint32_t version = 0;
    char serial[21] = {};
    char model[41] = {};
    char firmware[9] = {};
};

class controller;

/**
 * 一个 NVMe Namespace 的块设备视图。
 *
 * 对象由 controller 内嵌持有；bind() 只在 bring-up 阶段调用一次。
 * 所有 I/O 都委托给 controller，并保持“同步、单命令在飞”。
 */
class namespace_device final : public blk::device {
public:
    namespace_device() = default;

    // ── blk::device ──────────────────────────────────────────
    const char* name() const override { return name_; }
    uint32_t logical_block_size() const override { return sector_size_; }
    uint64_t block_count() const override { return sector_count_; }
    uint32_t dma_alignment() const override { return dma_alignment_; }
    uint64_t max_transfer_bytes() const override { return max_transfer_bytes_; }
    bool flush_supported() const override { return true; }
    bool discard_supported() const override { return discard_supported_; }

    blk::result read(uint64_t lba, uint64_t count, uint64_t pa) override;
    blk::result write(uint64_t lba, uint64_t count, uint64_t pa) override;
    blk::result flush() override;
    blk::result discard(uint64_t lba, uint64_t count) override;
    blk::result write_zeroes(uint64_t lba, uint64_t count) override;

    uint32_t nsid() const { return nsid_; }

private:
    friend class controller;

    void bind(controller* owner, uint32_t nsid,
              uint32_t sector_size, uint64_t sector_count,
              uint64_t max_transfer_bytes, uint32_t dma_alignment,
              bool discard_supported, bool write_zeroes_supported,
              const char* name)
    {
        owner_ = owner;
        nsid_ = nsid;
        sector_size_ = sector_size;
        sector_count_ = sector_count;
        max_transfer_bytes_ = max_transfer_bytes;
        dma_alignment_ = dma_alignment;
        discard_supported_ = discard_supported;
        write_zeroes_supported_ = write_zeroes_supported;

        uint32_t i = 0;
        if (name != nullptr) {
            for (; name[i] != '\0' && (i + 1u) < (uint32_t)sizeof(name_); ++i) {
                name_[i] = name[i];
            }
        }
        name_[i] = '\0';
    }

    controller* owner_ = nullptr;
    uint32_t nsid_ = 0;
    uint32_t sector_size_ = 0;
    uint64_t sector_count_ = 0;
    uint64_t max_transfer_bytes_ = 0;
    uint32_t dma_alignment_ = 0;
    bool discard_supported_ = false;
    bool write_zeroes_supported_ = false;
    char name_[16] = {};
};

/**
 * NVMe 控制器。
 *
 * 状态机：
 *   CTRL_UNINIT --init()--> CTRL_ENABLING --> CTRL_READY
 *        ^                      |                 |
 *        |                      +--> CTRL_FAULT   |
 *        +--------shutdown()---------------------+
 *
 * 不变量：
 *   · ready() 为真时，admin_/io_ 两对队列、scratch_、prp_list_ 都已就绪；
 *   · 任一时刻每对队列只有 1 条命令在飞；
 *   · 所有 DMA / MMIO 资源只在 init() 内获取，在 shutdown() 内释放。
 */
class controller {
public:
    controller() = default;
    ~controller() = default;

    controller(const controller&) = delete;
    controller& operator=(const controller&) = delete;

    /**
     * 绑定平台与设备并完成 bring-up。
     *
     * @param host          平台服务（生命周期必须长于 controller）
     * @param device        平台已定位的 NVMe 设备（ECAM + BAR0）
     * @param name          控制器可读名，用于日志与 namespace 命名（如 "nvme0"）
     *
     * 已 READY 时返回 status::busy（调用方需先 shutdown）。
     * 失败时：不留下半建控制器；DMA 与 MMIO 映射全部回滚，state 回 CTRL_UNINIT。
     */
    blk::result init(platform& host, const pci_device_info& device,
                     const char* name = "nvme0");

    /// 对称拆除：删 IO 队列 → 正常关机 → 禁能 → 释放主机资源。幂等。
    blk::result shutdown();

    bool ready() const { return state_ == NVMe::CTRL_READY; }
    NVMe::ctrl_state_t state() const { return state_; }

    const char* name() const { return name_; }
    const controller_identity& identity() const { return identity_; }

    uint32_t namespace_count() const { return namespace_count_; }
    namespace_device* namespace_at(uint32_t index)
    {
        return index < namespace_count_ ? &namespaces_[index] : nullptr;
    }
    namespace_device* find_namespace(uint32_t nsid)
    {
        for (uint32_t i = 0; i < namespace_count_; ++i) {
            if (namespaces_[i].nsid() == nsid) return &namespaces_[i];
        }
        return nullptr;
    }
    blk::device* block_device_at(uint32_t index)
    {
        return namespace_at(index);
    }

    /// 设备页框大小（字节），即 CC.MPS 解码值；也是 I/O 数据区的 DMA 颗粒度。
    uint32_t mps_bytes() const { return 1u << mps_shift_; }

    /// 单条 I/O 命令的数据上限（内部实现细节），init() 完成后才有效（之前为 0）。
    /// 现场计算：min(MDTS 折算值, PRP List 容量)；MDTS=0 时只受 PRP 容量限制。
    /// namespace_device 用它把「不限长度」的上层请求切成单命令能装下的片。
    uint64_t max_io_bytes() const { return max_io_bytes_; }

    /// 最近一次 bring-up 停在哪一步（0 = 尚未开始 / 已成功完成）。
    uint8_t last_stage() const { return last_stage_; }

    // ── 单命令出口（namespace_device 调用；也可用于诊断）──────
    // 这里只处理**一条**命令：blocks 不得超过 NLB 编码上限（65536）与
    // max_io_bytes()/block_bytes；分片是 namespace_device 的职责。
    // block_bytes 是该 namespace 的逻辑块大小；data_pa 是物理地址。
    // 上层必须保证 blocks * block_bytes 是 MPS 的整数倍、data_pa 按 MPS 对齐。
    blk::result read(uint32_t nsid, uint32_t block_bytes,
                     uint64_t lba, uint32_t blocks, uint64_t data_pa);
    blk::result write(uint32_t nsid, uint32_t block_bytes,
                      uint64_t lba, uint32_t blocks, uint64_t data_pa);
    blk::result flush(uint32_t nsid);
    blk::result discard(uint32_t nsid, uint64_t lba, uint32_t blocks);
    blk::result write_zeroes(uint32_t nsid, uint64_t lba, uint32_t blocks);

private:
    /**
     * 一对 SQ/CQ 的最小状态。
     * 2 条目 + 单命令在飞 ⇒ tail/head 只需一个 bit，phase 只需取反。
     */
    struct queue_pair {
        dma_buffer sq{};
        dma_buffer cq{};
        uint16_t qid = 0;
        uint16_t sq_tail = 0;
        uint16_t cq_head = 0;
        bool cq_phase = true;   ///< 期望的 Phase Tag，初始为 1
    };

    // ── bring-up 步骤（按顺序调用，任一步失败由 init() 统一回滚）──
    blk::result enable_pci_device();
    blk::result map_bar();
    blk::result reset_controller();
    blk::result configure_controller();
    blk::result allocate_host_resources();
    blk::result setup_admin_queues();
    blk::result enable_controller();
    blk::result identify_controller();
    blk::result setup_io_queues();
    blk::result identify_namespaces();

    // ── Admin 命令封装 ───────────────────────────────────────
    blk::result admin_identify(uint8_t cns, uint32_t nsid);
    blk::result set_number_of_queues(uint16_t sq_count, uint16_t cq_count);
    blk::result create_io_cq(uint16_t qid, uint16_t entries);
    blk::result create_io_sq(uint16_t qid, uint16_t entries, uint16_t cqid);
    blk::result delete_io_sq(uint16_t qid);
    blk::result delete_io_cq(uint16_t qid);

    // ── 命令提交/完成（同步、轮询）───────────────────────────
    blk::result execute(queue_pair& queue,
                        NVMe::command::submit_command_common& cmd,
                        uint32_t timeout_us,
                        NVMe::command::complete_command_common* cqe_out = nullptr);

    blk::result wait_ready(bool target, uint64_t timeout_us);
    blk::result io_transfer(bool is_write, uint32_t nsid, uint32_t block_bytes,
                            uint64_t lba, uint32_t blocks, uint64_t data_pa);

    void ring_sq_doorbell(const queue_pair& queue);
    void ring_cq_doorbell(const queue_pair& queue);

    void release_host_resources();
    void build_identity(const NVMe::identify_ctrl_t& id);
    void set_name(const char* name);
    void format_namespace_name(char* out, uint32_t capacity, uint32_t nsid) const;

    static blk::result failure(init_stage stage, blk::status code,
                               uint16_t detail = 0)
    {
        return blk::result(code, detail, (uint8_t)stage);
    }

    // ── 外部世界 ─────────────────────────────────────────────
    platform* host_ = nullptr;
    pci_device_info device_{};

    // ── 设备窗口 ─────────────────────────────────────────────
    // 寄存器布局的唯一权威是 base.h 的 NVMe::head_regs_t（BAR0 0x0000-0x0FFF）。
    // doorbells_ 指向 BAR0 + 0x1000，按 uint32_t 索引。
    volatile NVMe::head_regs_t* regs_ = nullptr;
    volatile uint32_t* doorbells_ = nullptr;
    uint64_t bar0_bytes_ = 0;
    uint32_t doorbell_stride_ = 4;
    uint32_t mps_shift_ = 12;              // CC.MPS 固化值（12 => 4 KiB）
    uint64_t mdts_bytes_ = 0;              // 0 表示 MDTS=0（无显式限制）
    uint64_t max_io_bytes_ = 0;            // init 内按 MDTS + PRP 容量现场计算

    // ── 主机侧 DMA 资源 ──────────────────────────────────────
    queue_pair admin_{};
    queue_pair io_{};
    dma_buffer scratch_{};                 ///< 4K Identify / DSM Range 共用页
    dma_buffer prp_list_{};                ///< 单页 PRP List
    prp_builder prp_{};

    // ── 状态与产物 ───────────────────────────────────────────
    NVMe::ctrl_state_t state_ = NVMe::CTRL_UNINIT;
    controller_identity identity_{};
    uint32_t namespace_count_ = 0;
    namespace_device namespaces_[MAX_NAMESPACES]{};
    char name_[16] = {};
    uint8_t last_stage_ = (uint8_t)init_stage::none;
};

} // namespace nvme
