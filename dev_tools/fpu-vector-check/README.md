# fpu-vector-check —— kernel.elf 向量指令门禁

0.1.0 FPU 解禁的 CI 门禁之一（路线图 `Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md` §4 第 4 条）。

## 它判什么

```
kernel.elf 反汇编中，任何使用 %xmm / %ymm / %zmm / %k0..%k7 寄存器操作数的指令 = 失败
```

命中 0 条 = 通过。

理由：`-mgeneral-regs-only` 的目的是让内核**永不读写向量寄存器**。内核态没有
FPU 上下文（只有用户任务的 `xsave_area`），一旦内核代码碰 xmm，就会：

- 在 `CR0.TS=1` 时触发 `#NM`，而 `#NM` handler 本身必须是 GPR-only → 递归；
- 在切换路径上污染「切出保存、切入恢复」的状态，把 A 任务的值串给 B 任务；
- 破坏 boot 模板里 xstate 头部（XSTATE_BV / XCOMP_BV）之外的保留字节。

## 为什么按寄存器判，不按助记符

| 情况 | 助记符 | 带向量寄存器？ | 本门禁 |
|---|---|---|---|
| boot 模板生成 | `fninit` / `ldmxcsr` / `xsave` / `xsaveopt` / `xsaves` | ❌ 操作数是内存区 | 放行（**不需要白名单**） |
| 用户态恢复 | `xrstor` / `xrstors` | ❌ 同上 | 放行 |
| 编译期意外生成 | `vmovaps %xmm0,...` / `vpxor %ymm...` | ✅ | **失败** |
| AMX / 未来扩展 | `ldtilecfg` / `tileloadd` | 目前不带 `%k`；`%k` 用于 mask 寄存器 | `%k0-7` 命中即失败 |

细节：

1. **放行 `fninit/ldmxcsr/xsave/xsaveopt/xsaves` 是免费的**：它们的操作数只有内存
   与 xsave 头，objdump 输出里看不到 `%xmm` 等记号。所以不必维护助记符白名单
   （白名单一旦失效就会静默放过真违规）。
2. **不能 grep `xmmword`**：那是 objdump 的**内存操作数尺寸说明符**（AT&T 下形如
   `xmmword ptr [rax]` 的注释、或数据段 dump 里的标注），不是寄存器；用它做判据
   会把「往 xsave 区做 SSE 宽度 memcpy」这类合法内存访问误判，也会漏掉
   `%ymm` / `%zmm` / `%k` 三条通道。
3. **`vzeroupper` / `vzeroall` 不带操作数**，本门禁放行：它们不载入/保存向量
   内容，不构成状态污染。若将来要禁，属于另一条判据（助记符级），另开脚本。

## 用法

```sh
# 默认读 build/kernel/kernel.elf（scripts/build_image.sh 的固定产物）
dev_tools/fpu-vector-check/check.sh

# 显式指定
dev_tools/fpu-vector-check/check.sh build/kernel/kernel.elf
dev_tools/fpu-vector-check/check.sh /path/to/other.elf
```

输出与退出码：

| 退出码 | 含义 |
|---|---|
| 0 | 0 命中，打印 `OK: ... 命中 0 条` |
| 1 | 有命中，打印命中行（最多前 40 条）+ 总计数 |
| 2 | 用法/环境错误（kernel.elf 不存在 / 无 objdump / 反汇编失败） |

`objdump` 可用 `OBJDUMP=` 环境变量替换（如交叉工具链）。

## 已知边界

- 只看**反汇编文本里的寄存器操作数**。若向量代码藏在 `.data` 里当字节数据（运行时
  拼指令再跳），反汇编看不到——这属于另一层审计，本门禁不覆盖。
- `objdump -d` 只反汇编可执行段；`.ltext` 之类的 orphan 段不会出现在 `-d` 里。
  当前 `kld.ld` 已显式收拢（宪法 §1.2），但门禁不能代替
  `readelf -SW kernel.elf | grep '\.ltext'` 那条人工检查。
- 检测的是「用没用向量寄存器」，不是「是不是向量助记符」。一条
  `movaps %xmm0,%xmm1` 与一条 `vmovaps %ymm0,%ymm1` 同等对待。

## 实测记录

- 2026-12-09，`build/kernel/kernel.elf`（WP6 接线时）：命中 0 条，退出码 0。
  结果见提交信息；后续 WP1–WP4 落地后需重跑。
