# trimmed RavenFS 移植 — WBS / 里程碑 / 验收

> 状态：**draft**（2026-10-28）
> 权威契约：`src/include/init/trimmed_ravenfs_driver.hpp`
> 参考实现：`../ravenfs/{include,juvenile_god}` —— **只读参考，不 include、不链接、不复制类**
> 允许复用的只有盘结构真值头：`<ravenfs/disk_struct_v2.0.h>` / `<ravenfs/magics.h>` / `<ravenfs/rc.hpp>`
> （由 `ravenfs-dkms` pkgrel>=2 安装到 `/usr/include/ravenfs/`）

---

## 0. 里程碑

| 里程碑 | 内容 | 硬指标 |
|---|---|---|
| **M1** | `init_leave_with_log_sink` 正式接线：把 `[88B header][2MB ring_log]` 写成卷上 `/init.log` | init.elf 正常启动到 `##KSH_READY##`；sink 返回 0；宿主能读回并逐字节比对 |
| **M2** | `panic.elf` 全量 DRAM 转储走同一 FS | 32GiB 顺序写：O(n) 追加、不整文件重拷、不整文件入内存；掉电不破坏旧态 |

M1 是接线验收；M2 是负载验收。两者共用同一套 pwrite，不允许为 M1 先写一个“只支持 inline→direct”的临时简化版——**direct pwrite 必须一次到位**。

### direct pwrite 的“不简化”清单

- inline → direct、direct 原地覆盖、direct 追加/扩尾；
- **追加优先用旧 run 的物理尾 `occupy_soft` 原地扩**，不重拷旧数据；
- 尾被占/碎片化 → 新连续段（拷旧数据）或 extent 回退；
- 任意 offset / len：部分块 RMW、洞读零（direct 态洞必须显式零垫底）；
- 64 位 size，数据分片走 DMA scratch，**不整文件缓冲**；
- 大文件多次 append 不产生 O(n²) 重拷。

---

## 1. 分层与文件

```
src/include/init/ravenfs/
  rfs_platform.h     平台钩子：DMA 分配/释放、日志（init / panic 各一个实现 TU）
  rfs_internal.h     io / geom / mount / inode_read/write（W1 冻结）
  rfs_alloc.h        inode 数据面 + fr（W2；块分配已换芯到 rfs_alloc_core）
  rfs_alloc_core.h   纯内存核心：blk_group（单分片）/ fr_space / inode_space
  rfs_dentry.h       dentry 查找/插入（W3）
  rfs_file.h         inline/direct/extent 数据面（W5/W6）
src/init/ravenfs/
  rfs_platform_init.cpp   init.elf 钩子：page_allocator_v2 + PHYACC_VA
  rfs_io.cpp              blk::device + 64KB DMA scratch；4K/8K/批量
  rfs_mount.cpp           SB 三连验 / 几何 / 位图 / root inode / inode 分配入口
  rfs_iplane.cpp          W7.5 inode 数据面映射面：direct/tree 两态 + grow + 提交
  rfs_alloc.cpp           inode fr 快照 load/sync；块操作走 mount::blk_*（常驻位图 + meta_sync）
  rfs_dentry.cpp          XXH64 + 根叶查找/插入
  rfs_file.cpp            direct（W5）/ extent（W6）/ punch/truncate
  entity.cpp              公共头实现：open/close/read/write/sync/析构兜底
src/init/util/
  leave_with_log_sink.cpp 弱符号实现（M1 接线点）
tests/host/
  ravenfs_trimmed_selftest.cpp  宿主自测：fake blk::device + 64MiB mkfs 镜像
```

---

## 2. WBS

| # | 交付 | 负责人 | 验收 |
|---|---|---|---|
| **W0** | 公共接口冻结、内部头、WBS、`build-rfs`、宿主自测骨架 | 我 | 头文件语法过；`build-rfs` 配置成功 |
| **W1** | `rfs_platform_init` + `rfs_io` + `rfs_mount` + 挂载版 `entity` + 挂载探针 sink | subagent A | init.elf 编译过；宿主自测挂载 64MiB 镜像并打印几何；TCG 到 `##KSH_READY##` |
| **W2** | `rfs_alloc`：block 位图**窗口分配器（单 4K 窗 + hint，二次拍板 2026-10-28）**（hard/occupy_soft/soft/free）+ inode 平面 direct + fr 装载/分配/写回；mount 拆位图常驻（改流式自检） | subagent B | 宿主自测：分配 512 块连续、occupy_soft 扩尾、inode 分配后 fr 变 `{2,1022}`；**32GiB 镜像跨窗分配/释放 + 窗淘汰回写** |
| **W3** | `rfs_dentry`：XXH64、根叶查找、插入（不分裂）；创建 inode 的 guard/回滚 | subagent C | 宿主自测：空根插入 `/init.log` → lookup 命中；重复插入 EXIST |
| **W4** | `entity`：open/close/dtor 兜底提交、sync（位图→fr→SB→flush）、truncate(0) | subagent D | 宿主自测：create→close→重挂载→open 命中；sync 后 sbinfo 几何一致 |
| **W5** | `rfs_file`：inline/direct 全语义 pwrite + pread + 洞零垫底 + 尾锚定扩尾 | subagent E | 宿主自测：88B inline → +2MB direct；覆盖写；扩尾；读回逐字节一致；大文件多次 append 无重拷 |
| **W6** | extent 回退：B+tree map/unmap（map 左融合、unmap 三分支）+ punch/truncate 通用 | subagent F | 宿主自测：碎片化卷 pwrite 成功；punch 后读零；truncate 缩容释放 |
| **W7** | `leave_with_log_sink` 正式写文件 + TCG 端到端 + 宿主读回比对 | 我 + subagent G | M1 全指标 |
| **W7.5** | **inode 数据面 direct+tree 兼容 + fr 用尽动态扩容**（设计方 2026-10-28 指定，参考上帝类） | 我 + subagent | (a) mount 接受 direct/tree 两态并建立 `lblk→phys` 映射；(b) fr 用尽 → `grow_locked` 语义增片（2k 块 8K 对齐、邻接合并/插入、pieces+=k、fr+=32k、失败回滚）；(c) sync 时映射不连续 → 重建 inode 数据面 B+tree 切 tree 态，fr 快照区按条目数**重分配**（capacity=cnt、换 SB、延迟释放旧区）；(d) 测试：填满 1023 → grow（邻接）→ 碎片强制 tree → 重挂载读写/继续分配；fr 条目增长触发区扩容；失败注入回滚 |
| **W7.6** | **目录名字数据面（只读）+ owner 目录 size 维护**（vfio 真盘实测 rc=-14 逼出来的必修项） | 我 + subagent | (a) mount 解析 root 目录 `name_data_ctl` 两态（direct/tree），校验稠密/8K 对齐/Σlength==pieces×2/物理不重叠；(b) `ddentry` 名字比较与全树校验能回读 >40B 外置尾部（god `dentry_name_cmp` / `name_data_read` 对位）；(c) 读路径接受 ≤552B 目标名，写路径仍只造 ≤40B 内联名（>40B → NAME_LEN）；(d) 创建条目同步 owner 目录 `size++`（god `dentry_insert_delete.cpp:203-214` 对位，先计数后提交、失败复位） |
| **W8** | 32GiB 顺序写压力（panic 形态）；掉电窗口检查；性能 | 我 + subagent H | M2 指标 |

依赖：W1 → W2 → W3 → W4 → W5 → W7；W6 可与 W7 并行；W8 最后。

---

## 3. 提交/验收命令

```sh
# 构建（本机开发：包头临时目录；正式构建用已安装的 /usr/include/ravenfs）
cmake -S . -B build-rfs -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_C_COMPILER=/usr/bin/gcc -DCMAKE_CXX_COMPILER=/usr/bin/g++ \
      -DCMAKE_CXX_FLAGS=-I/tmp/opencode/rfs-public
cmake --build build-rfs --target init.elf -j"$(nproc)"

# 宿主自测（fake blk::device + mkfs 镜像）
truncate -s 64M /tmp/opencode/rfs64.img
../ravenfs/mkfs/mkfs.ravenfs -f /tmp/opencode/rfs64.img
g++ -std=c++23 -g -O0 -I src/include -I /tmp/opencode/rfs-public \
    tests/host/ravenfs_trimmed_selftest.cpp src/init/ravenfs/*.cpp \
    -o /tmp/opencode/rfs_selftest   # 平台钩子用 host 版，不含 rfs_platform_init.cpp
/tmp/opencode/rfs_selftest /tmp/opencode/rfs64.img

# TCG（M1 最终验收）
# 本分支固定带 RAVENFS_NS：分支专属测试卷 ravenfs-data-rfsport.img
# （UUID=5c9c74b8-ee5b-4c6a-a14c-fcf07cd255fd —— 设计方 2026-10-28 定：
#  与真盘 /mnt/huge_data、共享镜像 ravenfs-data.img **刻意同 UUID**，
#  保持"同环境同标识"；镜像本体仍隔离，绝不写共享卷）
RAVENFS_NS=~/PS_git/OS_pj_uefi/VMresources/ravenfs-data-rfsport.img \
  dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'

# 宿主读回
../ravenfs/tools/sbinfo/sbinfo ~/PS_git/OS_pj_uefi/VMresources/ravenfs-data-rfsport.img
```

---

## 4. 拟简化项（**待设计方拍板**）

