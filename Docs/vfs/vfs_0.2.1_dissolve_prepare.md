# VFS 0.2.1 initramfs 溶解施工指导（draft）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 更新：2026-12-15
>
> **进度校准（2026-12-15，PM · 收口）**：A1–A3、B0–B6 已全部落地。
> - B5.2 已按 `Docs/MemoryManagement/uelf_three_host_lazy_load_draft.md` 完成
>   H-1..H-5 三宿主懒加载重构（`e988f7f9` / `a84c9506` / `27d171e7` /
>   `2a36a32d` / `7abc7d5c`）：Inode / private_file_t / pure_mem_t 三窗口，装载期
>   只建 UMMU interval/binding，运行期靠 #PF 懒加载，H1 image/seed host 已淘汰。
> - B5.1（kshell script 迁 VFS，`d37b05d1`）与 B5.3（netdev/r8169 固件迁 VFS，
>   `92cf8cde`）已完成。
> - B4（`64672f49`）已在溶解后用 FPA `free_range` 归还原始 initramfs 页并验证
>   free_pages 差值；B6（`16ab8315`）已退役 v0 parser / 旧 `fs_format.h` / 旧
>   builder 并收口文档与测试。运行期消费者已全部脱离 `initramfs_lookup` /
>   `asset_names::initramfs`。
> 定位：给新会话的**施工路线图**。记录已拍板决策、当前代码事实、分阶段改动与验收口径；
> 不是接口契约。镜像/配置契约见：
> - `Docs/fs/initramfs_format/format_v2_draft.md`（镜像格式 v2，`header.version == 1`）
> - `Docs/fs/initramfs_format/builder_config_v2_draft.md`（builder JSON 契约）
> - 旧 v0 格式说明存档：`Docs/fs/initramfs_format/initramfs_format.md`
>
> 开工前先读 `Docs/CONSTITUTION.md`（构建/提交/验证纪律）与 `Docs/LockDiscipline.md`。

---

## 0. 最终目标（一句话）

`initramfs.img` 在 `kernel_start` 里、VFS `dcache`/`inode_hash` 两张哈希桶分配好之后，
被溶解进 `kshell_view` 的 tmpfs 根；随后**原始 initramfs 物理内存彻底释放**；
运行期不再有第二条 initramfs 查表路径。

同时完成“辞旧”：

- `init.elf` 对 `/kernel.elf`、`/ksym_kernel.ksym`、`/panic.elf`、
  `/raw_hampper_reasearch.cfg`、`/boot.cfg.blob` 的借用/部分复制全部收口；
- 移除 `kimg` 资产与 `ksymbols` 资产；
- `/boot.cfg.blob` 和 `/ksym_kernel.ksym` 不进入 VFS 根；
- 其余文件（含 `/kernel.elf`、`/panic.elf`、`/raw_hampper_reasearch.cfg`）
  正常进入 tmpfs 根，供用户态读取/做边界测试。

---

## 1. 已拍板决策（不可重新发明）

| # | 决策 |
|---|---|
| D1 | init.elf 的动作叫“借用/部分复制”，不是“解包”；不得把借用缓冲作为跨世界资产留下 |
| D2 | `/kernel.elf`：允许短命借用缓冲加载；**删除 `owner->p_paddr = pa` 回写**；元数据走正式 `init_to_kernel` 资产；**移除 `kimg` 资产并归还借用页** |
| D3 | 低半段（`.ap_bootstrap_text/rodata/data/stack` + `.panic_trampoline`）：Phase 3a 直接拷到固定物理地址（`0x4000..0x7fff`、`0x80000`）；kernel 只按正式资产描述做映射，不再读 ELF 文件 |
| D4 | `/panic.elf`：保持原位借读 + PT_LOAD 拷入 `panic_property` 页；**没有整文件副本**，无需归还；原始镜像释放后不受影响 |
| D5 | `/ksym_kernel.ksym`：不进入 VFS；由 kernel 在 **`mem_init()` 返回后立即** 从原始 initramfs 复制到独立连续物理区间，页状态 `kernel_persisit`；kernel `.bss` 放静态结构指向该私有区间；随后初始化 `ksymmanager`；移除 `ksymbols` 资产 |
| D6 | `x86_vecs_deliver_mgr` 里的 `ksymmanager::name_at(token->func)` 校验**保留**，因此 ksymmanager 必须在任何 `alloc_vec` 调用之前就绪 |
| D7 | `/raw_hampper_reasearch.cfg`：init Phase 2.5 原位借读解析成 `g_rh_cfg` POD，不留指针；无副本可归还；该文件正常进入 VFS |
| D8 | `/boot.cfg.blob`：Phase 2.5 拷贝到专属 `panic_property` 物理页；`panic_bbs_t.boot_cfg_pa / boot_cfg_size` 是唯一权威；init/kernel/panic 共用同一物理基址；**硬编码不溶解** |
| D9 | VFS 不溶解名单硬编码仅两项：`/boot.cfg.blob`、`/ksym_kernel.ksym`；`/kernel.elf`、`/panic.elf`、`/raw_hampper_reasearch.cfg` 及其余文件正常溶解进 tmpfs |
| D10 | “双桶分配”指 VFS 的 inode hash 桶 + dentry hash 桶（`vfs_view_create()` 内 `dcache_init(256)` / `inode_hash_init(256)`）；溶解必须发生在双桶建好之后 |
| D11 | 镜像格式 v2（`header.version == 1`）与 builder 配置 v2 已由设计方拍板；新打包器源码在 `host_tools/initramfs_builder/`（commit `26043ced`），当前**尚未接入** `scripts/build_image.sh` |

---

## 2. 当前代码事实（开工前核对）

### 2.1 init.elf 当前链路

