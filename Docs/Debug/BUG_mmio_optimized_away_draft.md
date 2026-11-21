# MMIO 在优化编译下被删除/重排 —— 优化构建前置整改

> 状态：**draft（未整改完，不得当契约）**
> 日期：2026-11-21
> 来源：E1 实验（-O3 + strip 上机）暴露 i8042 键盘 IRQ 失效；编译产物对照确认
> 根因在 MMIO 访问没有告诉编译器“这是有副作用的寄存器写”。
> 处置：**在把优化档作为默认构建之前，MMIO 相关代码必须全量整改并通过四档反汇编断言。**

---

## 0. 一句话

现在的 MMIO 代码只在 `-O0` 下成立。`-O1` 起编译器就可以把寄存器写当成普通内存写
做死存储消除（DSE）、合并、重排；已经抓到 IOAPIC 的 RTE 写入被删掉一半、
顺序被颠倒、“屏蔽所有引脚”的循环被折叠成一次写。

---

## 1. 触发事件与边界

### 1.1 现象

- LpVice 上以 `-O3 + strip` 构建上机后，**大写锁定 LED 不随按键变化**（键盘 IRQ 不工作）。
- 同一份二进制在 TCG 下能起到 `kshell`，看起来“能启动”，掩盖了驱动已死。

### 1.2 不是本文原因的现象

- Linux 侧 `/rfs`、`/rfs-kernel` 挂载失败：
  `mount: unknown filesystem type 'ravenfs'`。
  实际原因是内核已升到 `7.3.5-arch1-1`，而 `ravenfs-dkms` 只有
  `ravenfs/0.2.4: added`（未为 7.3.5 构建）。**与优化编译无关**，不要混为一谈。

### 1.3 因果链（已证实部分 / 推断部分）

- **已证实**：优化后 `ioapic_driver::set_rte_raw` / `irq_regist` 生成的机器码错误（§2）。
- **已证实**：`i8042_init()` 通过 `main_router->irq_regist(1, ...)` 安装键盘 IRQ1。
- **推断**（待修复后复验）：IRQ1 的 RTE 没有被正确写入 → IOAPIC 不投递 IRQ1 →
  `i8042_cpp_enter` 不进 → 没有 key event → 不会调用 `i8042_request_led` → LED 不跟随。
- `i8042` 控制器本身大概率是初始化成功的（`i8042_present=true`）；
  坏的是**中断路由**，不是键盘控制器。

---

## 2. 证据：O0 / O1 / O2 / O3 对照

### 2.1 复现构建

```sh
# 源树拷贝后 out-of-place 构建，避免污染工作树
rsync -a --exclude .git --exclude out --exclude build \
      /home/PS/PS_git/OS_pj_uefi/kernel/ /tmp/opencode/kernel-o2/
cd /tmp/opencode/kernel-o2
rm -rf CMakeCache.txt CMakeFiles
cmake -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_FLAGS_RELEASE="-O2" -DCMAKE_C_FLAGS_RELEASE="-O2" .
make -j22 kernel.elf
```

> ⚠️ 注意：项目 `cmake/compile-options.cmake` 的 Release 分支追加 `-O2`，
> 而 CMake 自带 `CMAKE_CXX_FLAGS_RELEASE = "-O3 -DNDEBUG"`，**最后一个优化档获胜**。
> 所以“标准 Release”实际是 `-O3`；要真 `-O2` 必须显式覆盖
> `CMAKE_CXX_FLAGS_RELEASE`。E1 的诚实标注是 `-O3`（+`-DNDEBUG`）。