| 项 | 建议 | 理由/影响 |
|---|---|---|
| **block 分配器** | **已拍板（2026-10-28 二次拍板，覆盖初版"全量内存位图"）：单 4K 位图窗口 + hint，直接切窗返还** | 全量位图 1MiB 的 DMA 常驻在 panic 现场最不可预期（W1 审核必修 1 即前兆：2MB init 堆塞不下、OOM 是 `__builtin_trap`）；窗口 = 1 页，失败率最低；顺序写每 128MiB 才换一次窗，init/panic 性能不敏感；盘上位图格式不变 |
| 长名 >40B / 名字数据面 | **读侧已实现（W7.6，2026-10-28 撤销"推迟"）**：mount 解析 `name_data_ctl` 两态并校验不变量，`ddentry` 比较/全树校验回读外置尾部；**写侧仍只造 ≤40B 内联名**（>40B → `RC_ERR_NAME_LEN`） | 真实 `/mnt/huge_data` 根目录就有 >40B 长名；不能读尾部时**连 open 都返回 `RC_ERR_NOT_SUPPORTED`（实测 rc=-14）**。分配端（名字面 fr 树 / grow / 尾部写）暂不做——trimmed 不建长名 |
| dentry 分裂 / 内节点 | **已实现（2026-10-28 撤销"推迟"，真实负载需要）**：叶 126 阶 + 内节点 `hints[127]`、叶/内分裂 63/64、根生长（改目录 inode `data_root`）、叶链与父链、失败回滚（预算池 + journal） | 400/900/8001 条实测（depth 2/2/3）；无删除 ⇒ 未移植欠载平衡/根收缩 |
| 嵌套目录 / mkdir | **推迟**；只解析根目录下的文件 | M1/M2 都写根目录；省掉目录树遍历 |
| extent 回退 | **待定**：M1 可先 direct-only（分配不到连续段 → `NO_BLOCK`），W6 补 extent | 32GiB 顺序 dump 在专用卷上 truncate(0) 后可连续；碎片卷则必须 extent |
| punch_hole / truncate 通用 | **推迟**；只做 `truncate(0)` | dump 前重置；punch 是运维接口 |
| 512e | **推迟**；只保证 4Kn（保留按 LBS 换算的代码） | 当前 32GiB NS 是 4Kn |
| inode 平面 tree 态 | **已实现（W7.5，2026-10-28）**：mount 接受 direct/tree 两态并建 `lblk→phys` 映射；sync 时映射不连续 → 整棵重建 inode 数据面 B+tree 切 tree | 真实 `/mnt/huge_data` 被上帝类 grow 过即为 tree 态；宿主 w75 覆盖 tree 态同步后重挂载读写、跨 extent 分配；**未做** mount 期压实搬迁（不会主动把 tree 搬回 direct，只在映射本身单段时写 direct） |
| **inode 数据面翻译结构** | **已实现（W7.5）**：内存 = 按 `lblk` 升序的 **append-only 定长数组**（god `ext[]` 对位）；盘上映射面复用 W6 B+tree 轮子（`bptree_kind::inode_data` 参数化魔数，**不是第二份树实现**） | 考古核实（2026-10-28）：真实现翻译面是**有序动态数组**，并非红黑树；盘上 B+tree 只在 tree 态存在。W7.5 把 W1 的 `RC_ERR_NOT_SUPPORTED` 换成两态解析 + 不变量校验；direct 态 idx→块纯算术，tree 态走数组二分 |
| **fr 内存态** | **已拍板（2026-10-28 二次变更）：忠实翻译上帝类的全量内存主从双红黑树**（`Ktemplats::RBTree`：主树 base / 从树 (len,base)；best-fit 头部下挖；`free_inode` 幂等、邻接不合并；按 base 升序序列化） | 设计方：算法经大量验证，移植可靠性优先于手写简化结构。fr 条目受快照容量约束（≤252），树节点 ~2×252×56B ≈ 28KB，与 1MiB 位图不是一个量级。W2 初版"有序数组 + first-fit"作废 |
| **block_occupy_soft 部分认领** | **已拍板（2026-10-28）：补前缀认领**——`RC_OK` + `*got ∈ [1,count]` 回报，`*got < count` = 前缀断，`*got = 0` → `RC_ERR_NO_BLOCK`；调用方必须检查 `*got` | 对齐真 `AL_BLK_OCCUPY_PARTIAL/rest_count`；W5 追加时尾被部分占用可写入已认领前缀，少一次拷贝/extent 回退 |
| 多卷 / 多实体 | **不做** | init/panic 都只操作目标卷 |
| 权限 / xattr / symlink / readdir / unlink / rename | **不做** | 契约里已裁掉 |

---

## 5. 关键一致性纪律（实现时不得违反）

1. **提交顺序**：新块先在位图标 used → 写 inode（close 提交）→ 再释放旧 run → sync 位图/fr/SB。
   - 崩溃窗口只允许“泄漏”，不允许“同一块被两个 inode 引用”。
2. **partial block RMW**：首/尾块必须读-改-写；不得整块覆盖掉相邻数据。
3. **洞语义**：direct 态洞必须零垫底；extent 态洞读零、不占块。
4. **不整文件缓冲**：pwrite/pread 按 DMA scratch 分片循环。
5. **失败原子性**：pwrite 失败不得留下“新 inode 指向未写数据”；分配账本逆序回滚。
6. **无元数据缓存**：inode 只在句柄；tree 节点按需直读盘。
7. **位图窗口纪律（W2 二次拍板）**：位图内存态 = 单个 4K 窗（= 32768 bit = 128MiB 数据区，
   对齐位图块边界）+ 单调 hint。mount **不常驻位图**——自检降级为流式单页扫描（结构不变性
   检查保留），验完即弃；hint 初值 = 数据区首块，随分配单调推进。窗口只在 sync
 （位图→fr→SB→flush）与淘汰时回写，淘汰前 dirty 必先落盘（崩溃窗口语义不变：只允许泄漏，
   不允许双引用）；alloc/free 目标不在窗内 = 切窗——free 直接切过去清位，**无懒返还、无批量
   状态**；跨窗 run 按窗边界分段，不引入跨窗批量结构。注意：64MiB 自测镜像位图仅 2KB（单窗
   全包），**多窗换入换出路径只在 32GiB 自测覆盖**。

---

## 6. 进度（滚动更新）

| 阶段 | 状态 | 证据 |
|---|---|---|
| W1 | **完成（FS 层 + TCG）** | `init.elf` 构建过；宿主 selftest 64MiB/32GiB 均 `res=0 geom=PASS`；ASan/UBSan 零泄漏；**TCG 到 `##KSH_READY##`**，串口 `ravenfs: mounted ...` + `sink rc=-1` |
| W2 | **完成（FS 层 + TCG）** | 单 4K 窗 + hint 分配器 + fr **主从双红黑树（忠实翻译上帝类，Ktemplats::RBTree）**；mount 拆位图常驻改流式自检；`occupy_tail` 前缀部分认领。宿主自测 64MiB 25 项 / 32GiB 13 项全 PASS（ASan/UBSan 零报告，含跨窗、脏窗淘汰回写、重挂载冷启动不重复发放、部分认领位图落盘核对、fr best-fit/幂等释放/邻接不合并）；`make init.elf` 零错误；TCG 到 `##KSH_READY##` |
| W3 | **完成（FS 层 + TCG 系统测试）** | `rfs_dentry`：XXH64(seed=0，公开向量对拍) / 根叶 lookup（hash+逐字节名比较）/ insert 不分裂 / 建 inode guard+回滚。宿主 W3 七项 PASS + W2 回归 PASS（ASan/UBSan 零报告）；`make init.elf` 零错误；**系统测试走真实 `init_leave_with_log`→sink**：串口 `ravenfs sink: W3 dentry probe ok (lookup NOT_FOUND)` + `sink rc=-1` + `##KSH_READY##` |
| W4 | **完成（FS 层 + TCG 系统测试）** | `entity`：open(create)/close/析构兜底/sync/truncate(0)；句柄表 `RBTree<file_t,file_ino_cmp>`（BUSY/错误码按 driver.hpp 契约）；read/write 等仍留 W5/W6 桩。宿主 w4 9 项 + w3/W2 回归全 PASS（ASan/UBSan 零报告）；`sbinfo` 独立核验 12 项 OK（`fr[0]={2,1022}`、crc/几何一致）；**系统测试走真实 `init_leave_with_log`→sink**：`W4 entity probe ok (create+close+remount hit)` + `sink rc=-1` + `##KSH_READY##` |
| W5 | **完成（FS 层 + TCG 系统测试，含竞态归因）** | `rfs_file`：inline(160B)↔direct 全语义 pwrite/pread；direct `data_root`=块号原值；原地覆盖/尾锚定扩尾（occupy_tail）/部分认领回退/RMW/洞零垫底/失败回滚；entity 接线 read/write/pread/pwrite/lseek + truncate(0) 释放 run（延迟到 inode 提交后）。宿主 w5 12 项 PASS（含写字节 O(n) 证据：覆盖恒定、append ratio 1.00）+ W2–W4 回归 + ASan/UBSan 零报告；sbinfo 12 项 OK；系统测试三轮标记全绿（W3/W4/W5 + rc=-1 + KSH_READY） |
| W6 | **完成（FS 层 + TCG 系统测试）** | extent B+tree（8K 节点/337 阶/欠载 168）：map 四形态 + 跨叶融合、unmap full/head/tail/mid、欠载平衡/根收缩完整移植；`punch_hole`、通用 `truncate`（缩容/稀疏扩容/回迁 inline/坍缩 direct）、direct→extent 零拷贝迁移。宿主 w6 14 项 + w2–w5 回归全 PASS（ASan/UBSan 零报告；depth2 树证据）；系统测试串口 W6 三标记 + rc=-1 + `##KSH_READY##` |
| W7 | **完成（FS 层 + 宿主全链路；M1 现场验收 PASS）** | `leave_with_log_sink` 从 W1–W6 分段探针**收敛为唯一正式路径**：挂载 → open/create `/init.log` → truncate(0) → pwrite 88B 头 + 全部 payload → close → sync → **64KiB 分块全量回读逐字节比对** → 打印 `ravenfs sink: log persisted size=… xxh64=…` 并返回 **0**。为覆盖不连续的「88B 头 ‖ 2MiB payload」新增流式 `rfs::xxh64_state`（与 `xxh64_seed0` 逐位等价，宿主对拍）。宿主证据：真 sink 对 64MiB / 32GiB fresh 卷均 rc=0、size=2097240、hash 与独立一次性哈希一致；宿主 readback 工具读回同 len/hash（退出码 0）；w2(64MiB+32GiB)/w3/w4/w5/w6 回归 PASS、ASan/UBSan 零报告；`make init.elf` 零错误。TCG 端到端（`tests/host/m1_accept.sh` 多轮取 KSHELL + 串口/读回比对）待主会话执行；**M1 现场验收 PASS**：`m1_accept.sh -n 3` → 3/3 `KSHELL`，逐轮串口 `size=2097240` 与宿主 `READBACK` len/xxh64 逐位一致（三轮 hash 各异 ⇒ 当轮真实 ring_log 内容）；`sbinfo` 12 项 OK |