```
Phase 2.5 initramfs_mark_used()
  · 原位标记整份 initramfs 为 kernel_file_property（整图常驻）
  · init_boot_cfg_load("/boot.cfg.blob") → 专属 panic_property 页
  · rh_cfg_load("/raw_hampper_reasearch.cfg") → 原位借读，解析成 POD
Phase 3a phase_3a_load_kernel()
  · 整份 /kernel.elf 拷到 kimg_pbase (kernel_file_property)
  · 加载高半 .text/.data/.rodata/.bss
  · 写 owner->p_paddr = pa（坏习惯，必须删除）
  · 提取 kernel identity（kernel_persisit 资产）
  · 注册 `kimg movable` 资产
Phase 3b phase_3b()
  · build_ksymbols() 拷贝 /ksym_kernel.ksym 到专属页
  · 注册 `ksymbols movable` 资产
  · 注册 `initramfs movable` 资产（整图原位引用）
Phase 4 phase_4_panic_prepare()
  · copy_trampoline_from_kimg() 从 kimg ELF 扫 .panic_trampoline → 0x80000
  · load_panic_image() 原位借读 /panic.elf → PT_LOAD 拷入 panic_property 页
  · handover_font() 从 kimg .symtab 找 unifont_plane0/unifont_width 元数据
  · 填 panic_bbs_t（含 boot_cfg_pa/size）
```

### 2.2 kernel 当前启动链路与“双桶”

```
_kernel_Init (src/arch/x86_64/boot/kernel_entry.asm)
  → panic_v2_prepare
  → exec_env_prepare
        asset_view_init
        init_panic_early_support
          · 从 `ksymbols movable` 资产初始化 ksymmanager（本次要删掉）
        boot_cfg_load（读 bbs 的 boot_cfg_pa/size）
        page_frame_state_mgr::adopt
        FreePagesAllocator::Init      // 页框分配器
        kpoolmemmgr::multi_heap_enable // 堆分配器
  → basic_init
        mem_init()
          · assets_remap
          · 切新页表 / BFS 旧页表
          · load_low_half_segments() 从 `kimg movable` 读 ELF 文件加载低半段（本次要删掉）
  → kernel_start
        task_pool / ummu / sched / timer / IRQ ring / AP bringup / create_first_kthread
```

VFS 双桶当前**不在** `kernel_start` 里分配，而是在 `vfs_view_create()`：

```cpp
// src/vfs/view.cpp
dcache_init(256);
inode_hash_init(256);
```

`vfs_kshell_view_init()` 目前由 kshell 线程在
`src/kshell_v2/kshell_v2.cpp:362` 调用；它内部 `vfs_view_create()` → `vfs_mount_tmpfs()`
→ 建 `/stdin.txt` `/stdout.txt` `/stderr.txt`。`new[]` 分配桶依赖 kpool 已上线
（`exec_env_prepare` 末尾之后满足）。

### 2.3 五个文件的现状（施工基线）

| 文件 | 现状 | 整改后 |
|---|---|---|
| `/kernel.elf` | 整份拷贝到 `kimg` 并常驻为资产；`p_paddr` 被回写；Phase 4/kernel `mem_init` 依赖 kimg | Phase 3a 借用后归还；低半段/trampoline/元数据正式交接；删 `kimg` |
| `/ksym_kernel.ksym` | Phase 3b 拷贝 + `ksymbols` 资产；boot 极早期初始化；`x86_vecs_deliver_mgr` 与 kshell 都用 | 无资产、不进入 VFS；`mem_init()` 后立即复制到私有 `kernel_persisit` 区间 + `.bss` 结构 + 初始化 `ksymmanager`；保留两处消费 |
| `/panic.elf` | Phase 4 原位借读，PT_LOAD 拷入 `panic_property` | 不变；原始镜像释放安全 |
| `/raw_hampper_reasearch.cfg` | Phase 2.5 原位借读解析成 POD，无副本 | 不变；随后正常溶解进 VFS |
| `/boot.cfg.blob` | Phase 2.5 拷贝到专属 `panic_property`；经 `panic_bbs_t` 三端共享 | 不变；VFS 溶解时硬编码跳过 |

### 2.4 v2 生产端现状

- 源码：`host_tools/initramfs_builder/`（`Makefile`、`initramfs_v2_format.hpp`、
  `builder.cpp`、`main.cpp`、`tests/test_builder_v2.py`、`README.md`）
- 构建/测试：`cmake --build build/kernel --target initramfs-builder-v2 && python3 host_tools/initramfs_builder/tests/test_builder_v2.py build/kernel/host_tools/initramfs_builder/initramfs-builder-v2`
- 尚未修改 `scripts/build_image.sh` / `configs/` / `src/` / `Docs/` 其他文件。

---

## 3. 两阶段总览（迎新辞旧）

本文严格分两段：

- **阶段 A：消费调整段（尚未接入 initramfs v2）**
  - 镜像仍由旧 builder 产出 v0；
  - 完成“辞旧”：移除 kimg / ksymbols 资产依赖，收口五文件生命周期，
    整理正式 `init_to_kernel` 资产描述；
  - 每一跳必须可编译并可跑 TCG 到 `##KSH_READY##`。
- **阶段 B：接线迎新段（接入 v2 + tmpfs 溶解 + 新消费者）**
  - 先加 v2 解析（兼容期双版本），再切换 builder/config 产出 v2；
  - `kernel_start` 建 VFS 根并溶解 initramfs，释放原镜像；
  - 运行期消费者迁 VFS（kshell 脚本、uexec 测试、网卡固件）；
  - 退役 v0 解析器/旧 builder 路径，更新文档与测试。

> 纪律：每个 commit 一个逻辑变更；重构与功能拆开；每跳构建零错误、目标过
> TCG 摸到 `RESULT=KSHELL` + `REASON=MATCH`；若某跳确实只能纯头文件/未跑 TCG，
> 必须在 commit message 写明原因。

