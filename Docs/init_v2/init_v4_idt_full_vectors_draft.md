# init.elf IDT 全向量入口 + 异常取证（v4 清算）

> 草案 — 2026-10-27（编译通过 + TCG 冒烟通过；待冷却后考虑升 spec）
> 关联代码：`src/init/Interrupts/Sysdef_exception_entries.asm`、
> `src/init/Interrupts/exceptions_handler.cpp`、`src/init/init_entry.asm`、
> `src/init/util/stack_trace.cpp`

---

## 1. 为什么清算

v4 之前 init.elf 的 IDT 只填了 12 个异常向量，且 gate descriptor 的
selector / type_attr 留 0（等于整张表 not-present）。实际后果：

- 任何未列出的向量 → #GP → #DF → 三重故障，串口一个字都没有；
- 已列出的 12 个向量也因 gate not-present 走不到 handler；
- `exceptions_handler.cpp` 的 12 个按名字拆的 handler 全部 `(void)frame`
  直接停机 —— 现场（寄存器 / 栈）没有留下。

v4 时代 init 已经能一路跑到 `init_jump_to_kernel`，异常取证必须补齐：
**256 个向量一个不落，统一入口，统一格式，打印完整上下文 + 栈回溯后停机。**

## 2. 统一 16B 序言（契约）

```asm
vec_stub_N:
    push strict qword N            ; 5B: 68 imm32（strict 阻止退化为 6A imm8）
    jmp  strict near vec_demux_common  ; 5B: E9 rel32
    times 6 nop                    ; 6B
```

- 每个桩**恰好 16 字节**，地址由 `vec_stub_table[256]` 顺序给出；
- 启动时 `init_entry.asm::FILL_IDT_ENTRIES` 循环 256 次填 gate：
  selector = 0x08（K_cs）、IST = 0、type_attr = 0x8E（interrupt gate）；
- 序言只负责把向量号压栈。上下文保存 / 错误码判定 / 分发全部下沉到
  `vec_demux_common`，避免 256 份代码各自漂移。

## 3. 帧 ABI（复用 `src/include/init/pt_regs.h`）

`R` = CPU 压完 iret 帧后的 rsp；`S = R-8` 是桩压入向量号后的 rsp。

```
桩        push vec                 → [S] = vec
demux     PUSH_GPRS (15 个)         → GPR 占 [S-120, S-8]
          [S] ← canary              （向量号槽改写成帧 self-check 魔数）
          push self(vec|flag)       → 帧基址 B = S-128
```

最终布局（与头文件逐字段一致）：

```
B+0          self_specify_magic = 向量号 | (有错误码 ? 1<<32 : 0)
B+8..B+120   rax rbx rcx rdx rsi rdi r8..r15 rbp
B+128        interrupt_context_specify_magic  (0x8000...0000 / ...0001)
B+136        errcode（有错向量）/ rip（无错向量）
B+144..      rip cs rflags rsp ss（有错向量整体后移一格）
```

- 错误码由 CPU 压入，桩不管；「向量 → 是否带错误码」用 64 位位图判定
  （8/10/11/12/13/14/17/21/29/30 全部 < 64；≥64 的向量先 `cmp` 挡掉，
  避免 `bt` 位下标 mod 64 造成软件 `int 72` 误判）。
- C++ 侧凭 `self >> 32` 判定该用 `x64_context` 还是
  `x64_context_no_errcode`，并校验 canary（`MISMATCH` 直接说明 ABI 漂移）。

## 4. 打印内容

`vec_demux_cpp`（`[[noreturn]]`）用 `init_printk` 输出：

1. 向量号 + 名称（0..31 异常名 / 32+ external/software）；
2. 15 个 GPR、errcode（若有）、iret 帧（RIP/CS/RFLAGS/RSP/SS）；
3. CR0/CR2/CR3/CR4/EFER、GDTR/IDTR、段选择子；
4. 帧自检（self / canary / expect）；
5. 肇事 RIP 符号 + RBP 链栈回溯；
6. `cli; hlt` 停机。

二次异常闸门：`g_in_demux` 置位后再进 handler 直接停机，绝不递归打印
（递归会把栈打穿成 #DF → 三重故障，现场全丢）。

## 5. 栈回溯（对齐 kernel panic 的 `else_trace`）

- 沿 RBP 链取 `[rbp]`（下一帧）、`[rbp+8]`（返回地址）；
- **只信 `[__init_stack_start, __init_stack_end)` 内的帧指针**：init 阶段
  异常只可能发生在自己的 `.stack` 段；`_init_entry` 尚未 `lea rsp,
  __init_stack_end` 的极早期窗口里 rbp 必然在栈外 → 直接停止回溯，
  绝不去读未映射页；
- 8B 对齐、严格单调上行、深度上限 64；
- 符号表：`phase_3b` 解包 `ksymbols.bin` 后 `init_trace::bind_ksymbols(p, size)`
  只记物理基址，查表经 `PHYACC_VA` 线性窗口读，不在异常现场建映射、不拷贝；
  `ksymbols.bin` 同时含 kernel.elf + init.elf 符号，init 的 RIP 与表内链接
  地址同空间（INIT_BASE = 32TiB）。3b 之前异常只有裸地址，属预期降级。

## 6. 顺手修掉的过渡 GDT bug

`init_entry.asm` 的过渡 GDT 原来用 `dw` 写单字节字段：

```asm
dw 0xFFFF, 0x0000, 0x00, 0x99, 0xAF, 0x00   ; 12B，不是 8B
```

导致每个 descriptor 变成 12 字节，index 1 的 access 落在错误偏移（=0，
not-present）。此前没有任何代码路径真正加载 0x08（CS/DS/SS 一直沿用
loader 的选择子缓存），所以一直没暴露；IDT gate 用 selector 0x08 后
`int n` 立刻 #GP(0x08)。已改为标准 8B 编码（`dw/db` 混合），GDT limit
从 0x1F 修正为 0x17。

## 7. 验证（本轮实测）

| 用例 | 结果 |
|------|------|
| 正常启动 TCG 至 kshell | `##KSH_READY##` 串口命中，无 PANIC/Triple fault |
| 临时注入 `int $0x80` | vector=128 / errcode=no / canary OK / 符号 `init_main+off` / 栈帧 `init_hang+0` |
| 临时注入写未映射地址 | vector=14 #PF / errcode=0x2 / CR2=目标地址 / canary OK / 符号 + 栈回溯正常 |

两次故障注入后已还原，最终产物只含正常路径。

## 8. 已知边界

- RBP 链依赖 `Debug(-O0)` 构建；Release(-O2) 下 GCC 默认 omit frame pointer，
  栈回溯会退化为只有肇事 RIP。要支持 Release 需给 init.elf 单独加
  `-fno-omit-frame-pointer`（构建配置改动，留给设计方拍板）。
- 无 IST：栈溢出类故障（rsp 已进 guard 洞）时 handler 自身也可能无法执行，
  这是"没有 IST"的固有边界，不属于本层能解决的问题。
- `##KSH_READY##` 是无条件直写 COM1 的启动探针（不经 kout/textConsole，
  避免 SCREEN 前端碾屏）；它不随 `boot_cfg.log.uart` 关断 —— 停止判据
  不应依赖运行期开关。
