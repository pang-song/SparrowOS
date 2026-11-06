#pragma once
/**
 * nvme_gendisk.h — NVMe namespace 的 kblk::gendisk 实现
 *
 * 定位
 * ═════════════════════════════════════════════════════════════════════════
 * 块层（src/block/）只知道「gendisk + 三驱动原语」；本类是这三原语在 NVMe
 * 上的落地：把 bio 的片翻译成 SQ 命令，并把队列身份编码进 piece::cid。
 *
 * 与旧路径的关系
 * ═════════════════════════════════════════════════════════════════════════
 * NVMe_Controller::NSs（BlockDevice*，旧 POD + 同步 wrapper）**原样保留**，
 * 本类与之并存、互不引用：
 *   · 旧路径：NVMe_Controller::read/write → cmd_submit_and_process（同步等一条）
 *   · 新路径：kblk::gendisk::submit/wait → 本类三原语（批量、非阻塞投递）
 * 迁移完成后才谈删旧 POD（见 block_device.hpp 文件头）。
 *
 * cid 约定（必须与 NVMe_surface.h 的 cid_invalid 共存）
 * ═════════════════════════════════════════════════════════════════════════
 *   piece::cid = (qid << 16) | slot
 *   qid  < 2^16（sq_count = 核数+1），slot < 256（DEFAULT_IO_SQ_ENTRY_COUNT）
 * kblk::CID_INVALID = 0xFFFFFFFF 与本约定不冲突（slot 取不到 0xFFFF）。
 *
 * PRP 生命周期
 * ═════════════════════════════════════════════════════════════════════════
 * 一条片的 PRP List 必须活到设备可能读到它为止，即「已投出 → 结案」。
 * 因此根记录不放在本对象、也不放在栈上，而是落在提交队列结构里
 * （sq_complex_t::prp_of_slot[slot]），按槽号索引；try_queue_one 存入、
 * try_reap 取出并 destroy。提交失败（队列满）时 PRP 在本地立刻销毁。
 *
 * limits / 容量
 * ═════════════════════════════════════════════════════════════════════════
 * 由控制器在 Identify 之后调用 configure() 一次性填好；本类不猜设备能力。
 */
#include "block_device.hpp"
#include <arch/x86_64/core_hardwares/NVMe/NVMe_surface.h>

class NVMe_gendisk final : public kblk::gendisk {
public:
    NVMe_gendisk() = default;

    /**
     * Identify 完成后由控制器调用（每 namespace 一次）。
     *
     * @param ctrl              所属控制器（非空）
     * @param nsid              1-based namespace id
     * @param ctrl_index        控制器序号，仅用于 name()
     * @param logical_block_size namespace 的 LBA 字节数（Identify NS FLBAS→LBAF）
     * @param mps_shift         CC.MPS 固化后的移位（dma_alignment = 1 << mps_shift）
     * @param max_hw_bytes      单命令字节上限（已折叠 MDTS 与 16-bit NLB）
     * @param max_inflight      单 SQ 深度（诊断用）
     * @param flush_supported   Identify Controller VWC
     * @param discard_supported Identify Controller ONCS.DSM
     * @param wz_supported      Identify Controller ONCS.Write Zeroes
     * @param capacity_lbas     nsze（LBA 单位，权威契约值）
     */
    void configure(NVMe_Controller* ctrl, uint32_t nsid, uint32_t ctrl_index,
                   uint32_t logical_block_size, uint32_t mps_shift,
                   uint64_t max_hw_bytes, uint32_t max_inflight,
                   bool flush_supported, bool discard_supported,
                   bool wz_supported, uint64_t capacity_lbas);

    // ── gendisk 描述面 ────────────────────────────────────────────────────
    const char* name() const override { return name_; }
    const kblk::limits& get_limits() const override { return lim_; }
    uint64_t capacity_lbas() const override { return capacity_; }

protected:
    // ── 驱动三原语（实现在 nvme_gendisk_queue.cpp / nvme_gendisk_reap.cpp）──
    kblk::issue_result try_queue_one(kblk::bio& b, kblk::piece& p) override;
    bool try_reap(kblk::bio& b, kblk::piece& p) override;
    void wait_one(kblk::bio& b, uint32_t cid) override;

private:
    /// 本片走哪条提交队列：按「当前核的 qid」算，不持有队列身份。
    /// 线程跨核迁移会让同一 bio 的片散到不同 SQ —— 块层记账不依赖队列身份。
    uint16_t pick_qid() const;

    NVMe_Controller* ctrl_ = nullptr;
    uint32_t nsid_ = 0;
    uint32_t mps_shift_ = 12;
    kblk::limits lim_{};
    uint64_t capacity_ = 0;
    /// 固定存储：block_device::name() 只存指针，不给它指向会搬家/回收的串。
    /// 容量按最坏情况取："nvme" + cntlid(10 位) + 'n' + nsid(10 位) + NUL = 26。
    char name_[32]{};
};