---

## 4. 阶段 A：接入 v2 之前的消费调整（仍用 v0 镜像）

### A0. 基线确认

开工前记录：

```sh
scripts/build_image.sh
dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'
dev_tools/kshell-ci/run-script.sh
```

以及 `grep` 确认当前 `kimg` / `ksymbols` / `initramfs_lookup` 消费点与 §2 一致。

### A1. `/kernel.elf` 借用化与 `kimg` 资产退场

目标：删除 `kimg movable`，删除 `p_paddr` 回写，低半段/trampoline/元数据走正式交接。

改造点：

1. `src/init/phase_3a.cpp`
   - 保留短命借用缓冲加载 `/kernel.elf`（页对齐临时页，允许使用
     `page_allocator_v2` 分配），但在 Phase 3a 结束前归还；
   - 删除 `owner->p_paddr = pa;`；
   - 在读取借用的 ELF 映像时一次性完成：
     * 高半四段 `.text/.data/.rodata/.bss` 原逻辑；
     * 低半 PT_LOAD：按 `!seg.is_kernel_address()` 识别，把 `p_filesz`
       拷到 `p_paddr`，多余 `p_memsz` 清零；覆盖：
       - `.ap_bootstrap_text` 0x4000
       - `.ap_bootstrap_rodata` 0x5000
       - `.ap_bootstrap_data` 0x6000
       - `.ap_bootstrap_stack` 0x7000
       - `.panic_trampoline` 0x80000
     * 生成正式低半段描述资产（建议固定大小 blob，如
       `kernel_low_segments blob 0x??`，每条含 `vaddr/paddr/npages/access`；
       结构定义放 `src/include/abi/boot.h`，`asset_names.h` 加名字）；
     * 解析 `.symtab` 提取 `unifont_plane0` / `unifont_width` 元数据，生成正式
       font 元数据资产（建议固定 blob：PA、字节数；或 VA/size + 由 phase 4
       用 kernel 段资产换算；二选一并写进注释）；
     * kernel identity（`kernel_build_id_struct`）继续留在 Phase 3a；
   - 删除注册 `kimg movable` 的代码；
   - 归还借用页（`page_allocator_v2::pages_set(..., free)` 等对应释放路径）。
2. `src/init/phase_4_panic_prepare.cpp`
   - 删除 `copy_trampoline_from_kimg()`；trampoline 已由 Phase 3a 落位；
   - `handover_font()` 改读 Phase 3a 的 font 元数据资产，不再扫 kimg `.symtab`；
   - `bbs->kernel_4_sges`（原 `kimg_4_sges`，Phase A 审核后更名）仍从 `kernel_* mem` 资产填写；
   - `/panic.elf` 装载逻辑保持不变。
3. `src/arch/x86_64/boot/mem_init.cpp`
   - `load_low_half_segments()` 改成读取 `kernel_low_segments` 正式资产，
     对每条描述调用 `enable_low_half_vm_interval` 映射；
   - 不再 `asset_find(asset_names::kimg)`、不再读 ELF PT_LOAD。
4. `src/include/abi/asset_names.h` / 相关测试 / 注释
   - 移除 `asset_names::kimg` 及 `all[]` 引用；
   - 更新 `Docs` 中 kimg 描述
     （纯注释可同 commit 或单独 docs commit）；
   - 注意 `panic_pmem.h` 里“kimg/ksymbols”注释稍后在 A2 一并改。
5. 验收：
   - `grep -rn "asset_names::kimg\|\"kimg movable\"" src` 无生产引用；
   - 串口/TCG 完整启动到 kshell；
   - panic MVP 冒烟（若配置开启）仍能进 panic 并使用 trampoline/font；
   - 低半 AP bootstrap 正常（AP 唤醒不炸）。

### A2. `/ksym_kernel.ksym` 私有区间化与 `ksymbols` 资产退场

目标：保留 `ksymmanager::name_at` 校验；移除资产/极早期初始化；私有区间 +
kernel `.bss` 结构；`mem_init()` 后立即初始化。

改造点：

1. `src/init/phase_3b.cpp`
   - 删除 `build_ksymbols()` 与资产表 `asset_names::ksymbols` 项；
   - `initramfs movable` 仍保留（原始镜像在阶段 A/B 还需要）。
2. kernel 新增私有存储（建议文件：`src/debug/kptrace.cpp` 或新 TU）：
   - kernel `.bss` 放静态结构，例如：
     ```cpp
     struct ksym_private_file_t {
         phyaddr_t pbase;   // 私有区间物理基址
         uint64_t  bytes;   // 原始文件字节数
         vaddr_t   vbase;   // 经主窗口映射的 VA（可选）
         uint32_t  state;   // 0=未就绪 1=已校验就绪
         uint32_t  reserved;
     };
     ```
     （字段名/形式可调整，但必须是零初始化 `.bss` 对象，不依赖全局构造。）
   - 提供 `ksym_private_init()`：
     * 从 `initramfs movable` 资产取得原始镜像，解析查找
       `/ksym_kernel.ksym`（阶段 A 用旧 `initramfs_lookup`；阶段 B 改 v2 树查找）；
     * 用 `FreePagesAllocator::alloc(..., page_state_t::kernel_persisit, ...)`
       分配连续物理页（页数为 `align_up(size,4096)>>12`，与 FPA 分配粒度匹配）；
     * 拷入字节、末页尾部清零；填写 `.bss` 结构；
     * 用私有区间构造 `ksymmanager` 所需映射（`PHYACC_VA(pbase)` 作为 vbase），
       完成现有 `ksym_file_head_t` 校验（magic/version/head_size/file_size/
       各表边界/build-id 格式）；
     * **失败策略按 fail-closed：`init_fatal::halt(SRC_LOC())`**（与旧缺资产
       `boot_halt` 同级，避免延迟到驱动注册才炸）。
