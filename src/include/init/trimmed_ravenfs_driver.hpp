#pragma once
/**
 * trimmed_ravenfs_driver.hpp — init.elf / panic.elf 世界的 RavenFS v2.0 客户端（裁剪版）
 *
 * ════════════════════════════════════════════════════════════════════
 * 外部交互模型
 * ════════════════════════════════════════════════════════════════════
 *   · ravenfs_entity_t = **一个已挂载的卷** + 一张“已打开文件表”。
 *     构造 = 挂载（读 SB → 校验 → 几何 → 位图 → inode 数据面 → root inode）；
 *     析构 = 卸载：**先替所有未 close 的句柄提交 inode（等同 close）**，再尽力
 *     sync。单线程世界，不存在并发持有；dev 是借入，不负责关闭。
 *   · living_file_t = 弱句柄 {fs, d_ino, err}，按值传递。
 *     open 只做一次路径解析，之后所有读写走句柄里的 d_ino，不再碰路径。
 *   · 句柄内持有 `raven_Inode_t disk_data`：open 时读入，read/write/truncate
 *     都改这一份。**全链路不做 inode 缓存，也不做任何元数据缓存**——这份
 *     inode 映像属于句柄本身，不是全局缓存。close 把它写回盘，是正常路径的
 *     唯一提交点；析构对仍未 close 的句柄做同样的兜底提交。
 *   · 表 key = **d_ino**（不是 fd）：同一个 inode 在同一个 entity 内
 *     只能有一个打开句柄；重复 open 返回 -RC_ERR_BUSY。
 *   · 挂载即“全能力”：不区分只读/读写句柄，不做权限检查。
 *   · 场景：单线程、同步、无中断/调度/锁；函数返回即本次 I/O 结束。
 *   · 有堆：内部可以 new/delete（init = init_heap_v3；panic 自带堆）。
 *
 * ════════════════════════════════════════════════════════════════════
 * 实现边界（宪法：参考移植，不复制复用）
 * ════════════════════════════════════════════════════════════════════
 *   · 本头只暴露契约；实现是本仓库自己的 rfs_*。
 *   · 允许复用**盘结构真值头**（disk_struct_v2.0.h / magics.h / rc.hpp）；
 *     参考实现的类、容器、分配器、缓存一律不 include、不链接。
 *
 * ── 实现备忘（不构成公共契约）────────────────────────────────────
 *   · block 分配器 = `blk_group`（god fs_allocator 的 block 组翻译）：
 *     **god best-fit** + 2^align_log2 对齐、软分配允许部分交付、物理尾锚定
 *     认领（occupy_soft）、释放邻接融合 + 重叠幂等。固定 **1 分片**：
 *     cpu_slots = 1、cpu_id = nullptr、min_slice_bits = 一个位图块，
 *     `slice_count() == 1`（trimmed 单线程世界，不做多核分片路由）。
 *   · 位图**全量常驻内存**：mount 一次读入 4K 对齐堆缓冲，块操作只改内存
 *     （位图 + blk_group 区间树两份同步）；只有 `meta_sync()` / umount 才
 *     把位图整幅写回盘面。崩溃窗口因此 = 整个挂载会话（设计方批准：掉电只
 *     泄漏，不双发）。
 *   · 全链路无元数据缓存：inode 只活在句柄里，B+tree 节点按需直读盘。
 *
 * ════════════════════════════════════════════════════════════════════
 * open 语义
 * ════════════════════════════════════════════════════════════════════
 *   · path 是“相对本卷根”的绝对路径，必须以 '/' 开头。
 *   · 已存在 → 打开；不存在 → 在父目录创建 REGULAR。
 *     创建属性固定：uid = gid = 0（root），mode = 0744，link_count = 1。
 *   · 不建目录：路径里的父目录必须已存在（`mkdir()` 走 rfs::dentry_mkdir，
 *     支持根下与一级子目录；v1 不做更深的层级）。
 *   · open 本身不截断；覆盖旧文件请显式 truncate(file, 0)。
 *   · 最终分量是目录 → -RC_ERR_IS_DIR；名字含 '/'、空名、"." / ".." →
 *     -RC_ERR_NAME_INVALID；名字超长 → -RC_ERR_NAME_LEN。
 *     **读/写上限不同**（W7.6）：已存在条目按 ≤552B 完整名查找（>40B 的外置
 *     尾部从目录名字数据面回读，真实 god 卷必需）；不存在的名字要创建时只支持
 *     ≤40B 内联名，41..552B → -RC_ERR_NAME_LEN（名字面分配端未移植）。
 *   · 同一路径/同一 inode 已打开 → -RC_ERR_BUSY。
 *     （若要在 rc.hpp 追加语义更准的 RC_ERR_ALREADY_OPEN，走 append-only。）
 *
 * ════════════════════════════════════════════════════════════════════
 * 错误约定
 * ════════════════════════════════════════════════════════════════════
 *   · 构造的 *res：0 = 挂载成功；正数 = RC_ERR_*（与盘侧结果码同域）。
 *   · 其余方法：0 / 非负字节数 = 成功；负数 = -RC_ERR_*。
 *   · open 失败：living_file_t{fs = nullptr, d_ino = ~0ULL, err = -RC_ERR_*}。
 *
 * ════════════════════════════════════════════════════════════════════
 * 缓冲区契约
 * ════════════════════════════════════════════════════════════════════
 *   · read/write/pread/pwrite 的 buf 是普通 CPU 虚拟地址，不要求物理连续、
 *     不要求设备对齐；内部经 DMA scratch 分片拷贝到 `blk::device` 的 PA 接口。
 *   · 盘面 FS_block 恒 4096B；设备逻辑块 512e/4Kn 由实现按
 *     `world_base_lba × lba_size == 4096` 自行换算。
 */