### TCG 记录（2026-10-28）

- 第一轮失败在 UEFI 引导：临时 ESP 副本的 GPT 分区类型是 8300 且缺
  `EFI/BOOT/BOOTX64.efi`，OVMF 存量 boot entry 全 Not Found → PXE → TIMEOUT。
  用**全新 EF00 ESP**（`mformat` + mtools 注入 bootloader/init.elf/initramfs）
  + 系统 `OVMF.4m.fd` 后能引导。
- 第二轮 FS 挂载失败：`ravenfs: bitmap self check failed at bit=8388351
  (byte=1048543 val=0x00)`，`RC_ERR_BITMAP_SELF`。根因是 **init NVMe 的
  `prp_builder` 用 `data_pages-2` 填 List，每片 ≥3 页漏最后一页**；
  32GiB 位图按 16 页/片读，最后一片最后一块为 0。
- 修复（`init/nvme: PRP list 覆盖最后一个数据页`）后 W1 TCG 通过：
  `mounted ... / sink rc=-1 / ##KSH_READY##`。
- 注意：`sink rc=-1` 是 W1 的预期——挂载探针不写文件；正式写文件在 W7。

### W1 审核记录

- **必修 1**：bitmap 从 `new[]` 改为 `platform_dma_alloc`。理由：32GiB 卷位图 1MiB，
  init 堆仅 2MB 且挂载时 `nvme::init_env` 仍占用；`init_heap_v3::operator new` OOM
  是 `__builtin_trap()`，`nullptr` 检查是死代码。
- **必修 2**：`mount` 增加 `~mount(){ shutdown(); }`。原实现 `entity` 只 `delete mnt_`，
  隐式析构不调用 `shutdown()` → 每次挂载漏 1MiB DMA 页（ASan 抓到）。
- **必修 3**：宿主 selftest 的几何断言改为从 SB 自洽推导，64MiB/32GiB 都 PASS。
- **已知**：`tests/host/` 被 `.gitignore:94` 的 `tests/` 规则整体忽略；selftest 目前
  只在工作区。要入库需 `git add -f` 或加 `.gitignore` 反例外（待设计方定）。


---

### W2 审核记录（2026-10-28）

- **主会话审核修复**：`range_all_free` 整字快扫用 `bitmap_window_bits` 当段界，
  区间尾非 64 对齐时会连带检查**段外**占用位 → `occupy_tail` 假 `NO_BLOCK`
 （方向安全但会让 W5 无谓退化拷贝）。改为按 `seg_bits` 收界；自测加 b2 回归
 （修复前必挂）。
- **裁量点确认**：`occupy_tail(after_base)` 从 `after_base+1` 起**前缀认领**（2026-10-28
  设计方拍板补部分认领：`RC_OK` + `*got` 回报，`*got = 0` → `RC_ERR_NO_BLOCK`；被占块
  零部分占用）；`shutdown` 兜底 best-effort 落盘 dirty 窗/快照（丢弃 = 泄漏
  + 潜在双发，与 §5.1 相悖）；fr 换区扩容返回 `NOT_SUPPORTED`（trimmed 内 fr
  只缩不增）；`crc32_compute` 提升为 `rfs::` 共享（SB 与 fr 同算法）。
- **考古核实（设计方追问"翻译树 / fr 树在哪"）**：真实现的 inode 数据面翻译面是
  **有序动态数组**（`ravenfs_inode_data_plane.h`：`ext[]`，append-only、运行期不改
  已有映射），并非红黑树；红黑树只有 fr 的 `fr_pos`/`fr_size` 主从双树。盘上映射面
  B+tree 仅存在于 `inode_data_ctl` 的 tree 态（mkfs 恒 direct，trimmed 拒绝 tree 态）；
  fr 盘上真值是扁快照，双树是内存加速结构。结论：两者都不属于 W2，也不在 trimmed
  范围，逐项理由见 §4。另记一条待拍板偏差：真 `block_occupy_soft` 允许前缀部分认领，
  W2 为全有或全无（影响 W5 追加路径，见 §4）。
- **fr 改版（2026-10-28 二次变更，设计方拍板）**：W2 初版"有序数组 + first-fit"
  作废，改为**忠实翻译上帝类** `inode_data_plane_t` 的全量内存主从双红黑树
 （`Ktemplats::RBTree`）。对位点：主树 base / 从树 (len,base)；best-fit = 从树升序
  首个 `len ≥ need`（同 len 取 base 小者）、区间头部下挖；`free_inode` 幂等且
  **邻接不合并**——这是 god inode 面的真实语义（融合只存在于 block slice 的
  `free_interval`，移植时按实际代码对齐，不按注释想当然）；`fr_free_` 计数；
  序列化按 base 升序（god `dump_fr` 顺序）。自测 c2 覆盖 best-fit / 幂等 / 不合并。
  **风险提示**：树节点走 `operator new`——init.elf 走 `g_init_heap` 已验证；
  panic.elf 世界是否有可用堆，需在 M2 接线时确认。
- **可靠性单测（设计方追问后补，2026-10-28）**：
  · `tests/host/rbtree_stress_test.cpp`——`Ktemplats::RBTree` 随机差分 vs `std::set`
    （insert/erase/find/中序序列/size）+ fr 主从双树用法镜像（同一元素集挂两棵
    不同序树、成对增删）。**3 seeds × 20 万操作零 diff**，ASan/UBSan 零报告。
    背景：仓库此前只有 `kspace_vm_table_test.cpp`（插 1 万节点 + 打印/搜索/删除
    的演示），没有对树本身的差分验证。
  · `tests/host/ravenfs_fr_unit_test.cpp`——fr 原语差分 vs 朴素参考模型（直接按
    god `inode_data_plane_t` 语义实现）：60 次分配 + 周期 sync/重挂载回环、
    3000 次随机 alloc/free_inode/contains 逐操作比对 dump/free_inodes、超需求
    `NO_INODE`、超容量 sync `NOT_SUPPORTED`（只泄漏不改盘）、重启回到最后成功
    落盘态、load 负例（magic / crc / 条目数失配 → 对应 RC 码）。**全 PASS**，
    ASan/UBSan 零报告。
  · 测试期自身发现两处测试写法陷阱（非实现缺陷）：双树必须按 `insert_both`
    语义"主树成功才插从树"（否则重复 base 会以新 len 污染从树）；块补丁必须
    走 `io_.read_block/write_block`（world_base_lba=1 的换算，手算 `blk×lbs`
    会偏一整块）。
  · 两个测试文件位于 `tests/host/`，受 gitignore 限制（§7 欠账），目前只存在
    工作区——是否入库由设计方定（`git add -f` 或加 `.gitignore` 反例外）。
- **已知限制**：fr `sync` 的"快照区→SB 计数"两次写之间存在掉电窗口（仅
  `entry_count` 变化时），崩溃后重挂载报 `RC_ERR_STATE`——可用性损失、无双引用，
  trimmed 使用面极罕见；4K 栈缓冲（boot 流式自检 / fr load/sync）依赖 init 栈
  深度，TCG 已过。
- **已知欠账**：自测文件 `tests/host/` 仍被 gitignore（见 §7），W2 用例只存在工作区。

### W3 审核记录（2026-10-28）

- **语义对位**（与盘结构真值/knowledge god 代码逐项核对）：`inode_ptr.free_to_use =
  name_len`；`hash = XXH64(seed=0)`（公开向量 `""`/`"a"`/`"abc"` 对拍）；≤40B 内联名
  `full_char_remain_offset = PTR_INVALID`；条目数在 `meta.parent_ptr[0:10]`；名字比较
  = hash 相等后逐字节 memcmp（防碰撞）。
- **freestanding 陷阱（实证）**：`__builtin_memmove` 在 init.elf 里落成 `memmove`
  调用 → 链接期未定义符号（init.elf 无 libc）。改为本层字节级重叠安全搬移。
- **packed 叶**：`Bptree_ddentry_leaf_node_t` 是 packed，非 const 引用不能绑定其
  条目（编译错误）；条目先在本地构造 `ddentry_t` 再 memcpy 进叶。
- **失败原子性**：叶满/重名/名字非法在 fr 分配**之前**拒绝（零副作用）；inode 写
  失败或叶写失败 → `free_inode` 归还槽位，不残留 dentry；提交顺序 fr→inode→叶。
- **边界**：根为内节点/卷上有外置长名条目 → `NOT_SUPPORTED`（不猜、不误判）；
  根目录 owner inode 的 size/link_count 维护留给 W4/W7。

### W4 审核记录（2026-10-28）

- **契约对齐**：创建属性按 `trimmed_ravenfs_driver.hpp` 固定 `uid=gid=0 / mode=0744 /
  link_count=1`；W3 落成 0644 属笔误，本次对齐（以契约为准，不改契约）。
- **open 语义**：未命中→`dentry_create`（W3）；先查句柄表（key=`d_ino`）再读 inode，
  重复 open 零副作用返回 `-RC_ERR_BUSY`；DIR→`-RC_ERR_IS_DIR`，非 REGULAR→NOT_SUPPORTED；
  `"."/".."` 在 entity 层拦截（契约要求，W3 解析层未下沉）。
- **close/析构顺序**：先 `inode_write` 成功才摘表（写失败保句柄供重试/兜底再写）；
  析构对未 close 句柄按 `d_ino` 升序写回 → sync → 拆 mount。
- **sync 顺序**：`blk_alloc_.sync → fr_alloc_.sync`（fr 内在条目数变化时追写 SB+crc）
  `→ io_.flush`；任一步失败立即返回，不把账本半新半旧放大。
- **已知边界**：句柄键只有 `d_ino`（契约固定）——close 后重开同一 inode，旧句柄值
  会命中新句柄；"重复 close → STATE" 只能在重开之前断言（用例已按此排序，注释写明）。
- **推迟项**：根目录 owner inode 的 size/link_count 维护、SB 生命周期时间戳
  （latest_mount/syn/umount）→ W7 统一定口径；read/write/lseek 桩 → W5。