3. `src/arch/x86_64/boot/basic_init.cpp`
   - `mem_init()` 返回成功后**立即**调用 `ksym_private_init()`；
   - 位置必须在 `kernel_start` 之前、任何 `alloc_vec` 之前。
4. `src/arch/x86_64/Interrupts/x86_vecs_deliver_mgr.cpp`
   - **保留** `ksymmanager::name_at((vaddr_t)token->func)` 两处校验，不做替代。
5. `src/arch/x86_64/boot/exec_env_prepare.cpp` / `exec_env_prepare.h`
   - 删除 `init_panic_early_support` 中 `ksymbols movable` 的 `ksymmanager::Init`
     和缺资产 `boot_halt`；
   - 更新头部注释中“ksymmanager 早期就绪”的描述。
6. `src/debug/kptrace.cpp` / `src/include/debug/kptrace.h`
   - `ksymmanager::Init(vm_interval*, file_size)` / `relocate()` 按私有区间语义
     收敛；`get_phybase/get_virtbase` 若仍被命令使用，返回私有区间值；
   - `interrupt_kshell_commands.cpp` 的 `sym_name_of()` 保持接口不变；
   - 不再从 asset view 初始化。
7. 清理/测试：
   - `asset_names.h` 移除 `ksymbols` 及 `all[]`；
   - `src/include/panic/panic_pmem.h` / `panic_pmem_test.cpp` 注释去掉
     “kimg/ksymbols 在 kernel_file_property” 说法（kimg/ksymbols 均不再是
     该状态）；
   - `vfs_0_2_draft.md` 中 R12 / §7.2 关于 ksym 的旧口径先标记待阶段 B 更新。
8. 验收：
   - 启动后中断注册正常（`alloc_vec` 的 name_at 校验命中）；
   - kshell 的 `s_int_spec` / `out_int_spec` 仍显示符号名；
   - `grep` 无 `ksymbols movable` 资产消费；
   - 故意缺 `/ksym_kernel.ksym` 构建测试应在 `mem_init` 后立即 fatal（不是延迟挂死）。

### A3. `/panic.elf` / `/raw_hampper_reasearch.cfg` / `/boot.cfg.blob` 审计

- `/panic.elf`：确认 `load_panic_image()` 只保留标量（entry/stack_top/image_end），
  不留下指向 initramfs 的指针；无需代码改动（可在注释里写明“无整文件缓冲”）。
- `/raw_hampper_reasearch.cfg`：确认 `rh_cfg_load()` 只写 `g_rh_cfg` POD，
  不留指针；无需代码改动。
- `/boot.cfg.blob`：确认 init/kernel/panic 的 `boot_cfg_pa/size` 均来自同一
  `g_init_boot_cfg_pa/size` → `panic_bbs_t`；可在 Phase 4 加一行日志/断言确认
  两者相等；保持 `panic_property` 页状态。
- `src/init/init_init.cpp` / phase 3a/3b/4 中其余 initramfs 借用点仍正常；
  阶段 A 结束前不改 `initramfs_lookup` 路径/格式。

### A4. 阶段 A 里程碑验收

```sh
scripts/build_image.sh
dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'
dev_tools/kshell-ci/run-script.sh
```

- `RESULT=KSHELL` 且 `REASON=MATCH`；
- SCRIPT 回归 `##SCRIPT_DONE##`，`status=OK / failed=0 / unknown=0 / parse_err=0`；
- 保留检查：
  - 无 `asset_names::kimg` / `asset_names::ksymbols` 生产引用；
  - `x86_vecs_deliver_mgr` 仍有 `ksymmanager::name_at`；
  - panic.elf / kernel.elf / boot.cfg 生命周期如 §2.3 预期；
- 此时镜像仍是 v0，`build_image.sh` 仍调用旧 `host_tools/initramfs_builder`。

---

## 5. 阶段 B：迎新——接入 v2、溶解 tmpfs、迁新消费者

### B0. v2 解析器（兼容期：先支持 v0+v2，再切产出）

建议顺序（保持每一跳 TCG 绿）：

1. 新增 `src/include/initramfs/fs_format_v2.h`：按 `format_v2_draft.md` 定义
   `initramfs_header_v1` / `initramfs_inode_v1` / `initramfs_dentry_v1`、
   `static_assert` 尺寸与偏移；旧 `fs_format.h` 暂留（旧 builder 还用）。
2. 在 `src/init/initramfs_lookup.cpp`（init+panic? 注意 kernel 也编译此 TU）
   实现：
   - v2 全量校验（header/version=1/flags/header_bytes/image_size/FNV-1a64
     checksum/段范围/inode/dentry/name/树完整性，按 `format_v2_draft.md` §10）；
   - v2 树路径查找（按 `/` 拆段，从 inode 0 遍历 dentry）；
   - 暂时保留 v0 分支（按 `hdr->version` / magic 分流），直到 B3 退役；
   - 注意：所有 `_off` 都是相对镜像 base 的绝对偏移；返回值仍与 hdr 同址空间
     （不得二次 `PHYACC_VA`）；校验错误打印具体原因。
3. 所有消费 `initramfs_header` 类型的地方先做兼容封装或双版本适配；
   `initramfs_header` 类型改名时避免大规模无意义 churn（可 typedef/分支）。
4. 此阶段 `build_image.sh` 仍产出 v0，TCG 应完全不受影响。

### B1. 新 builder 接线 + 配置权限

1. `scripts/build_image.sh`：
   - 在树锁内构建新 builder（`cmake --build build/kernel --target initramfs-builder-v2` 或加
     CMake target，二选一，遵守 §1.6 锁范围与固定产物规则）；
   - 调用新 CLI（与旧 CLI 相同：`--config/--root/--out`，全部绝对路径）；
   - 旧 `host_tools/initramfs_builder` 可留在 CMake 但不再是发布路径，
     直到 B5 清理。
