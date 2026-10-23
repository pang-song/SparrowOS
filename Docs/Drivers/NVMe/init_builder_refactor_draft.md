# NVMe 初始化 Builder 范式改造策划（草案）

> **状态**：草案 / 讨论稿（未落地，勿据此改代码）
> **日期**：2026-10-10
> **范围**：仅 NVMe **初始化 / 拆除** 路径的结构改造；**不动** IO 提交/完成热路径语义
> **目标读者**：内核驱动层 / 后续 e1000e 驱动策划
> **相关文档**：[`command_result_discipline.md`](command_result_discipline.md)、[`target_disk_layout.md`](target_disk_layout.md)

---

## 0. 结论摘要

把现有"PCIe 定位 → 控制器两段式 bring-up → 产出 NS 块设备"这条隐式流程，**显式分层固化**为：

```
PCIe 定位器(locator)  →  设备容器(Facade+Registry)  →  协议 Builder  →  产物(BlockDevice[])
                              │
                              └─ Director：supported → start → stop（对齐 UEFI DriverBinding）
```

三条结论：

1. **现状不是 Builder**（是"两阶段构造"）：builder 与 product 未分离、无 Director、步骤非虚、只有一种表示。
2. **改造后可以成立**：容器做 Director，NVMe 内部拆出独立 `NVMe_Builder`，`build()` 返回产物 —— 此时内层才是 GoF Builder。
3. **e1000e 的复用面是"外层契约"，不是"内层 Builder 步骤"**：共享 supported/start/stop 与资源回滚纪律；NVMe 的 BAR/CC/Admin 步骤与 e1000e 的 Ring/PHY 步骤无共性。

落地原则：**增量、可回滚、行为等价优先**。P0–P2 只做"抽取与去重"，不引入任何新语义；Builder 名分留到出现第二种表示（P4）再落实。

---

## 1. 现状盘点（含证据行号）

### 1.1 入口：两条路径，其中一条已是死代码

| 入口 | 位置 | 状态 |
|---|---|---|
| `NVMe_Controller::Init(uint64_t flags)` | `NVMe_init_thread.cpp:126` | **无调用者**（全仓 grep 仅定义处）→ 事实死代码 |
| `nvme_parallel_init_all()` | `NVMe_init_thread.cpp:403`，声明 `NVMe_surface.h:270` | **活路径**，被 `kthread_ymir.cpp:55` 调用 |

两条路径**各自重复了一遍 PCIe 扫描 + 建 `node_array` + spawn 线程**（`:157-195` vs `:114-198`）。这是"该抽总线层"的最强信号。

### 1.2 两段式构造

| 阶段 | 位置 | 内容概要 |
|---|---|---|
| 构造函数 | `NVMe_init_and_shutdown.cpp:215` | 仅成员清零 + `state=CTRL_UNINIT`，**零硬件动作、不可失败** |
| `pre_init()` | `:430` | 分配 sqs/cqs 数组、PCI command 使能、BAR 探测+映射、MSI-X 能力解析、admin_buffer、`head_regs/doorbells` |
| `second_stage_init()` | `:235` | 读 CAP → 配 CC(EN=0) → 建 Admin 队列 → `CC.EN=1` → Identify → MSI-X 向量 → IO 队列 → HMB → Identify Namespace → `state=CTRL_READY` |
| `device_init()` | `:608` | `pre_init(); second_stage_init();` 顺序编排，返回 `KURD_t` |
| `offline()` | `:618` | 对称拆除（IO 队列 → HMB → SHN 关机 → 禁能 → 释放环） |

### 1.3 定位器与产物