> ✅ **已修（2026-11-21）**：`cmake/compile-options.cmake` 现在先清空 CMake 内置的
> `RELEASE` / `MINSIZEREL` / `RELWITHDEBINFO` 三组 flag，Release 的唯一优化档
> 就是 `-O2`；并且只接受 `Debug` / `Release` 两个构建类型，其余直接 FATAL_ERROR，
> 不留“暗档”。不注入 `-DNDEBUG`（全树无运行期 `assert()`，57 处全是
> `static_assert`，编译期求值、任何档位都验）。验证：Release 配置的
> `flags.make` 里只剩 `-O2 -g -gdwarf-4`，无 `-O3`、无 `-DNDEBUG`。
> 本文 §2 的 O0/O1/O2/O3 对照数据是修复前的构建，结论不受影响。

### 2.2 `ioapic_driver::set_rte_raw`：高 32 位整段消失

源码（`src/arch/x86_64/core_hardwares/x86_arch/ioapic.cpp:82`）：

```cpp
head->select_reg = 0x10 + rte*2 + 1;   // 选高 32 位
head->window_reg = high;               // destination / delivery mode
head->select_reg = 0x10 + rte*2;       // 选低 32 位
head->window_reg = low;                // vector / mask
```

- **O0**：四条写都在。
- **O1 / O2 / O3**（三档机器码一致）：

```asm
mov  rax,[rdi+0x48]        ; head
lea  ecx,[rsi+rsi*0x1+0x10]
mov  DWORD PTR [rax],ecx   ; select
mov  DWORD PTR [rax+0x10],edx   ; window = 低 32 位
ret
```

高 32 位那一对 `select/window` 被当成死存储删除了。

### 2.3 `ioapic_driver::irq_regist`：select/window 顺序颠倒

- **O0**：先 `select` 后 `window`（正确）。
- **O1 / O2 / O3**：

```asm
mov  DWORD PTR [rdx+0x10],eax   ; ← 先写 window
mov  DWORD PTR [rdx],ecx        ; ← 后写 select
```

IOAPIC 契约是**先 IOREGSEL、后 IOWIN**；反序等于把值写进上一次选中的寄存器。

### 2.4 `ioapic_driver::ioapic_driver`：屏蔽所有引脚的循环被折叠

源码（构造）：

```cpp
for (uint8_t i = 0; i < max_redirection_entries; i++) {
    head->select_reg = 0x10 + i*2;
    head->window_reg = 0x00010000;   // mask
}
```

O2 实际只剩一次写（`kernel-o2.elf`，ctor `0xffff800000028210` 附近）：

```asm
mov  [rax],edx                  ; select = 0x10 + (max-1)*2
mov  DWORD PTR [rax+0x10],0x10000
ret                             ; 循环没了：只屏蔽了最后一个引脚
```

### 2.5 根因

```cpp
// src/include/arch/x86_64/core_hardwares/ioapic.h:32
struct regs_head{
    uint32_t select_reg;   // ← 不是 volatile
    uint32_t reserved[3];
    uint32_t window_reg;   // ← 不是 volatile
};
regs_head* head;           // ← 不是 volatile 指针
```

C++ 的 observable behavior 里没有“写这个地址有硬件副作用”。只要指针/成员不是
`volatile`，`-O1` 起就允许：

1. 删除被后续写覆盖的 store（DSE）；
2. 合并同地址写；
3. 重排互不别名的普通 store。

**这不是 -O3 专属问题，-O1 就已经坏。**

---

## 3. 影响面（按证据强度分级）

### 3.1 已证实（反汇编）

| 位置 | 问题 |
|---|---|
| `ioapic.h:32` `regs_head` | 非 volatile；RTE 高 32 位被删、顺序被换、屏蔽循环被折叠 |
| `ioapic.cpp:82` `set_rte_raw` | 同上 |
| `ioapic.cpp:118` `irq_regist` | 同上 |

### 3.2 高危（同类模式，待逐项反汇编确认）