2. 配置文件：
   - `configs/initramfs_config.json` 与 `var/initramfs_config.json`（若存在）为
     可执行用户程序补 `"permission": "0755"`：
     - 所有 `/tests/*` 叶子文件需要可执行位；
     - 其余默认 `"0644"`（目录由 builder 自动合成 0:0/0755）；
   - 不写目录条目（builder 不支持）。
3. init Phase 2.5 接 v2 校验：
   - `initramfs_mark_used` 找到 `\initramfs.img` 后，用加载到的**真实
     `file_size`**（不是页对齐 `ramfs_size`）调用 v2 校验；
   - 失败 `init_fatal::halt(SRC_LOC())`，不进入后续；
   - `ctx_early_mem` 增补真实镜像字节数字段，Phase 3b 注册 `initramfs movable`
     资产时 `.size` 使用真实 `file_size`（页状态仍按页对齐区间登记）。
4. kernel `ksym_private_init()` 的查找切到 v2 树路径（仍读
   `/ksym_kernel.ksym`）；Phase 3a `/kernel.elf`、Phase 4 `/panic.elf`、
   init `/boot.cfg.blob`、`/raw_hampper_reasearch.cfg` 的 lookup 也切 v2。
5. 此跳完成后镜像已是 v2；跑 TCG + SCRIPT 回归；旧 v0 分支暂作兼容保留。

### B2. VFS 根前移到 `kernel_start`（双桶就绪点）

1. 拆分 `src/vfs/kshell_view.cpp`：
   - `vfs_kshell_view_root_init()`：`vfs_view_create()`（内部 dcache_init(256)/
     inode_hash_init(256)）+ `vfs_mount_tmpfs(view, "/", opts)`，设置
     `g_kshell_view`、limits；幂等；
   - `vfs_kshell_view_stdio_init()`：建 `/stdin.txt` `/stdout.txt` `/stderr.txt`
     并置 `g_stdio_ready`；幂等；
   - 旧 `vfs_kshell_view_init()` 保留为两阶段的组合入口（兼容 kshell 调用）。
2. `src/arch/x86_64/boot/kinit.cpp` 的 `kernel_start()`：
   - 在 AP bring-up / `create_first_kthread()` 之前（建议靠前、单 BSP）调用
     `vfs_kshell_view_root_init()`；
   - 随后执行 initramfs 溶解（B3）；
   - 溶解完成后再调用 `vfs_kshell_view_stdio_init()`（避免与镜像内同名文件
     冲突；若镜像含同名，确认后者覆盖策略：`O_CREAT` 不截断只打开）。
3. 失败语义：root view/mount 失败或溶解失败，启动期直接 fatal（不能带着空根/
   半棵树进入 kshell）。若设计方要求 fail-soft，需在文档中另行拍板。
4. **容量上限已定规则**（Phase B 之前落地，`kshell_view.cpp` 初始化时计算）：
   ```
   initramfs_pages = ceil(initramfs_asset.size_bytes / 4096)
   max_pages = max(initramfs_pages * 3, acclaim_max_pages)
   ```
   - `initramfs_pages` 用 movable 资产 `.size`（字节）换算，不假设页对齐；
     Stage A 是 header 分配的 `ramfs_size`，B1 把 `.size` 改成真实 `file_size`
     后公式不变；
   - `acclaim_max_pages`：boot.cfg 有 `vfs.kshell.max_pages`（合法范围
     `[1, 1<<20]`，单位 4 KiB 页）就用旋钮值；缺失/非法回退编译期默认
     `VFS_KSHELL_ACCLAIM_DEFAULT_PAGES = 64 MiB / 4 KiB = 16384` 页；
     旋钮是「声张下限」，实际上限不低于 initramfs 数据页的 3 倍；
   - `vfs.kshell.max_inodes` 行为不变（默认 512，范围同上）。
   - 溶解器在开始前仍先算所需页数/inode 数并与 limits 比较，不足直接 fatal
     并打印 `need/limit`；不能中途 ENOSPC 留下半棵树。

### B3. v2 溶解器：initramfs → tmpfs 根

实现位置建议独立 TU（如 `src/fs/initramfs_dissolve.cpp` / `src/vfs/` 下），
接口只依赖 v2 parser + VFS API；流程：

1. 读取 `initramfs movable` 资产（PA/size）→ 经 `PHYACC_VA` 得到镜像 VA；
2. 调用 v2 `validate()`（init Phase 2.5 已校验一次；溶解入口按契约再校验/至少
   复核结构，不允许跳过非法结构检查）；
3. 预算：根据镜像文件数与数据页数（数据按 4K 页计，另加元数据/标准文件余量），
   对照 `kshell_view` 的 `max_pages/max_inodes`（`max_pages` 按 B2.4 的
   `max(initramfs_pages * 3, acclaim)` 计算；`max_inodes` 仍为 boot.cfg 旋钮 +
   编译默认 512），
   不足直接 fatal 并打印所需/可用，不建半棵树；
4. 从 inode 0 遍历目录树（递归/显式栈，注意深度栈安全）：
   - 目录：用 VFS/tmpfs API 建目录，写入 image inode 的 `uid/gid/mode`
     （根目录与 tmpfs 根 inode 的固定 `DIR|0755` 对齐；如不一致记录日志）；
   - 普通文件：**跳过硬编码不溶解名单**
     - `/boot.cfg.blob`
     - `/ksym_kernel.ksym`
     精确路径比较（v2 树内无 `.`/`..`，路径由根遍历拼出）；
   - 其余文件（包括 `/kernel.elf`、`/panic.elf`、
     `/raw_hampper_reasearch.cfg`、`/scripts/*`、`/tests/*`、`/firmware/*`）：
     创建文件（`uid/gid/mode` 来自 image inode）、按 `data_off/size` 写入内容；
     - 空文件（size=0）必须建为空文件；
     - 写失败/ENOSPC 视为溶解失败（fatal，不发布半棵树）；