- **定位器**：`NVMe_Controller::node{ pcie_seg, pcie_bus, pcie_dev, pcie_func, ecam_va, controller }`（`NVMe_surface.h:28-35`）+ 全局 `static node* node_array; static uint32_t controllers_count;`（`:165-166`）。
- **产物**：`NSs = new BlockDevice[nn]`（`second_stage_init` `:375-413`），每个带 `ops.read/write/flush/discard` 函数指针 + `private_data` 内 `NVMe_device_private_v2{controller,nsid}`（`block_device.h:14-30`）。
- **状态机**：`NVMe::ctrl_state_t{ CTRL_UNINIT, CTRL_ENABLING, CTRL_READY, CTRL_FAULT }`（`base.h:9-14`）。

### 1.4 现有问题清单

| # | 问题 | 证据 |
|---|---|---|
| P-a | 扫描逻辑两处重复 | `Init` 与 `nvme_parallel_init_all` |
| P-b | 死入口 `Init` 未清理 | 无调用者 |
| P-c | 全局可变状态 `node_array/controllers_count`（多控制器并行下的隐式共享） | `NVMe_surface.h:165-166` |
| P-d | 失败回滚不完整：`pre_init` 中途失败直接 `return kurd`，已分配的 sqs/cqs/BAR 映射不回滚 | `:442, :494, :519, :554` |
| P-e | "构造流程"与"产品"耦合在同一类上，无法替换/复用 | 全头文件 |

---

## 2. 模式判据与命名纪律（重要）

**不要整段叫 Builder。** 各层正确命名：

| 层 | 角色 | 模式 |
|---|---|---|
| PCIe 定位器 | 入参/上下文 | Value Object |
| 容器 | 注册表 + 门面 | **Facade + Registry**；按 PCI 类码分派时兼 **Abstract Factory** |
| 驱动生命周期 | `supported → start → stop` 固定骨架 | **Template Method**（有虚步骤时）或纯接口（对齐 UEFI `EFI_DRIVER_BINDING_PROTOCOL`） |
| NVMe 内部 | 分步构建 + `build()` | **Builder**（前提：builder 对象与 product 分离） |
| 产物 | `BlockDevice[]` | Product |

**Builder 名分的唯一硬条件**：*同一套构建流程能产出不同表示*。候选表示见 §5，若最终 < 2 种，则内层只是 **Factory（builder-as-factory）**，文档与代码都**不要**自称 Builder —— 这也是本次改造要"边做边验证"的点。

---

## 3. 目标分层架构

```
        ┌─────────────────────────────────────────────────────────────┐
        │  DeviceContainer   (Facade + Registry + Director)            │
        │  · 枚举 PCIe locator（唯一一处扫描）                          │
        │  · 注册表：PCI 类码 → IDeviceDriver*                          │
        │  · probe_all()：并行 spawn / 汇报画板 / 失败汇总              │
        │  · 收敛 node_array/controllers_count（去全局静态）            │
        └───────────────┬──────────────────────────────┬──────────────┘
                        │ supported(loc)               │ start(loc, sink)
                        ▼                              ▼
        ┌────────────────────────┐        ┌────────────────────────────┐
        │ IDeviceDriver (接口)    │        │ IDeviceSink (产物收集)      │
        │  supported(loc)->bool   │        │  add(IDevice*) / BlockDevice│
        │  start(loc, sink)->KURD │        └────────────────────────────┘
        │  stop()->KURD           │
        └───────┬────────────────┘
                │ 实现（协议各写各的）
      ┌─────────┴───────────┐        ┌───────────────────────────┐
      │ NVMe_Driver         │        │ (未来) e1000e_Driver       │
      │  └ NVMe_Builder     │        │  └ e1000e_Builder          │
      └─────────────────────┘        └───────────────────────────┘
                │ build()
                ▼
          BlockDevice[]  ← BlockDevice{ops vtable + private_data}
```

**边界纪律**：
- 容器**不认识** NVMe 细节；只认 `IDeviceDriver` + `PcieLocator`。
- `NVMe_Builder` 不碰并行/线程/汇报；那是容器（Director）的事。
- 热路径（`read/write` op）**不引入虚调用**；多态只发生在 probe 阶段。