- **inode 时间戳（2026-10-31 补）**：盘上格式本来就有 mtime/ctime/atime + 三个纳秒
  余数，但裁剪版驱动从 W1 起**一处都没写过**（结构体零初始化直接落盘）→ 所有 init
  写出的文件在宿主眼里是 `1970-01-01`，日志打捞只能靠内容猜。已在
  `rfs_internal.h` 补 `inode_touch_create/modify`：create 三者同刻；pwrite/truncate
  成功后推 mtime+ctime（atime 不动，本裁剪版不做读时间戳）。时钟来源
  `platform_time_now()`（= init 世界唯一墙钟）。**修复前写出的旧文件仍是 0**，
  不会追溯回填。
- **系统测试三态**：W4 起 sink 真的落盘，重复 TCG 时 `/init.log` 已存在属预期；
  W3 探针改为三态（NOT_FOUND / 已存在 / FAILED）。验收流程固定为**每次重建分支
  测试卷**（`mk-ravenfs-ns.sh --force` + 固定 UUID），保证 W3 断言严格。

### W5 审核记录（2026-10-28）

- **盘上编码核对**（对照 god `direct_file_ops.cpp` / `ftype`）：inline 容量 160B；
  形态判据 size 优先（≤160 inline；>160 && word1.direct → direct）；direct 的
  `data_root` = **连续 run 的物理 FS_block 基块号原值**（不左移 12；左移只用于
  extent_t.block_base）；direct 态无洞（新块必须零垫底）；EOF 短读不越界。
- **实现要点**：inline→direct 分配失败零破坏；direct 原地覆盖不重拷；扩尾优先
  `occupy_tail`；`got < 需求` 时**先归还已认领前缀再整文件换新 run**（direct 只能
  一个连续 run，写前缀也会被整段重拷覆盖——W5 裁量点，已记录）；首尾块 RMW；
  分片走 64KB scratch，不整文件入内存；旧 run 延迟到 inode 提交成功后才 free
 （句柄私有账本 32 槽，溢出退化为即时释放=仅影响极端崩溃窗口）。
- **O(n) 证据**（宿主设备写计数）：1MiB/2MiB 文件 64×4K 覆盖写字节均为 262144
 （与文件大小无关）；8×64K append 写字节 524288，ratio 1.00，`data_root` 不变。
- **系统测试冻结归因（重要）**：W5 全量运行 5/10 FAULT，master 基线 1/6；控制实验
  ——跳过 W5 段 6/6 绿、仅去回读 2/6 故障 ⇒ 与 init 执行时长正相关。故障现场统一为
  **#GP 落 `task::atomic_load_from`（ctx 指针 0x35… 垃圾）**，命中仓库已记录的既有
  调度器竞态：`Docs/Debug/WRAITH/WRAITH.md` F2/MS-6（sched 与 kthread_common_save
  的 iret 帧撕裂）、`Docs/Sched` S-71（`atomic_load_from` iret 帧完整性，状态待测🟡）。
  ⇒ 判定为**内核侧既有竞态**（W5 只是拉长 init、提高暴露率），不是 FS 内存破坏；
  FS 每次运行均成功（写+抽样回读全绿）。
- **决定性对照（2026-10-28，隔离诊断树 kernel-diag @ 54ec270）**：把 W5 段整体跳过、
  只加**纯空转**（无任何 FS 代码执行），先标定 200M 次 ≈ 764ms，再降到 42M 次 ≈ 160ms
  （与 W5 阶段实测时长对齐）：**2/6 FAULT**，且现场是 **#GP / RIP=0x0200000000000000
  野跳转**（撕裂 iret 帧的典型签名）／另一轮 #PF——与 W5 全量运行同族。纯空转轮次
  无 FS 代码却复现 ⇒ **W5 未引入调度器 bug**，只是改变 init 时长、提高既有竞态暴露率。
  **M1 验收口径**建议：多轮取 KSHELL 且 W3–W7 标记全绿；内核 AP/sched 竞态另行立项
 （超出 trimmed FS 范围）。

### W6 审核记录（2026-10-28）

- **树编码对位**：节点 8K = 2 FS_block、8K 对齐；337 阶（338 槽含瞬时槽）、非根
  欠载阈值 168；叶键 = fblkbase、内节点 key = 子树最大开边界、**严格上界**路由；
  `extent_t.block_base` 用 ptr_in_idx 编码（左移 12），与 direct 的 `data_root`
  原值编码严格区分；文件树根 ptr = owner inode（`d_ino` 传入）。
- **map/unmap**：map 纯插/左融合/右融合/双融合 + 重叠防御；**跨叶融合为超出 god
  的增强**（god 明确放弃、交激进重建）——本实现在叶边界也维持"无逻辑紧贴+物理
  连续相邻条目"不变量（用例 5b 用桥块同时触发前后叶融合）。unmap 四分支（full/
  head/tail/mid）全做，数据块释放归 `mount.pending_`。欠载平衡/抹匀/根收缩完整
  移植，未降档；旧根/旧节点块延迟到 inode 提交后释放（god 是立即 free，本实现
  更严格）。
- **direct→extent 迁移按"零拷贝映射"实现**（旧 run 直接入树、既不拷贝也不释放；
  释放会变成树指向已 free 块）。任务书字面的"拷入后释放"与 god 实际语义不符，
  以实现与 god 为准，记录于此。
- **失败原子性**：新增 `undo_map`（叶已落盘但收尾 IO 失败时幂等撤销；撤销也失败
  则保留块只泄漏，绝不悬垂）；分配/IO 注入用例验证树与账本零改动。
- **共享设施 bug**：`Ktemplats::RBTree::find_by` 遍历方向反了（cmp 是"节点 vs
  目标键"，`c<0` 应走右子树）。单句柄用例从未暴露，W6 开双句柄才炸出；已单列
  commit 修复（全仓仅 entity.cpp 使用该 API）。
- **测试脆弱性（非实现回归）**：W2 64MiB 用例 a 断言 `base == data_start`，而 mkfs
  的 Backup SB 由随机 UUID 散布、可能落在数据区前段并恒标 used → 首个空闲 run 合法
  地 > data_start（复现率 ~1/10）。已把断言硬化为"落在数据区内"，8/8 稳定。
- **实测覆盖与已知缺口**：depth 2（叶+根内节点）实测（401 条/2 叶/1 内/300+ 段
  碎片）；**depth 3 未实测**（337² ≈ 11.3 万条 extent ≈ 444MiB+，超出 64MiB
  宿主镜像；代码路径已实现并在叶裂+建新根时走到）；跨叶"右融合"分支在严格上界
  路由下实际不可达（防御保留）；极端规模（百万级 extent 缩到 0）的 pending 账本
  需要 ~24B×N 堆，M2 顺序 dump 场景（连续 run/少量 extent）不受影响，记为已知上限。
- **系统测试**：TCG 首轮即 KSHELL（W6 碎片化标记 + extent shape + readback/punch/
  truncate 标记全绿 + rc=-1）。内核侧 S-71 竞态见
  `Docs/Debug/BUG_ap_bringup_iret_race.md`（master 树）。

### W7 / M1 审核记录（2026-10-28）

- **sink 收敛为单一路径（开发脚手架清出生产代码）**：W1 挂载探针、W3 dentry 探针、
  W4 entity 生命周期探针、W5 inline/direct 探针、W6 碎片化 + extent + punch/truncate
  探针全部从 `src/init/util/leave_with_log_sink.cpp` 移除，只保留唯一正式路径；
  探针的完整演进在 git log（b8d4440/a2b05c2/54ec270/885ca97），不再进生产代码。
  探针独有能力的归属：dentry/entity/inline+direct/extent/punch/truncate 的形状与
  失败原子性由宿主自测（w3–w6）覆盖；真机盘面的 SB/几何/位图/dentry 路由由 W1–W6
  的 TCG 记录锁定；M1 只关心「日志正确落到 `/init.log` 且能读回」，因此 sink 里不再
  重复造这些断言，**也顺带缩短了 init 时长**（S-71 暴露率的正相关因子）。

- **sink 最终行为表**（`init_leave_with_log_sink`，仍 `extern "C" weak`）：

  | 步骤 | 行为 | 失败返回 |
  |---|---|---|
  | ① `ravenfs_entity_t(target, &res)` | 挂载（SB 三连验/几何/位图自检/inode 面/root inode） | 打印 `挂载失败 res=…`，返回 `-res`（`res==0` 时防御性按 `RC_ERR_STATE`，绝不翻译成 0） |
  | ② 选名 + `open` + `truncate(0)` | 名字 = `init_log_<16hex><ext>`（盐化，冲突换盐重试 8 次、绝不覆盖旧日志）；`open` 命中即打开，未命中由 dentry 层建 REGULAR；truncate 丢弃残留（形态回落 inline） | 返回 `-RC_ERR_*`；8 次仍冲突 `-RC_ERR_EXIST` |
  | ③ 定形态 | 先 `ringtext::scan` 走一遍链：`decoded > 0` → 文本 `.log`，否则二进制 `.bin` | — |
  | ④ 写内容 | 文本：`ringtext::render` 流式 pwrite（2KiB 缓冲）；二进制：`pwrite` 88B 头 + `pwrite` payload **有效前缀** `min(mileage, buffSize)`（未回绕时尾部全是零，不写）。两种形态都 inline→direct，碎片化时数据面自行走 extent | 短写 → `-RC_ERR_IO` |
  | ⑤ `close` → `sync()` | inode 唯一提交点；位图→fr→SB→flush | 返回 `-RC_ERR_*` |
  | ⑥ 全量回读校验 | 重新 open（从盘读 inode）+ 64KiB 分块 pread 逐字节比对全文；文本形态**用同一段渲染代码重放**再比对（重放长度也必须正好等于文件大小），二进制形态比对「88B 头 ‖ payload」；size 也核 | 打印 `ravenfs sink: verify mismatch at off=<绝对偏移>` / `verify size=…` / `verify short read …`，返回负值 |
  | ⑦ 成功行 + 返回 0 | `ravenfs sink: log persisted name=<名字> size=<字节数> xxh64=<16位hex>` | — |

  `hdr == nullptr` 时头退化为 payload 前 88B 并打一行注明（任务允许的两种头取法）；
  `payload == nullptr && payload_bytes != 0`、`payload_bytes` 溢出 int64 一律在挂载前拒绝。