5. 发布根（`g_kshell_view` 已在 B2 建好，tmpfs 内容即为根）；
6. 记录日志：`[vfs] initramfs dissolved: files=... dirs=... skipped=2 bytes=...`。

> 注意：v2 的 `-/boot.cfg.blob`、`/ksym_kernel.ksym` 两个文件虽然仍存在于
> 原始镜像数据区，但**不进入 tmpfs**；用户态通过 VFS 查这两个路径必须得到
> `ENOENT`。boot_cfg 走 bbs 拷贝；ksym 走 kernel `.bss` 私有区间。
>
> 不溶解名单集中定义成常量/helper（不要散落字符串魔法值），但仍按设计方
> 要求硬编码这两项。

### B4. 释放原始 initramfs 内存

在溶解成功、根发布、且确认无消费者仍引用原始镜像后：

1. 计算原始初始化时登记的完整页对齐区间：
   - 用 Phase 2.5 登记时相同的 `ramfs_lo = align_down(base, 4K)`、
     `ramfs_hi = align_up(base + ramfs_size, 4K)` 口径；
   - 不能用文件字节数直接算释放大小；
2. 通过内核 FPA 归还页框：
   - `FreePagesAllocator::free(ramfs_lo, ramfs_hi - ramfs_lo)`（按 BCB 归属，
     不要只 `page_frame_state_mgr::state_set(free)`；否则 BCB 位图与账本分叉）；
   - 释放前确认页状态/BCB 覆盖符合预期（失败日志 + fail 策略按设计方口径，
     不能静默泄漏）；
3. 此后：
   - 不再使用 `initramfs movable` 资产（asset view 静态条目还在，但所有读取
     必须已发生完；可加注释标记 boot-only/dangling）；
   - `initramfs_lookup` 运行期零调用；
   - `/boot.cfg.blob` 拷贝与 `/ksym_kernel.ksym` 私有区间不受影响；
   - `/kernel.elf`、`/panic.elf` 等已拷入 tmpfs，不受影响；
   - `kernel.elf` 运行中的四个高半段/低半段/trampoline 已独立，不受影响；
   - panic 已加载到 `panic_property` 页，不受影响。
4. 可选日志：释放前后 `free_page_count` / 区间地址，作为验收证据。

### B5. 运行期消费者迁 VFS（迎新）

逐项改造并保留独立 commit：

1. `src/kshell_v2/kshell_v2_script.cpp`
   - 当前通过 `asset_find(initramfs)` + `initramfs_lookup` 取 `/scripts/*`；
   - 改为在 `kshell_view` 上走 VFS 打开/读取（保持有界读、无 NUL 假设、
     空脚本降级逻辑不变）；SCRIPT 工厂已在 kshell 线程跑，root 已就绪。
2. `src/user/elf_image.cpp` + `src/user/uexec.cpp`（**已被 H-5 取代**）
   - 原计划“0.2.1 先读入内核缓冲再加载段”作废；按
     `Docs/MemoryManagement/uelf_three_host_lazy_load_draft.md` 的 H-1..H-5 重构：
     - `elf_image` 只作为 ELF 元数据读取器，经 `vfs_inode_read_kernel()` 读
       header/phdr，输出 load_seg + inode 引用，不再整文件拷贝到 `image_pbase`；
     - `process_map` 按 §4.2 拆 Inode / private_file_t / pure_mem_t 三宿主窗口，
       装载期只建 interval + binding，不建 PTE/chunk、不预拷贝段内容；
     - 删除 H1 `ummu_host_image_create` / `ummu_host_seed_create` 与
       `pure_mem_t::blob_pbase/copy_*`、`PCB.image_pbase` 路径；
   - 路径经调用者 `vfs_view_t*`（uexec 已从 `vfs_kshell_view_acquire()` 取 view）；
   - 不再访问 initramfs 资产/物理窗口；
   - 确认用户进程与 kshell 同根。
3. `src/net/netdev_bringup.cpp` + `src/arch/x86_64/core_hardwares/r8169/r8169_kshell_commands.cpp`
   - `/firmware/rtl8168h-2.fw` 改从 VFS 读（使用 kshell/default view；
     profile 未打包固件时保持 ENOENT 语义）；
   - 不再用 `initramfs_lookup`。
4. 保持不动的消费：
   - `init_boot_cfg`（raw init Phase 2.5 读 `/boot.cfg.blob`）仍用 boot 期
     raw lookup（v2）；
   - `phase_3a` `/kernel.elf`、`phase_4` `/panic.elf`、`rh_config`
     `/raw_hampper_reasearch.cfg`（boot 期 raw）；
   - `ksym_private_init`（`mem_init` 后、溶解前，raw v2 lookup `/ksym_kernel.ksym`）；
   - `x86_vecs_deliver_mgr` 继续用私有 `ksymmanager`；
   - kshell 符号命令用私有 `ksymmanager`，不读 VFS。
5. 判绿 grep：
   - 运行期消费者（kshell script / uexec / netdev / r8169）无
     `initramfs_lookup` / `asset_names::initramfs` 引用；
   - 仅 boot/init 保留 §5 B5.4 列表。

### B6. 退役 v0 与清理

1. 删除 v2 parser 中的 v0 兼容分支；解析器只接受 `version == 1`；
2. 旧格式头 `src/include/initramfs/fs_format.h` 退役/替换为 v2 头
   （注意 `host_tools/initramfs_builder` 若保留编译需要同步处理；不再使用则
   从根 CMake 移除旧 target，或保留仅用于历史构建并明确不再发布）；