---

## 4. NVMe Builder 设计

### 4.1 步骤映射（现内容 → builder 方法，逐条搬运，行为等价）

| Builder 方法 | 对应现状代码 | 备注 |
|---|---|---|
| `build_bars()` | `pre_init` BAR 探测/映射段 `:462-532` | 产出 `bar_intervals[6]` |
| `build_msix()` | `pre_init` MSI-X 段 `:534-581` | 解析能力 + cqs 数组 + 向量表 |
| `build_admin_buffer()` | `pre_init` `:583-596` | 4 页 |
| `build_regs_view()` | `pre_init` `:598-601` | `head_regs/doorbells/DSTRD` |
| `build_cap_and_cc()` | `second_stage_init` `:237-256` | 读 CAP、CC.EN=0 配置 |
| `build_admin_queues()` | `:260-301` | ASQ/ACQ 分配 + AQA/ASQ/ACQ + sqs[0]/cqs[0] |
| `build_controller_enable()` | `:281-294` | `CC.EN=1` + wait ready + 固化 MPS |
| `build_identify_ctrl()` | `:304-336` | 含 identity 填充 |
| `build_msix_vectors()` | `:312-317` | `msix_vec_alloc` |
| `build_io_queues()` | `:353-360` | `io_queue_init` |
| `build_hmb()` | `:362-370` | `hmb_alloc`（可失败但不致命） |
| `build_namespaces()` | `:372-413` | 产出 `BlockDevice[]` |
| `build()` | `:422-424` | 提交点：`state=CTRL_READY`，交还产物 |

> `pre_init` 里"分配 sqs/cqs 数组"（`:436-447, :549-558`）归入 `build_resource_plan()`/内部，不再单独暴露。

### 4.2 配置结构（"不同表示"的载体）

```cpp
struct NVMe_build_cfg {
    // 队列/绑核拓扑
    uint16_t io_sq_count;            // default: logical_processor_count
    uint16_t io_cq_count;            // default: min(max_msix-1, logical_processor_count)
    enum bind_policy_t { ONE_CQ_PER_CPU, SQ_CQ_ROUND_ROBIN } bind;
    // 可选能力
    bool     enable_hmb;             // default: true
    bool     readonly_probe;         // true: 只建 Admin 队列 + Identify，不建 IO 队列、不注册写 ops
    bool     collapse_direct_dummy;  // 占位，勿用
};
```

### 4.3 `build()` 契约

```cpp
class NVMe_Builder {
public:
    NVMe_Builder(const PcieLocator& loc, const NVMe_build_cfg& cfg);

    NVMe_Builder& build_bars();
    NVMe_Builder& build_msix();
    NVMe_Builder& build_admin_buffer();
    NVMe_Builder& build_regs_view();
    NVMe_Builder& build_cap_and_cc();
    NVMe_Builder& build_admin_queues();
    NVMe_Builder& build_controller_enable();
    NVMe_Builder& build_identify_ctrl();
    NVMe_Builder& build_msix_vectors();
    NVMe_Builder& build_io_queues();       // readonly_probe 时 no-op
    NVMe_Builder& build_hmb();             // enable_hmb=false 时 no-op
    NVMe_Builder& build_namespaces();

    // 提交点：成功 = 交还 controller + 块设备列表；失败 = 全量回滚、无副作用
    KURD_t build(NVMe_Controller*& out_ctrl, BlockDevice**& out_ns, uint32_t& out_n);
};
```

**失败原子性（吸收现状 P-d）**：builder 持有 `*_guard_t` 风格 RAII 回滚账本（参考 RavenFS `name_data_guard_t/inode_guard_t/block_guard_t` 的纪律）——任一 `build_*()` 失败，`build()` 逆序释放 sqs/cqs、BAR 映射、admin_buffer、已建 IO 队列，`state` 回 `CTRL_UNINIT` 或 `CTRL_FAULT`。**失败后不得留下半建控制器。**