- **只写有效前缀**（2026-11-02 设计方要求：`/mnt/huge_data` 上 19 份样本每个 2MiB，
  其中 97.9% 是零填充，真实内容只有 21–44KiB）：环语义 `valid = min(mileage, buffSize)`，
  其后的字节从未被写过。落盘件 = 88B 头 + `payload[0 .. valid)`；header 的
  `payload_bytes` / `total_bytes` 同步改写为实际字节数，`buff_size` 保持环的几何真值
  ——两个字段从此语义分开。未回绕时有效历史就是缓冲前缀，**不需要搬环**。宿主侧
  等价性已实测：6 份真样本各造一份截断副本，`logtext.py -q` 输出逐行相同（diff=0）；
  `logtext.py` 早有「payload 被截断」分支，读法与结果不变（另修了 payload 截断到 0
  时的返回值元数错误）。TCG 实测 `size=25104`（原 2097240），sink rc=0。

- **落盘件直接是文本**（2026-11-02 设计方要求「一步到位」，同一天第 2 跳）：
  sink 内用 `ringtext::render()`（`src/init/util/ring_log_text.cpp`）把环渲染成
  `[ts] [seq] [LEVEL  ] body`，文件 = `#` 信息块 + 一行一条记录，后缀 `.log`；
  宿主 `cat` 即可，不再需要 `dev_tools/logtext/logtext.py` 这一步。

  | 关注点 | 做法 |
  |---|---|
  | 走链规则 | 与 `logtext.py` 逐条一致：8B 对齐 / magic 同步 / seq 单调 / 头不跨环尾 / body 可跨环尾 / 下一条里程 = mile+17+len |
  | 校验 | 回读后**用同一段渲染代码重放**，对 64KiB 分块 pread 的字节逐字节比对，且重放长度必须正好等于文件大小（顺带验证渲染确定性） |
  | 内存 | 渲染输出 2KiB 缓冲流式 pwrite；校验复用 64KiB BSS scratch。**不为整份文本留内存**（2MiB 环的文本上限约 5.7MiB） |
  | 兜底 | `decoded == 0`（环不可走通）或 `hdr == nullptr` 老路径 → 退回二进制 `.bin`（88B 头 + 有效前缀），**不丢证据** |
  | 信息块 | `# leave_with_log:`（version/header_bytes/payload/records/mileage/uuid）、`# ring:`（buff_size/valid_bytes/start_mileage/wrap）、`# decoded=`，以及三类 `# ⚠`（record_count 不符 / 走链断开 / 尾部截断） |

  等价性证据：宿主用 g++ 把 `ring_log_text.cpp` 编成 `rltext`，对 6 份真样本 +
  `dev_tools/logtext/selftest.py` 的 3 个合成用例（不绕尾 / 回绕 / 头贴环尾）与
  `logtext.py` 输出**逐行比对，diff=0**。TCG 实测 `name=init_log_….log
  size=26709`、sink rc=0、`RESULT=KSHELL`。

- **落盘位置**（2026-11-02 第 3 跳，设计方要求「一步到位」）：日志落到卷内
  **`/sparrowOS_logs/`**，不再污染卷根。宿主挂载该卷即
  `/mnt/huge_data/sparrowOS_logs/`，与实验目录同名，不用再手工搬文件。

  | 环节 | 做法 |
  |---|---|
  | 目录 | sink 调 `ravenfs_entity_t::mkdir("/sparrowOS_logs")`（幂等）；**建不出来就退回卷根**——日志优先于目录整洁 |
  | 底层 | `rfs::dentry_mkdir`（对齐 god `ravenfs_mkdir`）：新 inode TYPE=DIR / link_count=2 / size=0 / ddentry 树根=新空根叶；名字数据面两棵树空态；父目录 size++ 且 link_count++；失败逆序回滚 |
  | 路径 | `rfs_dentry` 放开**一级**子目录：`[/]<dir>/<name>`；更深的嵌套仍 `NAME_INVALID` |
  | 子目录前置条件 | 该目录 `name_data_ctl` 必须是空态（`RFS_ND_CTL_INACTIVE`）——trimmed 只把 root 的名字数据面装进 mount，别的目录里的 >40B 长名没有面可读，强行解析会读错目录 ⇒ 显式 `RC_ERR_NOT_SUPPORTED` |
  | 树分裂 | 分裂建新根时写的是**该目录** inode 的 `ddentry_Bptree_root`（根目录那份同时刷新 mount 内存镜像）；子目录树分裂不再动根目录 |

  证据：宿主新套件 `selftest <img> w3d`（fresh 64MiB 卷）7 项全 PASS —— mkdir 形态 /
  重名 / 子目录内 create+lookup / 缺父目录 NOT_FOUND / **子目录叶满分裂后目录 inode
  树根 68→72 且全命中、根目录树根不动** / sync+重挂载持久化；W3、W3b、W3c、W4、W75
  全部回归 PASS（ASan/UBSan 零报告）。TCG：首轮 `path=/sparrowOS_logs/init_log_….log
  size=26683`（目录由内核现建），二轮同目录再落一份 `size=26682` + `##KSH_READY##`
  —— mkdir 与「目录已存在」两条路径都过。

- **hash 定义（sink 与宿主工具同口径）**：`XXH64(seed = 0)` over **文件全文**，即
  「88B 头在前 ‖ 全部 payload 紧随」；`size = 88 + payload_bytes`。宿主 readback
  对读回全文算同一值，因此串口行与 `READBACK` 行可直接逐位比对。
- **为什么新增流式 XXH64（不做整文件缓冲）**：头在栈上、payload 是 ring_log 的 2MiB
  缓冲，两段内存不连续；init 堆仅 2MiB 且 draft §5.4 禁止整文件入内存，一次性
  `xxh64_seed0` 无法覆盖拼接内容。实现上加的是 `rfs::xxh64_state`
  （`rfs_dentry.{h,cpp}`：reset/update/digest，96B 状态、纯值类型），**不是另起一套
  哈希**：`tests/host/xxh64_stream_test.cpp` 用公开向量（`""`/`"a"`/`"abc"`）+
  长度 0..200 全扫 × 4 种切分（1B/7B/32B/63B）+ 4K/64K/2MiB × 4096B·88B 分段·
  两段不连续，全部与 `xxh64_seed0` 逐位一致（ASan/UBSan 零报告）。`xxh64_seed0`
  本身一字节未改，dentry 名字哈希回归面不变。

- **M1 硬指标达成证据（宿主侧，已实测）**：
  · `make init.elf -j"$(nproc)"` 零错误；`nm init.elf` 确认
    `W init_leave_with_log_sink`、`rfs::xxh64_reset/update/digest` 均在链接产物里
    （weak 但仍定义 ⇒ `leave_with_log.cpp` 的空弱符号判定不会误判"未接线"）。
  · **宿主真 sink 演练**（`tests/host/m1_sink_harness.cpp`，链接生产
    `leave_with_log_sink.cpp`，不 mock）：64MiB fresh 卷与 32GiB fresh 卷上
    `rc=0`、`size=2097240`（88 + 2MiB）、`xxh64=48092fd3c6b23b8b`，与工具内独立的
    一次性 `xxh64_seed0`（连续副本）**完全相同**；重复运行同卷（open 已存在 +
    truncate(0)）结果一致。
  · **宿主读回**（`tests/host/ravenfs_readback_verify.cpp`，数据面只读；挂载仍会写
    卷生命周期收据，见 §W7.7）：
    `READBACK len=2097240 xxh64=48092fd3c6b23b8b`，带期望值参数时退出码 0；
    故意给错 len / 错 hash 时退出码 1（负例已验）。
  · **边界**：`hdr == nullptr` 退化分支（头取 payload 前 88B）与 `payload_bytes == 0`
    （只写 88B 头）两种模式均 rc=0，读回 len/hash 与独立期望一致。
  · **失败不谎报（负例实测）**：harness 的 `corrupt` 模式在 payload 写完之后、回读
    阶段的一次设备读里翻一个字节 → sink 打印
    `ravenfs sink: verify mismatch at off=393233`、返回 `-12`（`-RC_ERR_STATE`），
    **不打印** `log persisted` 行；harness 退出码 1（负例预期）。
  · **形态无关性**：fresh 64MiB / 32GiB 卷上 `/init.log` 落成 **direct**
    （32GiB：`direct_bit=1 data_root=580`）；把 64MiB 卷按 stride=3 打碎
    （占 5436 块，无 ≥2 块连续段）后同一 sink 走 **extent**
    （`direct_bit=0 data_root=70`，即映射树根），`rc=0`、hash 不变，
    `rfs_readback` 对两种形态都读回一致 —— 分块回读在 direct 与 extent 两种
    形态下都验过。
  · **回归**：w2（64MiB 25 项 + 32GiB 13 项）/ w3 / w4 / w6 全 PASS，w5 在
    fresh 镜像上 PASS（其中 1 张镜像触发 5a 的既有测试脆弱性，见下条），
    ASan/UBSan 全程零报告。
  · **未覆盖（交主会话 TCG）**：真 NVMe 路径、init.elf 现场、`##KSH_READY##`、
    以及「串口值与宿主读回值是同一份盘上数据」的端到端闭环 —— 由
    `tests/host/m1_accept.sh` 多轮取证。

- **验收工具与口径**（都是工作区文件，`tests/host/` 受 gitignore，见 §7）：
  · `tests/host/ravenfs_readback_verify.cpp` — 只读读回：
    `rfs_readback <img> [expect_len] [expect_xxh64]`，打印
    `READBACK len=%lu xxh64=%016lx`，不匹配退出码 1；编译命令写在文件头
    （与 selftest 同 g++/ASan 口径，含 `rfs_extent.cpp`）。
  · `tests/host/xxh64_stream_test.cpp` — 流式/一次性 XXH64 差分（见上）。
  · `tests/host/m1_sink_harness.cpp` — 真 sink 的宿主演练（normal/degrade/empty）。
  · `tests/host/m1_accept.sh` — 系统验收：每轮
    `mk-ravenfs-ns.sh --force`（UUID `5c9c74b8-…`＝真盘/共享镜像同值，重建**分支**卷）+
    `dev_tools/tcg-trace/tcg-trace.sh --timeout 300`；断言串口
    `leave_with_log: sink rc=0` 与 `ravenfs sink: log persisted size=… xxh64=…`，
    再跑 readback 解析 len/hash 并与串口值比对；逐轮打印 RESULT 与结论，
    **任一轮 `RESULT=KSHELL` 且校验通过即整体通过**（`-n` 默认 3 轮）。