3. 更新文档：
   - `Docs/SparrowOS_user_call/vfs_0_2_draft.md` §7.2/R12（ksym 不再走 VFS、
     boot_cfg 不溶解、init.elf 借用规则）；
   - `Docs/initramfs/initramfs_mkconfig.md` 按 v2 配置契约更新或标注被替代；
   - `Docs/kshell_kernel_symbol_commands_design.md` / `kptrace.h` 注释更新私有
     区间语义；
   - `Docs/fs/initramfs_format/format_v2_draft.md` 保持契约源；
     旧 `initramfs_format.md` 标为 v0 存档。
4. 测试更新：
   - `vfs` / `tmpfs` 宿主测试回归；
   - 新增 initramfs v2 parser/溶解器宿主测试或 TCG 证据（校验拒绝坏镜像、
     跳过名单、权限默认/覆盖、空文件、大树深树等）。
5. 清理临时注释/死代码：`g_initramfs_pa` 若只被 init 用保留；kernel 侧不再
   引用；`kimg`/`ksymbols`/`ksym_file` 历史注释更新。

---

## 6. 关键数据/接口建议

### 6.1 低半段正式资产（A1）

建议在 `src/include/abi/boot.h` 定义例如：

```cpp
struct kernel_low_segment_desc {
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t npages;
    uint32_t flags;      // PF_R/W/X 映射语义或 pgaccess 位
    uint32_t reserved;
};
struct kernel_low_segments {
    uint32_t count;
    uint32_t reserved;
    kernel_low_segment_desc segs[8]; // 当前 5 段（4 ap + trampoline），上限留余量
};
```

以固定 blob 资产名（如 `kernel_low_segments blob <sizeof>`）经 `asset_names` +
`asset_route` 现有 `blob` 路由交接；kernel `mem_init` 读取后逐条映射，不读 ELF。

### 6.2 font 元数据资产（A1/A4）

建议结构 `{uint64_t plane_pa; uint64_t plane_bytes; uint64_t width_pa;
uint64_t width_bytes; uint32_t valid; uint32_t reserved;}`（或 VA/size 由 Phase 4
换算）；Phase 3a 填好，Phase 4 `handover_font` 只做覆盖检查并填 bbs。

### 6.3 ksym 私有结构（A2/B）

- kernel `.bss` 静态结构（零初始化），存私有区间 PA/字节数/VA/就绪态；
- 所有者：kernel 全局单例（仅 `ksymmanager` 与 kshell 命令/中断校验消费）；
- 分配状态：`kernel_persisit`；
- 初始化点：`basic_init()` 中 `mem_init()` 返回后立即；
- 失败：fatal（fail-closed）。

### 6.4 不溶解名单常量（B3）

建议集中定义（例如 `src/include/vfs/initramfs_compat.h` 或 `src/fs/` 内）：

```cpp
constexpr const char* kInitramfsNoDissolvePaths[] = {
    "/boot.cfg.blob",
    "/ksym_kernel.ksym",
};
```

仅这两项；其他路径一律溶解。

---

## 7. 验证与判绿

每个阶段/关键 commit 至少：

```sh
# 1) 构建（唯一入口，固定 build/kernel）
scripts/build_image.sh

# 2) TCG 到运行时（判据：RESULT=KSHELL 且 REASON=MATCH）
dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'

# 3) SCRIPT 回归（默认 CI 前端）
dev_tools/kshell-ci/run-script.sh
# 判据：无 PANIC；##SCRIPT_DONE##；status=OK / failed=0 / unknown=0 / parse_err=0

# 4) 新 builder 自测（改动生产端/配置时）
python3 host_tools/initramfs_builder/tests/test_builder_v2.py build/kernel/host_tools/initramfs_builder/initramfs-builder-v2
```

额外验收点：

- Panic MVP 冒烟（`panic.mvp=1` 等 boot.cfg 开启时）能进 panic 并正常使用
  trampoline/字体（证明 kimg 移除后交接完整）；
- AP bring-up 正常（低半段映射正确）；
- `alloc_vec` 注册正常（ksym private + `name_at` 校验工作）；
- 溶解后 VFS 根可见 `/tests/*`、`/scripts/*`、`/kernel.elf`、`/panic.elf`、
  `/raw_hampper_reasearch.cfg`；不可见 `/boot.cfg.blob`、`/ksym_kernel.ksym`
  （open 返回 `ENOENT`）；
- 运行期 grep：仅 boot/init 列表保留 `initramfs_lookup`；
- 原始 initramfs 释放后继续跑 kshell/tests/panic 不异常（验证无悬垂引用）。

---

## 8. 雷区清单（禁止）

1. **禁止**再次把 `/kernel.elf` 的临时拷贝注册成跨世界资产（kimg 必须消失）；
2. **禁止**回写借用 ELF 的 `p_paddr` 或修改镜像内任何字节来传元数据；
3. **禁止**在 `exec_env_prepare` 早期从资产初始化 `ksymmanager`；必须
   `mem_init()` 后立即从私有区间初始化；
4. **禁止**把 `/boot.cfg.blob` 或 `/ksym_kernel.ksym` 建进 tmpfs/VFS；
5. **禁止**把 boot_cfg 的 PA/size 在资产表再放一份形成双权威（bbs 字段唯一）；
6. **禁止**仅用 `state_set(free)` 释放原 initramfs 页而不走 FPA（BCB 会分叉）；
7. **禁止**在溶解过程中留下半棵 tmpfs 树或半写文件；失败必须 fatal 且不发布根；
8. **禁止**把 `/ksym_kernel.ksym` 的私有页标成 `kernel_file_property`
   （会被 panic 回收序当可晚回收临时文件）或 `user_file`；
9. **禁止**用页对齐的 `ramfs_size` 代替真实 `file_size` 做 v2 header 校验；
   容量规则已定为 `max_pages = max(ceil(initramfs_bytes/4096)*3, acclaim)`：
   acclaim 取 boot.cfg `vfs.kshell.max_pages`（若设置），否则默认 64 MiB
   （16384 页）；不要把固定 4096 页当作最终上限，也不要在计算时假设资产
   `.size` 页对齐；
