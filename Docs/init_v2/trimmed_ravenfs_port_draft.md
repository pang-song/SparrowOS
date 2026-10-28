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
  rfs_alloc.h        block(1 分片) + inode 数据面 + fr（W2）
  rfs_dentry.h       dentry 查找/插入（W3）
  rfs_file.h         inline/direct/extent 数据面（W5/W6）
src/init/ravenfs/
  rfs_platform_init.cpp   init.elf 钩子：page_allocator_v2 + PHYACC_VA
  rfs_io.cpp              blk::device + 64KB DMA scratch；4K/8K/批量
  rfs_mount.cpp           SB 三连验 / 几何 / 位图 / inode 平面 direct / root inode
  rfs_alloc.cpp           位图/单分片区间分配 + inode fr
  rfs_dentry.cpp          XXH64 + 根叶查找/插入
  rfs_file.cpp            direct（W5）/ extent（W6）/ punch/truncate
  entity.cpp              公共头实现：open/close/read/write/sync/析构兜底
src/init/util/
  leave_with_log_sink.cpp 弱符号实现（M1 接线点）
src/tests/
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
    src/tests/ravenfs_trimmed_selftest.cpp src/init/ravenfs/*.cpp \
    -o /tmp/opencode/rfs_selftest   # 平台钩子用 host 版，不含 rfs_platform_init.cpp
/tmp/opencode/rfs_selftest /tmp/opencode/rfs64.img

# TCG（M1 最终验收）
# 本分支固定带 RAVENFS_NS：分支专属测试卷 ravenfs-data-rfsport.img
# （UUID=73677232-1dff-4e88-b205-c95a75ac6177，与真盘 /mnt/huge_data 的
#  5c9c74b8-... 刻意不同 → 分支构建在真机上只会"未找到 UUID"安全跳过）
RAVENFS_NS=/home/PS/PS_git/OS_pj_uefi/VMresources/ravenfs-data-rfsport.img \
  Tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'

# 宿主读回
../ravenfs/tools/sbinfo/sbinfo /home/PS/PS_git/OS_pj_uefi/VMresources/ravenfs-data-rfsport.img
```

---

## 4. 拟简化项（**待设计方拍板**）

| 项 | 建议 | 理由/影响 |
|---|---|---|
| **block 分配器** | **已拍板（2026-10-28 二次拍板，覆盖初版"全量内存位图"）：单 4K 位图窗口 + hint，直接切窗返还** | 全量位图 1MiB 的 DMA 常驻在 panic 现场最不可预期（W1 审核必修 1 即前兆：2MB init 堆塞不下、OOM 是 `__builtin_trap`）；窗口 = 1 页，失败率最低；顺序写每 128MiB 才换一次窗，init/panic 性能不敏感；盘上位图格式不变 |
| 长名 >40B / 名字数据面 | **推迟**；>40B 返回 `RC_ERR_NAME_LEN` | init.log / panic.dump 都是短名；省掉 name_data_plane + fr 两棵树 |
| dentry 分裂 / 内节点 | **推迟**；只支持单层根叶（≤126 项） | 每卷文件数个位数；满/深树返回 `NOT_SUPPORTED` |
| 嵌套目录 / mkdir | **推迟**；只解析根目录下的文件 | M1/M2 都写根目录；省掉目录树遍历 |
| extent 回退 | **待定**：M1 可先 direct-only（分配不到连续段 → `NO_BLOCK`），W6 补 extent | 32GiB 顺序 dump 在专用卷上 truncate(0) 后可连续；碎片卷则必须 extent |
| punch_hole / truncate 通用 | **推迟**；只做 `truncate(0)` | dump 前重置；punch 是运维接口 |
| 512e | **推迟**；只保证 4Kn（保留按 LBS 换算的代码） | 当前 32GiB NS 是 4Kn |
| inode 平面 tree 态 | **推迟**；只支持 mkfs 的 direct 态 | 本卷 1024 inode 上限；不扩容 |
| **inode 数据面翻译结构** | **不在 trimmed 范围**（与上一行同一结论） | 考古核实（2026-10-28）：真实现的翻译面是**有序动态数组**（append-only），并非红黑树；盘上 B+tree 映射面只存在于 tree 态，mount 见 tree 态即 `RC_ERR_NOT_SUPPORTED`（W1 落地）。direct 态 idx→块纯算术，无翻译动作 |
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
- **已知**：`src/tests/` 被 `.gitignore:94` 的 `tests/` 规则整体忽略；selftest 目前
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
  · `src/tests/rbtree_stress_test.cpp`——`Ktemplats::RBTree` 随机差分 vs `std::set`
    （insert/erase/find/中序序列/size）+ fr 主从双树用法镜像（同一元素集挂两棵
    不同序树、成对增删）。**3 seeds × 20 万操作零 diff**，ASan/UBSan 零报告。
    背景：仓库此前只有 `kspace_vm_table_test.cpp`（插 1 万节点 + 打印/搜索/删除
    的演示），没有对树本身的差分验证。
  · `src/tests/ravenfs_fr_unit_test.cpp`——fr 原语差分 vs 朴素参考模型（直接按
    god `inode_data_plane_t` 语义实现）：60 次分配 + 周期 sync/重挂载回环、
    3000 次随机 alloc/free_inode/contains 逐操作比对 dump/free_inodes、超需求
    `NO_INODE`、超容量 sync `NOT_SUPPORTED`（只泄漏不改盘）、重启回到最后成功
    落盘态、load 负例（magic / crc / 条目数失配 → 对应 RC 码）。**全 PASS**，
    ASan/UBSan 零报告。
  · 测试期自身发现两处测试写法陷阱（非实现缺陷）：双树必须按 `insert_both`
    语义"主树成功才插从树"（否则重复 base 会以新 len 污染从树）；块补丁必须
    走 `io_.read_block/write_block`（world_base_lba=1 的换算，手算 `blk×lbs`
    会偏一整块）。
  · 两个测试文件位于 `src/tests/`，受 gitignore 限制（§7 欠账），目前只存在
    工作区——是否入库由设计方定（`git add -f` 或加 `.gitignore` 反例外）。
- **已知限制**：fr `sync` 的"快照区→SB 计数"两次写之间存在掉电窗口（仅
  `entry_count` 变化时），崩溃后重挂载报 `RC_ERR_STATE`——可用性损失、无双引用，
  trimmed 使用面极罕见；4K 栈缓冲（boot 流式自检 / fr load/sync）依赖 init 栈
  深度，TCG 已过。
- **已知欠账**：自测文件 `src/tests/` 仍被 gitignore（见 §7），W2 用例只存在工作区。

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

## 7. 顶层调整记录（2026-10-28，分支 init/trimmed-ravenfs）

移植期隔离三件套（设计方拍板，AI 执行）：

- **分支/worktree**：`init/trimmed-ravenfs` @ `../kernel-rfs-port`。WBS 各 W 项的
  commit 都落该分支，不污染 master；后续 W2+ 开发均在该 worktree。
- **测试卷隔离**：分支专属镜像 `VMresources/ravenfs-data-rfsport.img`
 （`mk-ravenfs-ns.sh` + `RAVENFS_NS_IMG`/`RAVENFS_NS_UUID` 生成，UUID 固定
  `73677232-1dff-4e88-b205-c95a75ac6177`，稀疏仅 ~1.3M）。与真盘
  `/mnt/huge_data`（`5c9c74b8-...`）UUID 刻意不同 → 分支构建在真机启动只会
  "未找到 UUID" 安全跳过，绝不 raw 写真卷。共享镜像 `ravenfs-data.img` 一字节
  不动，master TCG/CI 行为不变。**本分支跑 TCG/CI 一律显式带
  `RAVENFS_NS=…/ravenfs-data-rfsport.img`**（忘带 = 找不到卷红测试，无数据风险）。
- **构建独占**：`initramfs-builder` 的 `PROJECT_ROOT` 缺省 = config 所在目录
 （config 不再写死绝对路径）；`tcg-trace.sh`/`kvm-run.sh`/`run-ci.sh` 的 kernel
  产物路径改为**脚本所在仓库根**（`REPO_ROOT`），`BASE` 只管共享资源
 （VMresources/host_tools/edk2）。worktree 里跑验证即测该树构建，不串 master。

已知欠账（本次顺带发现，待设计方决策）：

- `.gitignore:49` 的 `*.cmake` 通配误伤 `cmake/{toolchain,compile-options,interface-flags}.cmake`
  ——构建必需却未入库（worktree 里需从 master 手工复制）。
- `unifont_embed.cpp` 的 `.incbin` 输入 `src/tests/assets/unifont_{plane0,width}.bin`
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
2. 宿主测试：对应自测/单测 PASS + ASan/UBSan 零报告（`src/tests/`，刻意 gitignore，只存工作区）；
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