#include <stdint.h>
#include "core_hardwares/block_device.h"
#include "init/ravenfs/rfs_env.h"
#include "lib/Ktemplats.h"
#include <ravenfs/rc.hpp>
#include <ravenfs/disk_struct_v2.0.h>

struct living_file_t;
namespace rfs { struct mount; }

class ravenfs_entity_t {
public:
    /**
     * 构造 = 挂载。
     *
     * 读 Primary SB → magic / version / crc32 三连验 → 几何推导 →
     * block 位图装载 → inode 数据面装载 → root inode 读取。
     * 失败时对象处于未挂载态，析构安全（不做任何 I/O）。
     *
     * @param dev  借入的块设备；生命周期必须覆盖本对象。
     * @param res  0 = 成功；正数 = RC_ERR_*；可为 nullptr。
     * @param env  环境装配（日志 / 墙钟 / 页框 / 物理窗 / 堆），借入；
     *             生命周期必须覆盖本对象。**必须完整**（rfs_env_complete），
     *             尤其 **heap 不可为空**：块分配器的位图全量常驻内存，mount
     *             在 heap() == nullptr 时直接 RC_ERR_STATE 失败（不再有
     *             operator new 的迁移期路径：那在 init/panic 世界是 panic，
     *             不可回滚）。宿主测试用 tests/host/rfs_host_env.h 注入。
     */
    ravenfs_entity_t(blk::device* dev, int* res, const rfs_env_t* env = nullptr);

    /**
     * 析构 = 卸载。
     * ① 遍历“已打开文件表”，对仍存在的句柄逐个提交 inode（等同 close）；
     * ② 再尽力 sync（位图 → inode 数据面 fr 快照 → SB → dev->flush()）。
     * 单线程世界保证这里没有并发使用者；错误无法上报，需要确认落盘请显式
     * close + sync()。
     */
    ~ravenfs_entity_t();

    ravenfs_entity_t(const ravenfs_entity_t&) = delete;
    ravenfs_entity_t& operator=(const ravenfs_entity_t&) = delete;