- **多轮口径与 S-71 竞态引用（不把内核 bug 混进 FS 验收）**：内核侧 AP bringup /
  调度器 iret 帧竞态（`Docs/Debug/BUG_ap_bringup_iret_race.md`，master 树；
  对应 `Docs/Sched` S-71 🟡、`WRAITH.md` F2/MS-6）在 TCG 下随 init 时长上升而
  提高冻结率（纯空转即可复现，与 FS 无关）。因此 W7/M1 的系统验收按
  **「N 轮中取到 KSHELL 且该轮串口+读回全部校验通过」** 判定，脚本逐轮记录
  FAULT 轮并注明归因，不把 FAULT 当成 FS 失败、也不把 FS 通过写成内核已修。

- **已知/待办**：
  · **TCG/M1 现场取证待主会话**：`tests/host/m1_accept.sh -n 3`（前置
    `make init.elf && make initramfs`）。本轮未跑 TCG（任务分工），因此 §0 M1
    的「init.elf 正常启动到 `##KSH_READY##`」一项尚无本轮新证据。
  · **w5 5a 的既有测试脆弱性（非 W7 回归，数据正确性未受影响）**：首轮 w5 回归
    在 fresh 镜像上 5a FAIL（`append write-bytes ratio=1.63`），同一二进制在随后
    9 张 fresh 64MiB 镜像上 9/9 PASS（ratio 1.00、data_root 不变）。根因是 W5
    用例的"8 次重写换 run"**假设 hint 跨挂载前移**，而 W2 契约是「hint 初值 =
    数据区首块」（`rfs_alloc.cpp:48`）—— 每次新 entity 挂载 hint 复位，重写并不
    改变首个空闲块。而首个空闲块是「从数据区首块顺扫的第一块」，它可能落进前序
    用例（1MB/2MB 文件、被替换的 run、truncate 释放的区间）留下的**空洞**里，
    也可能紧邻 mkfs 的 Backup SB；一旦「该 run 起的 17 块」（1 旧块 + 8×64K 追加
    窗口）不连续空闲，首次追加就走"新 run + 拷旧数据"→ `data_root` 变化 → 该断言
    FAIL（现场 ratio=1.63 与"窗口里两处不连续、发生两次整段换 run"的算术吻合），
    而读回内容仍逐字节正确。
    隔离实验（/tmp，不入库）：人为占住 base+1/base+5/base+9 任一位置，
    append 0 即整段换 run（base 67→69/73/77）、ratio 1.01、数据一致 —— 与现场
    同族。**建议**由设计方决定是否给 5a 加硬化（改成"在单个挂载内推进 hint"
    或"显式挑 17 块连续空闲窗"），W7 不动 W5 用例。
  · 裁量点：回读缓冲用 **64KiB BSS 静态**（不占 init 栈、不占 2MiB 堆；
    单线程世界无重入），而非栈上大缓冲；失败路径一律先 close 让已写数据落一个
    自洽旧态，再返回负值（不谎报、不留半提交 inode）。


- **M1 现场验收结果（2026-10-28，主会话执行）**：`tests/host/m1_accept.sh -n 3`
  ——每轮固定 UUID 重建测试卷 → TCG（`--timeout 300`）→ 串口断言
  `sink rc=0` + `log persisted size=… xxh64=…` → 宿主 `ravenfs_readback_verify`
  读回 `/init.log` 并与串口值比对：
  · 3/3 轮 `RESULT=KSHELL`，`KSHELL=3/3 FAULT=0/3 PASS=3/3` → **M1 验收 PASS**；
  · 三轮 `size=2097240`（88 + 2MiB payload），xxh64 分别
    `fe37bd4dfdad603c` / `2992aabe0f76c49e` / `bb863814edc5f05d` —— **每轮不同**
    （ring_log 内容随启动变化），且每轮串口值 = 宿主读回值；
  · `sbinfo` 独立核验 12 项 OK（SB/位图/fr/dentry 几何一致）；
  · 说明：宿主的"逐字节比对"以「全文 XXH64 + 长度」实现（init 侧另做了**逐字节**
    全量比对，任何不一致即返回负值并打 `verify mismatch at off=…`）。

### W7.5 审核记录（2026-10-28）：inode 数据面 direct+tree + fr 用尽动态扩容

**为什么必须做**：真实 `/mnt/huge_data` 只要被上帝类 `grow_locked` 增过片就是 tree 态；
W1 的「非 direct 即 `RC_ERR_NOT_SUPPORTED`」会让真盘连挂载都被拒。同时 fr 起步容量 = 1 条、
inode 上限 = pieces×32 = 1024 —— 日志每天写一个新文件，约 1000 次启动即撞上限。

**god 对位**（只读参考 `../ravenfs/juvenile_god`）：

| 语义 | god 位置 | 本实现 |
|---|---|---|
| 两态解析 + 不变量校验 | `fs_allocator.cpp:598` `inode_data_plane_t::init` | `rfs_iplane.cpp` `iplane::init`（稠密无洞 / lblk 偶 / phys 偶 / length 偶>0 / Σ==pieces×2 / 物理不越位图区 + 两两不重叠） |
| idx→片基 + 片内偏移 | `fs_allocator.cpp:662` `locate` | `iplane::locate`（`lblk=idx>>4`，片基 `phys + ((lblk-lbase)&~1)`，偏移 `(idx&31)×256`） |
| 用尽增片 | `fs_allocator.cpp:696` `grow_locked`（2k 块、`block_alloc_hard(2k,1)`=8K 对齐、k 折半、邻接扩尾或插入、pieces+=k、fr+=32k、失败 `block_free` 退片） | `iplane::grow`（`alloc_aligned(2k,2)`；**先试物理尾 `occupy_tail`** 再常规分配；邻接合并 / 插入 `lblk=pieces×2`；先映射后 fr；失败退片 + 映射/pieces/fr 全复原） |
| fr 用尽 → grow → 重试 | `fs_allocator.cpp:742` `alloc` | `mount::alloc_inode`（fr `NO_INODE` → `grow(1)` → 重试；dentry_create 改走它） |
| 映射面重建 / direct 判定 | `ravenfs_juvenile.cpp:781` `all_sycn` ①a（794 `direct_single`、796-800 写 direct、802-817 建树换根、815 旧树释放） | `iplane::prepare`（单段 `[0,pieces×2)` → `RFS_IDP_CTL_PACK(1,phys)`；否则新根叶 + 逐 extent `extent_map`，`PACK(0,new_root)`；旧树节点延迟释放） |
| fr 区按条目数重分配 | `ravenfs_juvenile.cpp:820` ①b（838 `block_alloc_hard(blks,0)`=1 块对齐、`capacity=cnt`、换 SB、释放旧区） | `fr_allocator::sync`（`capacity != count` 或片数变化 → 新块，`snapshot_blocks` 多块、`capacity=count`、SB 换 `fr_ctl/count`、旧区延迟释放） |
| 提交顺序 | ①a/①b 结构 → 位图 → SB（最后） | 树节点 → fr 快照 → **再写一次位图**（覆盖提交期分配）→ `io.flush` → **单块 SB** → 释放旧结构 |

**实现落点**：
- 新增 `src/include/init/ravenfs/rfs_iplane.h` + `src/init/ravenfs/rfs_iplane.cpp`（映射面
  独立成层，不塞进 `rfs_mount.cpp`：mount 只做接线与 inode 读写）。
- `rfs_extent.{h,cpp}` **参数化** `bptree_kind{file_extent,inode_data}`（只换 256-bit 魔数，
  节点布局逐字节同构）；新增 `extent_release_tree_nodes`（只回收节点，数据片归映射面）。
  读节点必须按**期望种类**校验（两种都认 = 放过串树）。
- `rfs_alloc.{h,cpp}`：fr 多块快照（`snapshot_blocks`/`write_snapshot`）、`add_free_range`
  （grow 用）、`capacity()` 观察口；`sync()` 升级为元数据提交的唯一编排点。
  W2 的「超容量 → NOT_SUPPORTED」**作废**（那是单块快照时代的限制）。
- `blk_allocator`：新增 `meta_floor_` 硬 guard（= inode 数据面物理上界）。`data_start_`
  仍含当前 fr 区 + root dentry（扫描起点，保守）；**旧** fr 区 / 旧 dentry 根是可以回收的
  元数据空洞，不能因为落在 `data_start_` 之下就永久钉死——这正是「物理尾邻接 grow」
  在 mkfs 布局（fr 区紧贴 inode 平面尾）上能成立的前提。

**同步后的形态判定（证据值）**：`ctl = PACK(1, base)` ⇔ 仅一条 extent 且
`lblk==0 && length==pieces×2`（w75 用例 2：direct=1、ctl_ptr=2）；否则 `PACK(0, 新根)`
（用例 3：direct=0、两/三条 extent、新根每次 sync 整棵重建）。

**宿主证据（`selftest <img> w75`，fresh 64MiB / ASan+UBSan）**：

