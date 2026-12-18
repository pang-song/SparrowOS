# mmio-asm-assert —— MMIO 写序列的反汇编断言

> 依据：`Docs/Debug/BUG_mmio_optimized_away_draft.md` §4.5 / §5.1
> 定位：**只读工具**。输入是已构建的 ELF（`kernel.elf` / `panic.elf`）或单个
> `.o`，输出 PASS/FAIL；不构建、不改源码。

## 为什么

MMIO 写被 `-O1+` 当成普通内存写做 DSE / 合并 / 重排，**构建不报错、TCG 也可能
照样起到 kshell**——单元测试抓不到。唯一能守住的是机器码本身。这个脚本把
"关键写还在、顺序没变、循环没折叠"变成可判绿的断言，能跨 O0/O1/O2/O3 复用。

## 用法

```sh
# 完整内核（ioapic + NVMe 全部断言）
dev_tools/mmio-asm-assert/mmio_asm_assert.py build/kernel/kernel.elf build/kernel-rel/kernel.elf

# 单个 ioapic TU 的 .o（没有 NVMe 符号，需 --skip-nvme）
dev_tools/mmio-asm-assert/mmio_asm_assert.py --skip-nvme ioapic-O1.o ioapic-O3.o

# 看每条检查命中的指令
dev_tools/mmio-asm-assert/mmio_asm_assert.py -v build/kernel-rel/kernel.elf
```

退出码：`0` = 全部通过；`1` = 有断言失败；其它 = 用法/objdump 错误。

## 断言清单

| 目标 | 断言 |
|---|---|
| `ioapic_driver::set_rte_raw` | 两次 select + 两次 window 写都在；序列为 S,W,S,W（select 先于 window）；第一次 window 写前有 `shr $0x20`（高 32 位先算 → high 在前） |
| `ioapic_driver::irq_regist` | 若内联了 MMIO 写：同样要 S,W,S,W；若委托 `set_rte_raw`：函数体里必须能找到它的地址（链接产物）或重定位引用（`.o`）——**找不到就 FAIL**，不静默通过 |
| `ioapic_driver::ioapic_driver` | 至少一处 `movl $0x10000,0x10(base)` mask 写；mask 写之后存在回跳到它的 backward branch（逐引脚屏蔽循环未折叠）；循环内 select 先于 mask 写 |
| `NVMe_Controller::sq_dorbell_write` | 存在寄存器源的 store（doorbell 写），且其后有 `mfence`。`--skip-nvme` 可跳过 |

符号被内联/改名时**不会静默通过**：按符号名找不到函数会打印
`symbol not found` 并计入 FAIL，由人判断是改名还是被优化没了。

## 四档复现（本次整改用的方法）

```sh
# O0 / O2：官方构建
cmake --build build/kernel     --target kernel.elf   # -O0
cmake --build build/kernel-rel --target kernel.elf   # -O2

# O1 / O3：从 build/kernel-rel 的 compile_commands.json 取 ioapic.cpp 的命令，
#         把 -O2 换成 -O1/-O3，输出单 TU .o
dev_tools/mmio-asm-assert/compile_ioapic_tu.py 1 /tmp/ioapic-O1.o
dev_tools/mmio-asm-assert/compile_ioapic_tu.py 3 /tmp/ioapic-O3.o

dev_tools/mmio-asm-assert/mmio_asm_assert.py --skip-nvme /tmp/ioapic-O1.o /tmp/ioapic-O3.o
```

## 与 CI 的关系

这是"优化构建默认化"的前置门之一（draft §5.1），不是完整验收：
还需要 TCG 键盘/NVMe/r8169 自检与真机复验。建议在优化档进入默认构建前，
把它接进构建后检查（对 `kernel.elf` 跑一次）。