    /**
     * 打开或创建。创建只可能创建一个REG_FILE
     * 成功：valid() 为真、err == 0；失败：fs == nullptr、d_ino == ~0ULL、err < 0。
     * 同一 inode 已有打开句柄 → -RC_ERR_BUSY。
     *
     * 新建路径：分配 inode → 写初始 inode（root:root / 0744 / size=0 /
     * data_root=INVALID）→ 插 dentry → 返回句柄。初始 inode 必须在 open 内
     * 落盘（否则 dentry 指向未初始化槽）；之后的更新由 close 提交。
     */
    living_file_t open(const char* path);

    /**
     * 建目录（幂等）：已存在且是目录 → 0；不存在 → 建（根下或一级子目录里，
     * 见 rfs::dentry_mkdir）；同名非目录 → -RC_ERR_STATE。
     *
     * 为什么要它：init 日志落到 `sparrowOS_logs/`，而换盘 / 重新 mkfs 之后
     * 卷上没有这个目录。让 sink「缺了就建」比让宿主先挂载建目录更符合
     * 「一步到位」。
     *
     * @return 0 = 目录就绪；负数 = -RC_ERR_*（失败时盘上无残留，见 dentry_mkdir）
     */
    int mkdir(const char* path);

    /**
     * 崩溃恢复（脏卷）：上次会话缺干净卸载收据时，按 dentry 可达集重建
     * inode 空闲集并落盘；干净卷上直接返回 0（不做 DFS / 不写盘）。
     *
     * 为什么必须显式调用：只有「卷可丢弃 / 可承受恢复成本」的使用者才该做
     * 这件事。当前调用点 = kernel 日志卷（rfs_trimmed 挂载后）；init.elf 与
     * panic.elf 不调用（panic 现场不做全树遍历）。
     *
     * @return 0 = 无需恢复或恢复成功；负数 = -RC_ERR_*（调用方应放弃挂载，
     *         不要继续在未修复的 fr 上创建文件）
     */
    int recover_dirty_inode_free_set();

    /**
     * 关闭：把句柄里的 inode（size / data_root / inline_data …）写回盘，
     * 再从“已打开文件表”摘除该 d_ino。这是正常路径下文件 inode 的提交点。
     * 数据块与 extent 树节点在 write/pwrite/truncate/punch_hole 内部已经落盘；
     * 未 close 的句柄由 entity 析构统一替它们提交（单线程，无并发）。
     * 关闭后的句柄再使用返回 -RC_ERR_STATE。
     */
    int close(living_file_t file);

    /** 顺序读写：推进 cursor；成功返回实际字节数（EOF 短读），失败负数。 */
    int64_t read(living_file_t file, void* buf, uint64_t len);
    int64_t write(living_file_t file, const void* buf, uint64_t len);

    /** 定位读写：不动 cursor。 */
    int64_t pread(living_file_t file, void* buf, uint64_t len, uint64_t offset);
    int64_t pwrite(living_file_t file, const void* buf, uint64_t len, uint64_t offset);

    /**
     * 打洞：[offset, offset + len) 变为空洞（读为零、归还物理块）。
     * 越过 EOF 的部分自动裁剪；部分块按字节处理（RMW）。
     */
    int punch_hole(living_file_t file, uint64_t offset, uint64_t len);

    /**
     * 改大小：扩容在 extent 态只推进 size（空洞），inline/direct 态零垫底；
     * 缩容释放尾部块，必要时回落 direct / inline。
     */
    int truncate(living_file_t file, uint64_t new_size);

    enum seek_whence : int {
        seek_set = 0,
        seek_cur = 1,
        seek_end = 2,
    };

    /**
     * 移动 cursor：成功返回新游标（允许越过 EOF，后续写形成空洞）；
     * 失败（负偏移 / 非法 whence）返回 -RC_ERR_STATE。
     */
    int64_t lseek(living_file_t file, int64_t offset, int whence);

    /**
     * 全卷落盘：位图 → 映射树节点 → inode 数据面 fr 快照 → flush →
     * 单块换 SB(crc) → flush。幂等（clean 时只做最后两次兜底写/flush）。
     * 文件 inode 由 close 提交（析构会在 sync 前替未 close 的句柄做同样的事）；
     * sync 本身不遍历句柄。已完成的操作（写入返回成功）不依赖本调用；本调用
     * 只保证"分配器账本与超级块"在盘面上自洽。
     *
     * 语义与 `meta_sync()` 相同（本函数转调它），保留名字是为了兼容既有调用点。
     */
    int sync();