10. **禁止**在 B3 释放原镜像后仍让任何运行期路径访问 `initramfs` 资产/旧镜像；
11. 每跳 commit 必须可编译 + 目标过 TCG；不得把“撕裂不过编译”的中间态留主线；
12. 锁/构建纪律见 `Docs/CONSTITUTION.md`；新增锁改动同步
    `Docs/LockDiscipline.md`。

---

## 9. 文件地图（施工索引）

| 区域 | 关键路径 |
|---|---|
| 镜像/配置契约 | `Docs/fs/initramfs_format/format_v2_draft.md`、`builder_config_v2_draft.md` |
| 新生产端 | `host_tools/initramfs_builder/`（已实现，未接线） |
| 旧生产端/构建入口 | `host_tools/initramfs_builder/`、`scripts/build_image.sh` |
| init 镜像锚定/借用 | `src/init/init_init.cpp`、`phase_3a.cpp`、`phase_3b.cpp`、`phase_4_panic_prepare.cpp` |
| init boot cfg/rh | `src/init/util/init_boot_cfg.cpp`、`src/init/rowhammer/rh_config.cpp` |
| initramfs 查找/格式 | `src/init/initramfs_lookup.cpp`、`src/include/init/initramfs_lookup.h`、`src/include/initramfs/fs_format.h` |
| kernel 启动/内存 | `src/arch/x86_64/boot/kernel_entry.asm`、`basic_init.cpp`、`mem_init.cpp`、`exec_env_prepare.cpp`、`kinit.cpp` |
| panic 交接/启动 | `src/arch/x86_64/boot/panic_v2.cpp`、`src/include/boot/panic_v2.h`、`src/include/abi/panic_v2.h` |
| VFS/tmpfs | `src/vfs/view.cpp`、`src/vfs/kshell_view.cpp`、`src/fs/tmpfs/*`、`src/include/vfs/*` |
| 符号表 | `src/debug/kptrace.cpp`、`src/include/debug/kptrace.h`、`src/arch/x86_64/Interrupts/interrupt_kshell_commands.cpp`、`x86_vecs_deliver_mgr.cpp` |
| 运行期 initramfs 消费者 | `src/kshell_v2/kshell_v2_script.cpp`、`src/user/elf_image.cpp`、`src/user/uexec.cpp`、`src/net/netdev_bringup.cpp`、`src/arch/x86_64/core_hardwares/r8169/r8169_kshell_commands.cpp` |
| 资产名/路由 | `src/include/abi/asset_names.h`、`src/include/abi/asset_route.h`、`src/include/abi/boot.h`、`src/arch/x86_64/boot/asset_view.cpp` |
| 构建配置 | `configs/initramfs_config.json`、`var/initramfs_config.json` |
| 相关旧草案 | `Docs/SparrowOS_user_call/vfs_0_2_draft.md` §7/§11/R12、`vfs_0_2_0_tmpfs_struct_draft.md`、`Docs/initramfs/initramfs_mkconfig.md` |

---

## 10. 阶段收口检查表

- [x] Stage A1：kimg 资产删除、低半/trampoline/字体元数据走正式资产、无 p_paddr 回写、借用页归还（`0b945855`）
- [x] Stage A2：ksymbols 资产删除、ksym 私有 `.bss` 结构 + `mem_init()` 后立即初始化、name_at 校验保留、fail-closed（`7ea3fa22`）
- [x] Stage A3：panic.elf / raw_hammer / boot_cfg 生命周期核对（`37bdac2d`）
- [x] Stage B0：v2 parser + 双版本兼容，TCG 不受影响（`844e9143`）
- [x] Stage B1：build_image 接 v2 builder、配置 0755、init/kernel v2 校验与查找切换（`e454a305`）
- [x] Stage B2：kshell_view root（双桶）前移到 kernel_start，stdio 拆分（`15a37ca3`）
- [x] Stage B3：v2 溶解 tmpfs，硬编码跳过 `/boot.cfg.blob`、`/ksym_kernel.ksym`，含 kernel.elf/panic.elf/raw_hammer（`b7ba3426`）
- [x] uelf H-1：host 契约收敛（canonical klass / release / range_ok / 通用 host_put）（`e988f7f9`）
- [x] uelf H-2：inode host 接线 + readpage/read_kernel + `vfs_inode_read_kernel`（`a84c9506`）
- [x] uelf H-3：tmpfs 页路径收敛 + 稀疏 #PF 懒分配 + max_pages 逻辑容量（`27d171e7`）
- [x] uelf H-4：`vfs/private_file.{h,cpp}` 懒播种宿主（`2a36a32d`）
- [x] uelf H-5：uexec/elf_image/process_map 三宿主重构 + 淘汰 H1 image/seed（`7abc7d5c`）
- [x] Stage B5.1 / B5.3：kshell script（`d37b05d1`）/ 网卡固件（`92cf8cde`）迁 VFS
- [x] Stage B4：FPA 归还原始 initramfs 页，释放后无悬垂（`64672f49`，依赖 B5.1/B5.3/H-5）
- [x] Stage B6：退役 v0/旧 builder 路径、更新文档与测试（`16ab8315`）
- [x] 全流程 TCG `##KSH_READY##`、SCRIPT 回归、panic MVP、AP bringup、VFS 可见性/不可见性验收
  （注：B4/B6 回归里 TCG `RESULT=KSHELL/REASON=MATCH`、SCRIPT 默认回归与 uexec
  `uhello`/`ucompat`/`vfs_smoke` 全绿；`panic.mvp` 冒烟与实机 r8169 固件成功路径
  仍按原计划留实机/专用配置项验收）