**并发纪律**：`NVMe_Builder` 实例**单线程独占**（每控制器一个）；并行 spawn、汇报画板、超时轮询全部留在 `DeviceContainer::probe_all()`。**禁止** builder 内读写全局静态。

---

## 5. 候选"不同表示"（决定 Builder 名分）

只有 ≥2 条为真，内层才配叫 Builder（否则按 Factory 处理）：

1. **只读 / 取证探测控制器**：不建 IO 队列、不注册写 ops、`readonly_probe=true`（对应现有 `offline` 的只读审计思路）。
2. **队列/绑核拓扑**：`ONE_CQ_PER_CPU` vs `SQ_CQ_ROUND_ROBIN`（现有代码固定 round-robin + 每 CPU 一 CQ，见 `NVMe_surface.h:254-260` 注释）。
3. **HMB 开/关**：`enable_hmb`。
4. **MDTS 裁剪策略**：`max_transfer_bytes` 的布局偏好。

> 建议 P4 先落 (1)+(3) 两条，成本最低、最能坐实"同流程不同表示"。

---

## 6. 迁移路线（增量、可回滚）

| 阶段 | 动作 | 回归口径 | 回滚点 |
|---|---|---|---|
| **P0 基线** | 记录当前 `nvme_parallel_init_all` 的行为（控制器数、NS 数、每阶段耗时、日志）为金标准 | 行为快照归档 | 无改动 |
| **P1 定位器去重** | 抽 `PcieLocator` + `scan_bus()`；`Init` 与 `parallel` 共用一次扫描；**删除死入口 `Init`** | 扫描结果与 P0 完全一致 | 保留 `Init` 分支 |
| **P2 容器+驱动接口** | 引入 `IDeviceDriver`/`IDeviceSink`/`DeviceContainer`；NVMe 注册为**唯一** driver；`node_array/controllers_count` 收进容器 | 控制器/NS 产出与 P0 一致 | 容器内部可直连旧函数 |
| **P3 Builder 壳** | 拆 `NVMe_Builder`；`pre_init/second_stage_init` 内容**逐条搬运**为 `build_*()`；`device_init` 改为 `Builder(...).build_*().build()` | 逐阶段日志对齐；失败注入测试 | builder 内可回退调旧函数 |
| **P4 第二种表示** | 落 `readonly_probe` + `enable_hmb=false` 两条配置路径 | 两条路径各自可初始化为 READY（或只读 READY） | 配置默认值 = 旧行为 |
| **P5 e1000e 验证** | e1000e 作为第二个 `IDeviceDriver` 接入容器 | 外层接口无需为 e1000e 特化 | e1000e 独立，不影响 NVMe |

**P0–P2 目标：零语义变化**。Builder 名分留到 P4；外层契约留到 P5 用第二案例检验（rule of three）。

---

## 7. 风险与未决问题

1. **抽象过早**：现在只有 NVMe 一个具体驱动，接口是"想象出来的"。→ 用 P5 的 e1000e 兜底，P2 接口先取最小集。
2. **抽象泄漏**：产品形状分歧 —— NVMe 出 `BlockDevice`，e1000e 出 netdev（描述符环/RX/TX/PHY/MAC/RSS）。→ 统一超类型取极简 `IDevice{ops, private_data}`；**"块设备容器"要么改名 `DeviceContainer`，要么只服务块类驱动**。
3. **并发/中断绑核污染**：MSI-X 向量分配与每 CPU 队列绑定既是"构建"又涉"运行时资源"。→ 明确 builder 只做**静态绑定**，运行时中断路由不归 builder。
4. **两入口收敛的兼容性**：`Init` 是死代码，但需确认无外部（kshell/测试）隐式依赖。
5. **失败语义边界**：控制器级失败用 `KURD_t`；命令级仍走 `command_result_t`，**builder 不得越界包装**（见 `command_result_discipline.md`）。
6. **编译约束**：内核热路径禁 rtti/异常、注意内联与 `static_assert`（如 `BlockDevice` 尺寸断言 `block_device.h:31`）。