| 位置 | 问题 |
|---|---|
| `NVMe_surface.h:198` `head_regs_t* head_regs` | 非 volatile；控制器寄存器（CC/AQA/ASQ/ACQ/INTMS）可被合并/重排 |
| `NVMe_surface.h:199` `uint32_t* doorbells` | 非 volatile；`NVMe_utils.cpp:15/21` 的 doorbell 写只跟 `mfence`，可被编译器挪到队列写之前 |
| `r8169_kernel_msix.cpp:53-55` | 注释明写“顺序靠 mfence 保证，不靠 volatile”——这是错的；MSI-X 表项是普通 UC 内存，仍需要编译屏障 |
| `<sys/io.h>` 的 `inb/outb` | `asm volatile` 但**无 `"memory"` clobber**；i8042 / 串口的周边内存访问可越过端口 I/O 重排 |
| `GlobalKernelStatus`（`panic.h:15`） | 非 atomic / 非 volatile，跨 CPU 读；低风险但语义不对 |

### 3.3 待全树扫描

- 所有 `reinterpret_cast<...*>` 得到的寄存器块；
- 所有 `struct` 形式的 MMIO 布局（`packed` 不等于 `volatile`）；
- 所有“写序列 + `mfence`”但没有编译屏障的地方；
- 所有把 `volatile` 视图转回非 volatile 结构体指针的地方。

---

## 4. 整改原则（纪律草案）

1. **MMIO 寄存器块一律 volatile**：成员 `volatile`，或指针 `volatile T*`；
   二选一，不允许“结构体普通指针 + 靠 mfence”。
2. **写序列用编译屏障界定**：
   ```cpp
   #define COMPILER_BARRIER() asm volatile("" ::: "memory")
   ```
   CPU 顺序需要 `mfence` 时，**编译屏障 + mfence 两者都要**；`mfence` 不挡编译器。
3. **禁止**把 MMIO 指针 cast 成非 volatile 结构体指针；
   `r8169_kernel_msix.cpp` 那条“不靠 volatile”的注释要删。
4. **端口 I/O 自己包一层**，带 `: : : "memory"`；不要直接吃 glibc `<sys/io.h>`。
5. **每个驱动补“反汇编断言”**（比单元测试便宜，且能跨档位守住）：
   - 关键 MMIO 写必须在 O1/O2/O3 三档都出现；
   - 关键写序列的顺序必须保持；
   - 循环形态的 MMIO 写不得被折叠。
6. **优化构建默认化之前**，至少 O0/O1/O2 三档全绿 + TCG 驱动自检通过 + 冷却。

---

## 5. 验收门槛（建议）

### 5.1 反汇编断言（必须）

- `set_rte_raw`：出现**两次** `mov [rax+0x10]`（high、low）且 high 在前。
- `irq_regist`：`mov [rdx]`（select）必须在 `mov [rdx+0x10]`（window）之前。
- `ioapic_driver` 构造函数：屏蔽写次数 ≥ `max_redirection_entries`（或保留循环）。
- NVMe：doorbell 写与队列写之间必须有编译屏障；`head_regs` 关键写不得被合并。

**已整改证据（2026-11-21，ioapic）**：`ioapic_driver::head` 改为
`volatile regs_head*`（结构体布局/尺寸不变）。g++ 单 TU 反汇编 O0/O1/O2/O3：
`set_rte_raw` 四次写（select高→window高→select低→window低）全在，high 在前；
`irq_regist`（O2/O3 内联后）同样四写有序；构造函数掩码循环保留（`add $0x2` +
条件跳回）。volatile 已足够，**未**额外加编译屏障。O2 TCG：`RESULT=KSHELL` /
`REASON=MATCH`。

**已整改证据（2026-11-21，NVMe）**：`NVMe::head_regs_t` 全部字段 volatile
（布局/sizeof/offset 不变，static_assert 仍通过；选字段而非指针，避免
`wait_for_ready` / `get_head_regs` 签名改动），`doorbells` 改 `volatile uint32_t*`，
doorbell 写前加 `asm volatile("" ::: "memory")`（mfence 保留在其后）。O2 kernel.elf
反汇编 `second_stage_init`：CC(0x14)←EN0、AQA(0x24)、ASQ(0x28)、ACQ(0x30)、
CC(0x14)←EN1、INTMS(0x0c)←0 六笔全部还在；doorbell 写后 `mfence` 仍在。