| 用例 | 关键数据 | 结果 |
|---|---|---|
| 0 基线 | pieces=32 / inodes=1024 / 单 extent / direct / fr{1,1023} | PASS |
| 1 1023→grow（邻接） | spacer 4 块 + 1022 文件抽干 fr → 第 1024 个 `ino=1024`；**pieces 33**、ext=1、inodes=1056、fr 余 31；g1022 读回一致；`dentry_tree_stats` entries=1024/depth=2/11 叶 | PASS |
| 2 邻接 grow → direct | sync 后 `ctl.direct=1`、`ctl_ptr=2`、pieces=33（单段 `[0,66)`） | PASS |
| 3 碎片 grow → tree → 重挂载 | 占住物理尾块 → grow#2 `ino=1056`、**pieces 34**、ext=2；sync 后 `direct=0`、ctl.ptr=新树根（布局相关，样本 150）；重挂载读回 g1054 逐字节一致、跨 extent inode 1056 直读/直写一致、继续建 5 文件（片数不变、fr 正常扣减） | PASS |
| 4 fr 区扩容 | 隔一释放 inode → **entries=545 > capacity 1** → sync 换区：blocks 1→**3**、capacity=545；重挂载 entries/capacity/blocks 一致、contains 判定正确 | PASS |
| 5a 卷满 grow | 真·卷满（含 `[meta_floor,data_start)` 空洞）→ `RC_ERR_NO_BLOCK`、pieces 35/3 extent/fr 条目数全不变 | PASS |
| 5b 树重建 IO 注入 | 注入后 `sync=RC_ERR_IO`、盘上仍 pieces 34 / 旧树根不变；清障后同一 mount 重试 `RC_OK`、盘上 pieces 35 | PASS |
| 6 不变量负例 | 破坏根节点魔数 → `RC_ERR_STATE`；还原后 `SB.pieces +1`（Σ≠pieces×2）→ `RC_ERR_STATE`；中间态可正常挂载 | PASS |

回归：w2（64MiB 25 项 + 32GiB 13 项）/ w3 / w3b / w3c / w4 / w5 / w6 全 PASS；
`ravenfs_fr_unit_test` **更新后** PASS（超容量语义从 `NOT_SUPPORTED` 改为换区扩容，
测试改成断言 `sync=OK && capacity≥count && 重挂载逐条一致`）；`m1_sink_harness normal`
仍 rc=0（同一镜像两次不同名字、读回 len/hash 一致）；ASan/UBSan 零报告；
`make init.elf -j` 零错误（只有 Ktemplats.h 既有 `-Wreorder` 警告）。

**边界 / 未覆盖**：
- **不做 mount 期压实**：tree 态只在映射本身变成单段时才写回 direct；不会像 god
  `inode_plane_set_direct` 那样把散片搬到连续区（那是离线压实流程）。
- **sync 期换 fr 区需要 1 个空块**：卷满 + fr 条目数恰好变化时 `sync` 会
  `RC_ERR_NO_BLOCK`（旧 SB 保持有效 = 只丢本轮元数据更新，不双引用）。稳态
  （条目数不变）原地重写、不分配。
- **旧 fr 区 / 旧树节点在 `meta_floor_` 之下时只能泄漏**：inode 平面物理上界以下的
  位置在 tree 态可能高于旧元数据块；这些块 free 会被 guard 拒绝（只泄漏，不双发）。
- **tree 深层未实测**：inode 映射树 337 阶，1 片=2 块；depth 2 需 >337 条 extent
  = >337 次**不邻接** grow（≈ 674 块数据面片，64MiB 测试卷放得下但用例没造）。
  代码路径复用 W6 的 split/balance，未单独覆盖。
- **inode 上限**仍是「片数×32」：grow 每次 +1 片（+32 inode），卷满时返回
  `NO_BLOCK`——不是无限扩容，只是把 1024 上限变成按需增长。

### W3 补：dentry 多级 B+tree + 权限 + 日志命名（2026-10-28，真实负载要求）

- **为什么撤销"推迟"**：真实负载是 Linux ko + god 类离线工具，卷上可能早已是多级
  dentry 树；只认根叶会导致连挂载/查找都被 `NOT_SUPPORTED` 拒绝。
- **实现**（逐条对位 god，函数/行号见 commit message）：`tree_walk`（每层根/非根
  角色校验 + 严格上界路由 `hash_max`）、`inner_node_lookup`、`node_max_hash`、
  `node_meta_init`、叶/内分裂 63/64、`parent_apply`、`new_root_inner`、父 hint 链
  刷新；节点 2 块 8K 对齐（W6 `alloc_aligned`）；提交顺序与回滚（预算池一次性
  预留"树高+1"块、journal 8K 原貌、孩子改父的确定性撤销、根 inode 最后提交）。
  额外修复自查发现的预算块泄漏（未用预算归还）。
- **证据**：w3b 400 文件（depth2/leaves4，400 全命中，160 次逐写位置注入回滚，
  重挂载一致）；w3c 造树 → 叶裂+根生长（+4 块）与内节点分裂+新根（depth3，
  +6 块）；900 文件 probe；权限全量核（uid=0/gid=0/0744/REGULAR/nlink1/size0）。
- **权限**：新建固定 `uid=0/gid=0/mode=0744`；`open` 解析**不做 x 权限检查**
 （驱动无权限模型），代码注释显式声明。
- **日志命名**：`init_log_<16hex>.txt`（29B），盐 = xxh64(rdtsc, mileage,
  record_count, payload_bytes, attempt)；撞旧文件（size>0）→ close 重算盐重试
  ≤8 次；不覆盖旧日志。M1 复验 3/3 轮 KSHELL，名字两两不同且各自读回一致
 （`d35e…` / `8168…` / `9567…`）。
- **新增已知边界**：目录 owner inode 的 `size/link_count` 未维护（真实目录语义
  需补，建议尽快单列）；>40B 长名仍 `NOT_SUPPORTED`；无 unlink ⇒ 日志只增不删
 （约 1000 次启动撞 inode 上限——注意：该上限将由 **W7.5** 动态扩容消除）；
  叶只增不减 ⇒ 未移植欠载平衡/根收缩；父链只维护不消费（供 fsck/调试校验）。

- **TCG 现场验收（2026-10-28，主会话执行）**：`m1_accept.sh -n 3` —— 3/3 轮
  `RESULT=KSHELL`，日志名 `init_log_dbf7…/fe79…/26c9….txt` 两两不同，串口
  name/len/hash 与宿主按名读回逐位一致；W2(64M/32G)/w3/w3b/w3c/w4/w5/w6/w75
  宿主全 PASS（ASan/UBSan 零报告）；`sbinfo` 对 w75 产生的 tree 态卷独立核验通过
 （`inode_data_ctl … tree`、`fr entry_count=545 capacity=545`、crc OK）。

### W7.6 审核记录（2026-10-28）：名字数据面只读 + owner size

- **触发（vfio 真盘实测）**：mount 成功（`lbs=4096 world_base_lba=1 total_blocks=488378645
  inode_pieces=14608 inodes=467456 root_dentry=0`、inode 面 direct）后，sink 的
  `open(init_log_…txt)` 返回 **rc=-14（`RC_ERR_NOT_SUPPORTED`）**。静态定位：
  `rfs_dentry.cpp leaf_validate()` 对任何 `name_len > 40` 的既有条目一刀切
  `NOT_SUPPORTED`；真盘根目录 17 条里有外置长名 ⇒ `dentry_lookup` 直接失败
  （不是 `NOT_FOUND`，所以 `entity::open` 连 create 分支都没进）。
- **实现（god 对位）**：
  · `rfs_nameplane.{h,cpp}`：解析 `raven_dir_Inode_t.name_data_ctl`（direct(1)/tree(0)
    + 51 位 ptr，全 1 = 空态）+ `name_data_piece_count`；tree 态复用 W6 extent 轮子
    （`bptree_kind::name_data` ↔ `NAMEDATA_EXTENT_MAGIC1..4`，**无第二份树实现**），
    逐条校验稠密无洞 / lblk 偶 / 8K 片对齐 / Σlength == pieces×2 / 物理不重叠且 <
    bitmap_start；`read()` 按 4K 块分段（≤512B 尾、跨至多 2 块）。
  · `dentry`：`entry_name_cmp` / `full_entry_name` 回读外置尾部（读失败保守判大，
    god 同款）；`leaf_validate` 改为校验 `full_char_remain_offset` 边界（不再
    NOT_SUPPORTED）；全树 stats 的 `last_name` 扩到 552B 并走完整名字序；
    `parse_root_name` 读路径上限 552B，`dentry_create` 显式拒绝 >40B（`NAME_LEN`）。
  · `dentry_create` 末尾补 owner 目录 `size++`（先计数落盘 → 再提交条目；条目提交
    失败时把计数写回原值 + 回滚树 + 归还 inode 槽）。`link_count` 只在建子目录时
    变，trimmed 无 mkdir ⇒ 不动。
- **证据（宿主，god 自己写的长名卷）**：`truncate 64M + mkfs.ravenfs -f` 后跑
  `ravenfs/build/tests/ravenfs_juv_insert`（插入 300 条 41..552B 长名），再用本项目
  w76 套件：名字面 **tree / 10 extents / 10 pieces**，300 条长名全部命中、不存在
  长名 `NOT_FOUND`、>40B create `NAME_LEN`、短名混排插入后全树 stats 通过、重挂载
  仍命中、副本上 `pieces+1` → 挂载 `RC_ERR_STATE`。写完后用 god 的**只读审计**
  (`ravenfs/build_v20/audit/audit`) 复核：`[VERDICT] PASS errors=0 warnings=0`
  （`namedata=0`、`NAMEDATA[owned=22 alloc=22 …]`、`DIR size` 与条目数一致）。
- **回归**：w3 / w3b（含 160 次逐写位置 IO 注入回滚）/ w3c / w4 / w5 / w6 / w75 /
  w2(64M,32G) 全 PASS；M1 sink harness 两文件不同名 + 读回一致（目录 size 0→1→2）；
  `make init.elf` 零错误。
- **边界**：名字数据面只有读路径（trimmed 不建长名，>40B 仍 `NAME_LEN`）；名字面
  fr 树/grow/尾部写未移植；`link_count` 不维护（无 mkdir）；长名尾读取失败按 god
  保守判大（不误判命中）。
- **vfio 真盘现场（2026-10-28，`logs/vfio-tcg_testlog3.txt`）**：
  · 先修 NVMe BAR0 探测：原 `probe_bar0` 只看**低 dword** 判"未分配"，OVMF 把 64 位
    BAR 放在 4GiB 对齐的高地址时低 dword 恰为 0 ⇒ 真盘被当成没 BAR 跳过。改为按
    `lo | hi<<32` 合成地址判空，并打印 `id / cmd / pa / bytes / mask` 诊断。
  · 真盘：`NVMe 0:4.0 id=15b7:5017 BAR0 pa=0xc000000000 bytes=0x4000`（WD SN5000）；
    `nvme1n1 bs=4096 magic=1 uuid_match=1`；mount `total_blocks=488378645
    inode_pieces=14608 inodes=467456 root_dentry=0`、inode 面 direct。
  · 名字面：`mode=direct extents=1 pieces=1 bytes=8192`（真盘比 god 测试卷更简单，
    两种形态各有一份证据）。
  · sink：`log persisted name=init_log_d47e9aa3cc631ae8.txt size=2097240
    xxh64=d391d9738da838aa`，`sink rc=0`。
  · **宿主回挂复核（设计方验收口径）**：把盘从 vfio 解绑、绑回 nvme 并挂到
    `/mnt/huge_data` 后，文件按名可读；`stat` 字节数 = 2097240；`xxh64sum` =
    `d391d9738da838aa`，与串口逐位一致 ⇒ **M1 在真实盘上过关**。
    文件头 88B 也核对：`LWL1 / version=1 / header=0x58 / payload=0x200000 /
    total=0x200058 / records=0x96(150)`。


