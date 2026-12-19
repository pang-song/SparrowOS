# command_result_t 纪律规范

> 活契约（2026-12-19 对齐负 errno 现状）
> 实现权威：位布局见 `src/include/arch/x86_64/core_hardwares/NVMe/base.h`，
> 构造/归一化读取约定见 `src/include/arch/x86_64/core_hardwares/NVMe/NVMe_surface.h`。

## 定位

`command_result_t` 是 NVMe 驱动模块的**内部命令返回通用语言**。它

- 不输出到模块外部：驱动对外接口统一返回 `int` 负标准 errno
- 统一表达三种结果语义：命令执行完成、超时、因内核子系统错误而未提交
- 与内核负 errno 语言协作：`not_success_errno` 携带负 errno 在模块内透传，
  跨出驱动时由 `NVMe::command_result_errno(r)` 归一化为 `int`

## 字段布局

```
128 bit union:
  cmd_spcify [63:0]   — 专用字段（语义由 result_type 决定）
  result_type [67:64]  — 结果类型枚举
  reserved   [111:68]  — 保留
  status     [126:112] — NVMe 命令完成状态（仅 command_executed 有效）
```

`not_success_errno` 的负 errno 通道是并行的 `err_fields` 视图：

```cpp
struct {
    int32_t  err;
    uint32_t reserved;
} __attribute__((packed)) err_fields;
```

`err_fields` 与 `fields` 共享前 4 字节（即 `cmd_spcify` 的低 32 位），
不改变 `command_result_t` 的 16 字节二进制布局。

**不能通过 `dwords[4]` 直接读写字段**，必须通过 `fields` 结构体。

## 三种 result_type

常量定义在 `NVMe::command_result_types`（`base.h`）。

### command_executed = 0

命令被成功提交到控制器且*已返回完成条目*。

| 字段 | 语义 |
|------|------|
| `cmd_spcify` | 命令完成条目的 `cmd_spcify` 原文（完成 DW0 载荷） |
| `status` | NVMe 命令状态码（15-bit 原生状态，0 = 成功） |

消费端通过 `NVMe::status::is_error(r.fields.status)` 判断控制器是否报错。

### timeout = 1

命令提交到队列后，在超时周期内未收到完成条目。

`cmd_spcify` 和 `status` 未定义；`NVMe::command_result_errno(r)` 归一化为
`-ETIMEDOUT`。

### not_success_errno = 2

命令**未到达控制器**，因内核子系统（内存分配器、页表管理等）报错或驱动侧
拒绝/提交失败。

| 字段 | 语义 |
|------|------|
| `err_fields.err` | 显式负 errno（`int32_t`，约定 `< 0`） |
| `status` | 未定义 |

---

## not_success_errno 协议细则

### 生产端原则

必须使用 `NVMe::make_not_success_errno(err)` 构造函数（定义在 `NVMe_surface.h`，
`namespace NVMe`）：

```cpp
inline command_result_t make_not_success_errno(int err)
{
    command_result_t r{};
    r.fields.result_type = command_result_types::not_success_errno;
    r.err_fields.err     = err < 0 ? err : -EIO;
    return r;
}
```

- 传入值必须为负 errno（`< 0`）；非负值由构造函数兜底为 `-EIO`，禁止把正数或
  位置码塞进错误通道。
- 取 errno 时遵循下层接口契约的透传/边界翻译规则，不在本层自造数值码。

> 为什么不放在 `base.h`：`base.h` 是纯硬件二进制契约，同时被
> `src/include/init/core_hardwares/nvme/` 的 init/panic 契约复用；那里不需要
> 驱动侧 errno 约定。因此 `command_result_t` 的**位布局**留在 `base.h`，
> 负 errno **构造与解码约定**留在驱动面 `NVMe_surface.h`。

**禁止**：
```cpp
// ❌ 丢失 errno：err_fields.err 默认为 0
return NVMe::command_result_t{
    .fields = { .result_type = NVMe::command_result_types::not_success_errno } };
```

### 消费端原则

统一先用 `NVMe::command_result_is_error(r)` 判失败，再用
`NVMe::command_result_errno(r)` 取归一化的负 errno：

```cpp
inline bool command_result_is_error(const command_result_t& r)
{
    return r.fields.result_type != command_result_types::command_executed ||
           status::is_error(static_cast<uint16_t>(r.fields.status));
}

// 把失败结果归一化为负 errno；成功返回 0。
inline int command_result_errno(const command_result_t& r)
{
    if (r.fields.result_type == command_result_types::not_success_errno)
        return r.err_fields.err < 0 ? r.err_fields.err : -EIO;
    if (r.fields.result_type == command_result_types::timeout)
        return -ETIMEDOUT;
    if (r.fields.result_type != command_result_types::command_executed)
        return -EIO;
    if (status::is_error(static_cast<uint16_t>(r.fields.status)))
        return -EIO;
    return 0;
}
```

- `command_result_errno` 对 `not_success_errno` 原样返回 `err_fields.err`（负值）；
  对 `timeout` 返回 `-ETIMEDOUT`；对硬件完成但 `status` 报错返回 `-EIO`。
- 需要区分「未提交/超时/控制器状态错误」的调用方先看 `r.fields.result_type`
  （需要具体 NVMe 状态码时看 `r.fields.status`），再决定日志或映射。
- 若需要把 `-EIO` 进一步细化为对外契约中的具体 errno（如驱动方法契约只承诺
  `-ENOENT/-EINVAL`），在边界层按契约翻译并保留源点日志，禁止野 errno 穿透。

### 桥接纪律（command_result_t → int 负 errno）

任何返回 `int`（负 errno，成熟接口）的函数，如果调用了返回 `command_result_t`
的子函数（如 `cmd_submit_and_process`、`io_queue_init`、`hmb_alloc`、
`identify_*` 等），按以下优先级处理：

```
r.fields.result_type
├── not_success_errno (2) → NVMe::command_result_errno(r) 原样透传负 errno
├── timeout (1)           → 归一化为 -ETIMEDOUT
└── command_executed (0)
    ├── status 无错误      → 继续正常流程
    └── status 有错误      → 归一化为 -EIO（需要时记录 NVMe status 上下文）
```

```cpp
// 标准桥接模式
const NVMe::command_result_t r = some_nvme_command(...);
if (NVMe::command_result_is_error(r)) {
    const int rc = NVMe::command_result_errno(r);
    if (r.fields.result_type == NVMe::command_result_types::not_success_errno) {
        return rc;                       // 负 errno 向上透传
    }
    pr_err("[NVMe] command failed rc=%d\n", rc);
    return rc;                           // timeout / status 错误的归一化结果
}
```

`not_success_errno` 不再是旧复合错误描述符的载荷通道，禁止把
`err_fields.err` 当成旧编码或用它承载非 errno 语义。

## 角色边界

| 角色 | 职责 |
|------|------|
| 设计方 | 编排 `not_success_errno` 协议、审核桥接代码与 errno 契约 |
| AI | 根据本规范生成符合协议的生产/消费代码，不得在 `command_result_t` 协议外新增字段语义 |