---

## 8. 非目标（本次明确不做）

- ❌ 不改 `read/write/flush/discard` 提交/完成路径与 PRP 模板机制。
- ❌ 不改 `command_result_t` 纪律与 KURD 五层透传。
- ❌ 不给热路径引入任何虚函数/新分配。
- ❌ 不引入运行时插件加载（driver 注册用于编译期静态注册即可）。
- ❌ 不动 `offline` 的关机时序语义（只做接口化）。

---

## 9. e1000e 复用展望

- **复用（外层契约）**：`PcieLocator → DeviceContainer → IDeviceDriver(supported/start/stop) → 产物`，以及**资源回滚 RAII 纪律**与并行 probe 骨架。UEFI 项目可直接对齐 `EFI_DRIVER_BINDING_PROTOCOL`（Supported/Start/Stop）。
- **不复用（内层步骤）**：`NVMe_Builder` 的 BAR/CC/Admin/Identify 步骤；e1000e 自建 `e1000e_Builder`（Descriptor Ring、RX/TX、PHY、EEPROM/NVM、MAC 过滤、MSI-X/中断合并、RSS）。
- **一句话**：**共享"生命周期契约"，特化"构建步骤"**。

---

## 附录 A：关键行号索引

| 符号 | 文件:行 |
|---|---|
| ctor `NVMe_Controller` | `NVMe_init_and_shutdown.cpp:215` |
| `pre_init` | `NVMe_init_and_shutdown.cpp:430` |
| `second_stage_init` | `NVMe_init_and_shutdown.cpp:235` |
| `device_init` | `NVMe_init_and_shutdown.cpp:608` |
| `offline` | `NVMe_init_and_shutdown.cpp:618` |
| `NVMe_Controller::Init`（死代码） | `NVMe_init_thread.cpp:126` |
| `nvme_parallel_init_all` | `NVMe_init_thread.cpp:403` |
| 并行入口调用点 | `kthread_ymir.cpp:55` |
| `node` / `node_array` | `NVMe_surface.h:28-35, 165-166, 270-271` |
| `ctrl_state_t` | `base.h:9-14` |
| `BlockDevice` / `BlockDeviceOps` | `block_device.h:14-30` |

## 附录 B：外层接口草案

```cpp
// ── 上下文：一次 PCIe 定位 ──
struct PcieLocator {
    uint16_t seg;
    uint8_t  bus, dev, func;
    vaddr_t  ecam_va;
};

// ── 产物收集（协议无关）──
class IDeviceSink {
public:
    virtual ~IDeviceSink() = default;
    virtual KURD_t add_block_device(BlockDevice* devs, uint32_t n) = 0;
    // 未来：virtual KURD_t add_net_device(NetDevice* devs, uint32_t n) = 0;
};

// ── 驱动绑定（对齐 UEFI Supported/Start/Stop）──
class IDeviceDriver {
public:
    virtual ~IDeviceDriver() = default;
    virtual bool   supported(const PcieLocator& loc) const = 0;           // Supported()
    virtual KURD_t start(const PcieLocator& loc, IDeviceSink& sink) = 0;  // Start()
    virtual KURD_t stop() = 0;                                            // Stop()
};

// ── 容器：唯一扫描点 + 注册表 + Director ──
class DeviceContainer {
public:
    void   register_driver(IDeviceDriver* drv);
    KURD_t probe_all();   // 枚举 locator → 匹配 driver → 并行 start → 汇总
    // 原全局 node_array/controllers_count 收敛为内部成员
};
```

---

*— 草案结束。落地前请在 P0 基线留档，并就 §5"候选表示"是否成立给出裁决。*