## 7. 顶层调整记录（2026-10-28，分支 init/trimmed-ravenfs）

移植期隔离三件套（设计方拍板，AI 执行）：

- **分支/worktree**：`init/trimmed-ravenfs` @ `../kernel-rfs-port`。WBS 各 W 项的
  commit 都落该分支，不污染 master；后续 W2+ 开发均在该 worktree。
- **测试卷隔离**：分支专属镜像 `VMresources/ravenfs-data-rfsport.img`
 （`mk-ravenfs-ns.sh` + `RAVENFS_NS_IMG`/`RAVENFS_NS_UUID` 生成，稀疏仅 ~1.3M）。
  **UUID 与真盘 /mnt/huge_data 及共享镜像 `ravenfs-data.img` 相同**
 （`5c9c74b8-ee5b-4c6a-a14c-fcf07cd255fd`）——设计方 2026-10-28 明确要求"环境
  相似"，使 boot.cfg / 测试卷 / 真盘三处标识一致，避免"UUID 不匹配"造成假阴性。
  隔离靠**镜像本体**而不是 UUID：分支 TCG/CI 一律显式带
  `RAVENFS_NS=…/ravenfs-data-rfsport.img`，共享镜像一字节不动；忘带 = 落到共享
  测试卷（仍是测试数据，不是真盘）。⚠️ 同 UUID 的代价：在真机上以裸机/直通方式
  启动本构建会命中真盘，需自行确认分区的挂载状态。
- **M1 验收脚本**：`tests/host/m1_accept.sh` 默认 `UUID` 同步为 `5c9c74b8-…`，
  每轮仍用 `mk-ravenfs-ns.sh --force` 重建**分支镜像**，不碰共享卷。
- **构建独占**：`initramfs-builder` 的 `PROJECT_ROOT` 缺省 = config 所在目录
 （config 不再写死绝对路径）；`tcg-trace.sh`/`kvm-run.sh`/`run-ci.sh` 的 kernel
  产物路径改为**脚本所在仓库根**（`REPO_ROOT`），`BASE` 只管共享资源
 （VMresources/host_tools/edk2）。worktree 里跑验证即测该树构建，不串 master。

已知欠账（本次顺带发现，待设计方决策）：

- `.gitignore:49` 的 `*.cmake` 通配误伤 `cmake/{toolchain,compile-options,interface-flags}.cmake`
  ——构建必需却未入库（worktree 里需从 master 手工复制）。
- `unifont_embed.cpp` 的 `.incbin` 输入 `src/console/assets/unifont_{plane0,width}.bin`
  因 `.gitignore` 的 `tests/` 规则整体未入库——**kernel.elf 的构建依赖未跟踪文件**。
- `src/memory/{Makefile,cmake_install.cmake}` 是 CMake 生成物却被跟踪，含绝对路径，
  任何非 master 路径的源码内构建都会弄脏它们。

---

## 8. W3–W7 执行计划与验收门（2026-10-28，设计方指令）

**红线（不可缩水）**：文件数据形态的 **inline / direct / extent 三种组织形态全部真做**——
W5 的 inline↔direct 全语义、W6 的 extent B+tree map/unmap（左融合、unmap 三分支）与
punch/truncate 通用，一律不裁剪。其余任何需要缩水的地方，先列出与设计方共同商定。

**统一验收门（每个 W 全过才允许 commit）**：

1. `make init.elf` 零错误（源码内构建，产物落工作树根）；
2. 宿主测试：对应自测/单测 PASS + ASan/UBSan 零报告（`tests/host/`，刻意 gitignore，只存工作区）；
3. **系统测试（业务舞台）**：TCG 跑真实 `init_leave_with_log` → `init_leave_with_log_sink`
 （`src/init/util/leave_with_log.cpp` 正式路径），串口断言该 W 的 stage 标记/rc 且无 panic；
   W3–W6 sink 一律返回负值（载荷尚未完整落盘，不谎报成功），W7 才允许 rc=0；
4. 宿主对镜像的独立核验（`sbinfo` / `rfs_freeruns` / 专用 verifier，或直接比对文件字节）。

| W | 交付 | 系统测试（sink stage） | 宿主验收增量 |
|---|---|---|---|
| **W3** | `rfs_dentry`：XXH64、根叶 lookup/insert（不分裂）、创建 inode 的 guard/回滚 | sink 在 fresh 卷上 lookup `/init.log` → 断言 NOT_FOUND（stage ok），rc 仍负 | 空根插入→lookup 命中；重复插入 EXIST；满叶 NOT_SUPPORTED；失败回滚无残留；哈希与真实现对拍 |
| **W4** | `entity`：open(create)/close/dtor 兜底、sync（位图→fr→SB→flush）、truncate(0) | sink 经 entity 创建空 `/init.log` + close + 重挂载 open 命中，rc 仍负 | create→close→重挂载→open 命中；重复 open BUSY；sync 后 sbinfo 几何一致；truncate(0) 后 size=0 |
| **W5** | `rfs_file`：inline/direct 全语义 pwrite/pread（跨态转换、部分块 RMW、洞零垫底、尾锚定扩尾、无 O(n²) 重拷） | sink 写 88B 头 + 2MiB 载荷（走真实 payload），rc 仍负；stage 标记 | 88B inline→+2MiB direct；覆盖写/扩尾/洞读零；逐字节读回；append 计数不重拷 |
| **W6** | extent 回退：B+tree map/unmap（左融合/三分支）+ punch/truncate 通用 | sink 在碎片化卷上写 2MiB（direct 分配失败→extent），stage 标记 | 碎片卷 pwrite 成功；punch 读零；truncate 缩容释放；树节点读回校验 |
| **W7** | `leave_with_log_sink` 正式写 `/init.log` + 端到端 | sink 走完整写路径返回 **0**；串口 `##KSH_READY##` | 宿主读回 `/init.log`，与 ring_log 快照（88B header + 2MiB payload）**逐字节一致**（M1 全指标） |
| **W7.5** | inode 数据面 direct+tree + fr 用尽扩容（参考 god：`fs_allocator.cpp:696-740` grow_locked、`ravenfs_juvenile.cpp:800-880` flush/映射重建与 fr 区重分配、`Bptree_inode_data_extent_*` 节点） | 系统测试：填满 inode 后 grow 仍能写新日志（tree 态重挂载可读），sink 继续返回 0 | 宿主：1023→grow→碎片→tree→重挂载读写；fr 区扩容；回滚注入；W2–W7 回归 |

---

### W7.7 卷生命周期回写（2026-11-07，设计方要求）

**背景**：`../ravenfs/linux/super.c` 的 ko 侧会维护 `latest_mount/syn/umount` +
`system_mount_counter/time_accumulate` + `abnormal_shutdown_counts`；裁剪版驱动此前
**一处都没写**，所以 sbinfo 在真卷上只能看到 mkfs 留下的 0 哨兵，或出现
`latest_syn > latest_umount → WARN 非正常关机` 的假警报（2026-11-07 实盘即如此）。

**规则**（`mount::write_lifecycle`，`src/init/ravenfs/rfs_mount.cpp`）：

| 时机 | 写入 | 备注 |
|---|---|---|
| 挂载成功（`boot` 尾部） | `latest_mount_time=now`；`system_mount_counter++`；若 `latest_mount != 0 && max(latest_mount, latest_syn) > latest_umount` → `abnormal_shutdown_counts++`；`mount_start_s=now` | 上次会话缺收据才记异常；`latest_mount` 也参与判据，覆盖"挂载后未落盘即掉电" |
| 干净卸载（`shutdown`，`mounted==true`） | `latest_umount_time=now`；`latest_syn_time=now`（**对齐同刻**）；`system_mount_time_accumulate += now - mount_start_s` | 设计方口径：本驱动不做 30 s 周期 syn 戳，`latest_syn` 就写最后一次干净卸载时刻 |

**纪律**（与 ko 侧对位）：

- 只写 Primary SB（设备字节 0），Backup SB 不随动；`born`、`tools_mount_*` 一个字节都不碰；
- 写前重读 SB + 重验 magic/version/crc32，验不过拒写（绝不把已损坏的 SB 重新盖章）；
- 无墙钟（`platform_time_now` 的 `posix_s == 0`）→ 整笔跳过，保留旧值；
- 写失败只降级（`platform_log`），不改挂载/卸载结果；
- `boot` 失败回滚与重复 `shutdown` 不写（`mounted` 闸门）；
- 写完后把盘面副本采纳回 `mount::sb`，后续 `sync` 不会把生命周期字段抹回去。

**代价**：挂载/卸载各 1×4K 写 + 一次 `flush`（与 Linux 侧一致）。数据面语义不变，
但"挂载全程只读"的旧说法作废 —— 仅 `mount::boot` 的**校验阶段**只读。

**验收**：

- 宿主 `selftest <fresh64MiB.img> life`：干净挂载/卸载、`latest_syn == latest_umount`、
  伪造掉电会话后 `abnormal_shutdown_counts += 1`，全 PASS；
- panic.elf（TCG，`panic.mvp=1`）`panic.dump=1` 全量转储 8.59 GB → `rc=0` →
  `panic_rfs: unmounted (dma pages returned=260)`；随后 sbinfo：
  `system_mount = 2 次 / 24 秒`、`state = 干净卸载历史`、`checks: 12 ok, 0 warn`；
- 同一镜像改前基线：`latest_* = never(0)`、`system_mount = 0 次`。
