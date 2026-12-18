# 魔法断点前端（kshell_v2_ci）

> guest 侧 `src/include/util/kshell_v2_ci.h` / `src/kshell_v2/kshell_v2_ci.cpp`；宿主侧 `dev_tools/kshell-ci/`。
> 定位：**特殊用途前端** —— 需要宿主逐条注入命令、中途看现场时才用它。
>
> 2026-11-25 起：**日常回归不再走这里**。默认前端已改为 `SCRIPT`（initramfs 顺序脚本，
> 见 `SCRIPT_FRONTEND_DRAFT.md`），它用 stock QEMU 就能跑，不需要 patched QEMU / gdb 桩。
> 本文保留 magic-bp 的完整机制说明，供"要看现场 / 要逐步注入"的场景使用。

## 1. 原理

**魔法断点 = `outb(0xDB, 0x80)`。** 打过补丁的 QEMU（见 `dev_tools/tcg-trace/patches/qemu-ioport80-magic-bp.patch` 的
`hw/i386/pc.c::ioport80_write`）在此 `vm_stop(RUN_STATE_DEBUG)` 暂停整机；宿主（gdb/QMP）观测到 STOP 后
读写 guest 内存、再放行。未打补丁的 QEMU / 实体机上该写只是无害的 POST 口写。

## 2. 共享信箱（`g_kshell_v2_ci_mailbox` 是**指针**，宿主 gdb 先读指针再按偏移寻址）

```
host → guest :  in_ready(u32)  in_abort(u32)  in_line[512]
guest → host :  req_kind(u32)  out_ready(u32) out_count(u32) out_bytes(u32) out_area[16K]
```

信箱在 `kshell_v2_ci_frontend()` 首次被调用且该前端获选时才 FPA exact 分配
（16 KiB），未选中不占内存。`g_kshell_v2_ci_mailbox` 符号类型是
`kshell_v2_ci_mailbox*`：宿主必须先读这个指针值，为 0 = 未分配 → 明确报错
（`kshell_ci_driver.py` 的 `MailboxUnavailable`，不继续空转），非 0 才按结构体
偏移访问。

## 3. 一次交互（每次 STOP = 一次往返）

```
guest: get_line/confirm → 置 req_kind → outb(0xDB,0x80) ──vm_stop──▶ host
host : ① 若 out_ready：读走 out_area（上一轮输出）并清位
       ② 按 req_kind 回写：
            req_kind==INPUT(0)   → 写 in_line+in_ready（下一条命令）
            req_kind==CONFIRM(1) → 写 in_line+in_ready（"yes"/"no"）
            队列空 → 写 in_abort
       ③ 放行（gdb continue / QMP cont）
guest: 读 in_line → 继续；跑命令；emit_one_run() 把整片切片序列化进 out_area
```

`req_kind` 是**必须**的：否则前端无法区分"普通取行"与"危险命令确认问询"，
宿主会把下一条命令误当回答。

## 4. 三回调

- `get_line`：`req_kind=INPUT` → 断点 → 读 `in_line`（`in_abort` → 返回 -1）。
- `confirm(cmd_name)`：`req_kind=CONFIRM` → 断点 → 读回答（首词 yes → true）。
- `emit_one_run(run)`：把整片切片序列化成文本行 `[LEVEL] body\n` 写进 `out_area`（原子交付一次运行）。

## 5. 能力探测（`debug_cap`，端口 `0x0F8`）

补丁另在只读端口 `0x0F8` 回一个 **32-bit 位图**：
```
bit0      = 0        恒 0 —— "有效"标记（无设备时读回 0xFFFFFFFF，其 bit0=1）
bit1      = 1        魔法断点能力
bit2..31  = 0        保留
```
`debug_cap_magicbp_supported()` = `present(bit0==0) && (bit1)`。
**选址依据**：MTL datasheet §4.1.2（未列/保留口 → 读回全 1、写忽略、内部终止）；stock QEMU 该块只占
`0xF0`；避开 `0x80`(POST)、`0xF0`(ioportF0)、`0xF4-0xF7`(pc-testdev 示例)、`0xE8`(pc-testdev)。

## 6. 降级

`kshell_v2_frontend_select()`：`boot_cfg.kshell.frontend` ⊕ **能力门**。
若选 `ci_magicbp(3)` 而 `debug_cap_magicbp_supported()==false` → **降级回编译期默认**（`none`）。
故：人类 img(前端=none) 跑 patched QEMU → 零变化；CI img(前端=3) 跑 stock QEMU → 降级，**绝不挂死**。

## 7. 坑（务必知道）

- **每次 STOP 宿主必须回应**（写命令 / 回答 / abort），否则 guest 在 `get_line` 打转、反复触发 STOP。
- **不能用"停一下看谁应"来探测能力**（补丁在、无 host 放行 → 挂死整机）→ 用只读端口 `0x0F8`。
- guest 的 **`req_kind`/`confirm` 与宿主必须同步**（改一处要改两处）。
- STOP 检测：宿主驱动走 gdb `events.stop`；若某 accel 下 gdb 收不到 `vm_stop`，备选 QMP STOP。
- gdbstub 把**多 vCPU 呈现为多个 thread**；STOP 出现在**跑前端那个 vCPU**（初看 `[Switching to Thread 1.N]` 易懵，正常）。
- gdb 中 `add-symbol-file` 会弹 `(y or n)` 确认 → 非交互脚本需 `set confirm off`。