    /**
     * 显式元数据提交（推荐给业务调用）。契约（2026-11-18 定案）：
     *   ① 位图（常驻内存的整幅）→ ② 映射树节点 → ③ fr 快照 →
     *   ④ flush → ⑤ 单块写 SB → ⑥ finalize 旧结构 → ⑦ flush。
     * 幂等：重复调用在 clean 状态下只做兜底位图写 + flush。
     *
     * 为什么需要它：块分配器的位图只在内存里改，**整个挂载会话**都可能是
     * "盘面旧位图 + 内存新账"。高风险操作（准备掉电、交接给别的世界、
     * 大批量写入之后的检查点）必须显式调用本函数，否则掉电后磁盘可能把
     * 已分配块重新发放（设计方接受这个窗口，但要求有显式落盘点）。
     * umount 必经（析构里会兜底调用）。
     *
     * @return 0 = 成功；负数 = -RC_ERR_*（任一步失败原码返回，重试安全）
     */
    int meta_sync();

    /// 卷空间账（只读）：可分配区范围 / 空闲块 / 最大连续空闲 run。
    /// 与写路径的分配器同口径；直接读常驻位图派生账，不做 I/O。
    /// @return 0 = 成功；负数 = -RC_ERR_*
    struct space_info_t {
        uint64_t data_start;   ///< 可分配区首块（含）
        uint64_t data_end;     ///< 可分配区尾块（开）
        uint64_t free_blocks;  ///< 空闲块数
        uint64_t largest_run;  ///< 最长连续空闲 run（块）
    };
    int space_info(space_info_t* out);

private:
    /**
     * W5：被新 run 取代、但**尚未提交新 inode** 的旧物理区间。
     * draft §5.1 的顺序是「新块标 used → 写数据 → inode 提交 → 再释放旧 run」；
     * 句柄是 inode 的唯一提交点，所以旧 run 必须挂到句柄上，等 close/析构把
     * inode 写回成功后再 free_run。定长数组：单线程世界，一次 open 生命周期内
     * 换 run 的次数极少（每次追加尾贴成功都不产生替换）；溢出走即时释放兜底，
     * 语义退化为“提前 free”，只影响极端崩溃窗口，不泄漏。
     */
    static constexpr uint32_t delayed_run_capacity = 32;
    struct delayed_run {
        uint64_t base   = 0;
        uint64_t blocks = 0;
    };

    /** “已打开文件表”的节点；d_ino 是 RBTree 的排序键（比较只看 d_ino）。 */
    struct file_t {
        uint64_t d_ino;        /* RBTree key：同一 inode 只允许一个句柄 */
        uint64_t cursor;       /* 顺序读写游标 */
        raven_Inode_t disk_data; /* 本句柄的 inode 映像；close 写回，无全局缓存 */
        delayed_run delayed[delayed_run_capacity]; /* W5：待旧 run 释放账本 */
        uint32_t    delayed_count = 0;
    };

    static int file_ino_cmp(const file_t& a, const file_t& b)
    {
        return (a.d_ino > b.d_ino) - (a.d_ino < b.d_ino);
    }

    blk::device*      dev_ = nullptr;  /* 借入 */
    const rfs_env_t*  env_ = nullptr;  /* 借入；env_properties.h 那包能力，见 rfs_env.h */
    rfs::mount*       mnt_ = nullptr;  /* 本移植的内部挂载态（定义在 rfs_internal.h） */
    Ktemplats::RBTree<file_t, file_ino_cmp> files_;
};

struct living_file_t {
    static constexpr uint64_t invalid_ino = ~0ULL;

    ravenfs_entity_t* fs    = nullptr;
    uint64_t          d_ino = invalid_ino;
    int               err   = 0;   /* 0 或 -RC_ERR_* */

    bool valid() const
    {
        return fs != nullptr && d_ino != invalid_ino && err == 0;
    }
};