**已整改证据（2026-11-21，端口 I/O / r8169 MSI-X）**：新建
`src/include/arch/x86_64/port_io.h`（inb/inw/inl/outb/outw/outl，全部
`asm volatile ... : "memory"`）；全树 8 个直接吃 `<sys/io.h>` 的 TU 全部切换，
`serial_port.cpp` 的私有 inb/outb 也改用同一封装。`r8169_kernel_msix.cpp` 的
表项指针改 `volatile MSIX_entry_t*`，mask/program 序列两侧加编译屏障，
“不靠 volatile、靠 mfence”的注释已删。Debug/Release 构建通过，O2 TCG
`RESULT=KSHELL` / `REASON=MATCH`。

**反汇编断言工具（2026-11-21）**：`Tools/mmio-asm-assert/mmio_asm_assert.py`
把 §5.1 的三条检查固化成可判绿脚本（另有 NVMe doorbell store/mfence 检查）。
修复后产物：O0/O2 kernel.elf 全绿（17/17）；O1/O3 单 TU .o + `--skip-nvme`
全绿（30/30）。修复前 `base-O2.o` 被正确判红（set_rte_raw 只剩 1 组写、
构造函数循环缺失、irq_regist 委托路径找不到）。符号缺失时脚本 FAIL 并打印
`symbol not found`，不会静默通过。

### 5.2 运行验证（必须）

- TCG：`kbdstatus` 的 `events` 随按键增长；`kbdinject 0x3a` 能触发真实 IRQ1；
  `kbdled caps toggle` 返回 `OK` 且 `ok` 计数增长。
- TCG：NVMe `identify` / 队列创建成功；r8169 至少 tx/rx 各一笔。
- 真机：caps LED 跟手、打字可用；SparrowOS 侧 ravenfs 日志卷挂载成功。

### 5.3 文档升级

本文在“四档全绿 + TCG + 真机”通过并冷却后才能改名 `_spec.md`；
在此之前只记录结论与证据，不承诺实现细节。

---

## 6. 待办清单

- [x] `ioapic.h`：`regs_head` 字段 volatile（选用 `volatile regs_head*`，布局不变）
- [x] `ioapic.cpp`：`set_rte_raw` / `irq_regist` 顺序保持（四档反汇编证明 volatile 已足够，未加编译屏障）
- [x] `ioapic.cpp` 构造函数：逐引脚屏蔽循环在 O1/O2/O3 均保留
- [x] NVMe：`head_regs_t` 字段 + `doorbells` volatile 化；doorbell 写前加编译屏障
- [x] r8169：MSI-X 表项访问加编译屏障；修正注释
- [x] 端口 I/O：自建 `inb/outb`（带 memory clobber），全树不再包含 `<sys/io.h>`
- [ ] 全树扫描非 volatile MMIO 结构体
- [x] 三档反汇编断言脚本（`Tools/mmio-asm-assert/`，O0/O1/O2/O3 均可跑）
- [ ] TCG 键盘/NVMe/r8169 自检
- [ ] 真机复验

---

## 7. 复现样本

- `/tmp/opencode/kernel-o1.elf`（-O1，带符号）
- `/tmp/opencode/kernel-o2.elf`（-O2，带符号）
- E1 上机样本：`/home/PS/PS_git/OS_pj_uefi/real_mechain_test/work/lpvice/`
  （`-O3 -DNDEBUG` + `strip --strip-all`）

> 样本是临时路径；如果要用作长期证据，应转存到 `bugs_materials/` 或
> `Docs/Debug/` 的附件目录，并在 git 里记录 sha256。
