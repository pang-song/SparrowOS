# vmcore-inspect —— SparrowOS 全量内存转储（ELF core）解析器

读一份 ELF core，判断它**是不是 SparrowOS 的全量内存转储**，并把 SPARROW note
的全部字段打印出来，顺带做一组结构自洽检查。

盘上结构的唯一来源是内核源码树里的 `src/include/abi/sparrowos_vmcore.h`
（`SparrowOS_note_struct_t` + note 的 owner/type 常量）。本工具直接 include 它，
和写入方共用同一份布局与 `static_assert` —— **改字段两边一起编译期炸**，不存在
"工具忘了跟着改"这种假故障。

---

## 1. 为什么需要它

- `readelf` / `gdb` 只认 ELF 层，note 的 desc 是厂商私有内容，它们会直接跳过；
- 手写 `python struct.unpack` 每次照着头文件抄偏移，抄错一次就得出错误结论。
  本项目已经踩过：旧 `rfs_admin vmcore` 按 64 B 旧布局解析新 note，报出
  "magic 不符 / segments 不符"的假故障；
- 转储有 8 GiB，工具只读 ELF 头 + phdr + note（几 KB），不碰段数据，
  秒级出结果。

## 2. 构建

独立 CMake 工程（宿主 libc/libstdc++，**不进内核 freestanding 构建**）：

```sh
cmake -S dev_tools/vmcore-inspect -B build/vmcore-inspect
cmake --build build/vmcore-inspect
```

默认从 `<kernel>/src/include` 取 ABI 头；worktree / 交叉取头时：

```sh
cmake -S dev_tools/vmcore-inspect -B build/vmcore-inspect \
      -DSPARROWOS_KERNEL_ROOT=/path/to/kernel
```

## 3. 用法

转储通常躺在 RavenFS 镜像里，先取出来（离线镜像前提，见 rfs_admin）：

```sh
rfs_admin ravenfs-data.img ls -l /
rfs_admin ravenfs-data.img get /sparrowOS_full_mem_xxx.vmcore /tmp/dump.vmcore
```

再解析：

```sh
./build/vmcore-inspect/vmcore-inspect /tmp/dump.vmcore
./build/vmcore-inspect/vmcore-inspect --phdrs /tmp/dump.vmcore   # 连段表一起打
./build/vmcore-inspect/vmcore-inspect --quiet /tmp/dump.vmcore   # 只出 RESULT 行
```

退出码：

| 码 | 含义 |
|----|------|
| 0 | 判定为 SparrowOS 转储，**完整**且自洽 |
| 1 | 判定失败 / note 不是我们的 / 未完成 / 截断 / 不自洽 |
| 2 | 用法错误或 IO 失败 |

## 4. 输出长什么样

```
== SPARROW note ============================================
位置             : PT_NOTE[0]，nhdr @ 0x3f8，desc @ 0x40c
namesz / descsz  : 8 / 288（期望 288，兼容 v1=176）
type             : 0x53504d44（"SPMD"）
owner            : "SPARROW"

-- desc 字段（SparrowOS_note_struct_t, 288 B）--
dump_start_posix_s    : 1793268988  (2026-10-29 10:16:28.000060000 UTC)
start_dump_ns         : 60000
end_dump_ns           : 151216000
dump_end_posix_s      : 1793269010  (2026-10-29 10:16:50.151216000 UTC)
dump 耗时             : 22151156000 ns（22.151 s）
all_dump_bytes_count  : 8589393920 B
logical_processor_count: 6
executor_x2apic_id    : 0
GS_complex_base       : 0x2c51000

-- kintervals[4]（vm_interval, 32 B each）--
[1] .data    vpn=0xffff800000200 ppn=0x1602 npages=1 (tag=0x0)
     vaddr=0xffff800000200000 paddr=0x1602000 bytes=4096 (0.00 MiB)
     access=KWR-G cache=WB in_dump=yes
...
== 判定 ====================================================
RESULT is_sparrowos_dump=YES complete=YES consistent=YES failed=0 warned=0
```

- `access`：`K`=is_kernel `W`=is_writeable `R`=is_readable `X`=is_executable
  `G`=is_global（`pgaccess` 位域直读，不是猜的）；
- `in_dump`：该段物理区间是否真的落在某个 PT_LOAD 里（"导航图说在这，
  转储里有没有"）。

## 5. 判定与检查规则

**是不是 SparrowOS 转储（三层）**

1. ELF 层：ELF64 / 小端 / `ET_CORE` / `EM_X86_64` / `p_vaddr == p_paddr`
   （非 paging 的物理地址视图）；
2. note 层：`PT_NOTE` 里存在 owner `"SPARROW"` 且 type `0x53504D44` 的 note；
3. desc 层：`descsz ∈ {176, 288}`（v1 / v2）。只中前两层会明确报"desc 尺寸不符"，不会硬解。

**完成语义（不信任任何自报标志）**

- note 是**最后**写的：`dump_end_posix_s != 0` 才算完成；全零 = 中途掉电；
- 文件尺寸 == `max(p_offset + p_filesz)`：少了报截断（缺多少字节），
  多了报尾巴垃圾（WARN）。

**其余自洽检查**

- `all_dump_bytes_count == Σ PT_LOAD p_filesz`；
- 时间窗口 `t0 <= t1`、纳秒字段在 `[0, 1e9)`；
- `logical_processor_count > 0`；
- `GS_complex_base` 与 `kintervals[0..3]` 都完整落在某个 PT_LOAD 内；
- `kintervals` 物理区间两两不重叠（重叠只 WARN —— 刻意共享页时不算错）。

## 6. 盘上布局（写死在 abi 头里，这里只做速查）

note 帧：`Elf64_Nhdr{namesz=8, descsz=288, type=0x53504D44}` ‖ `"SPARROW\0"` ‖ desc
（v1 = 176 B：没有尾部的 `kernel_id`，读到按"身份未知"降级）

| 偏移 | 字段 | 类型 |
|------|------|------|
| 0 | `dump_start_posix_s` | u64 POSIX 秒 |
| 8 | `start_dump_ns` | u32 |
| 12 | `end_dump_ns` | u32 |
| 16 | `dump_end_posix_s` | u64 POSIX 秒 |
| 24 | `all_dump_bytes_count` | u64 |
| 32 | `logical_processor_count` | u32 |
| 36 | `executor_x2apic_id` | u32 |
| 40 | `GS_complex_base` | u64 PA |
| 48 | `kintervals[4]` | `vm_interval` × 4（各 32 B） |
| 176 | `kernel_id` | `kernel_identity_t`（112 B，**v2 新增**） |

`kintervals` 下标：`0=.text 1=.data 2=.rodata 3=.bss`（`sparrowos_kernel_segment_index`）。

`kernel_id`（`abi/kernel_identity.h`）：`struct_bytes / layout_version / build_id_len /
build_id[20] / seg_hash_mask / image_bytes / seg_fnv64[4] / seg_bytes[4]`。
**全零 = 身份未知**（v1 老 dump、init 未交接）。它证明的是"这份 ELF 文件"（build_id）
与"init 真搬进内存的那些字节"（seg_fnv64），详见
`Docs/Postmortem/postmortem_automation_draft.md` §4 的三轴判读。

## 7. 不做什么

- 不解析 CPU 寄存器、不做符号化、不重建虚拟地址视图 —— 那些是
  `gdb kernel.elf <core>` 与 `dev_tools/tcg-trace/vmcore-mkcore.py` 的活；
  本工具只回答"是不是我们的转储、根在哪"。
- 不校验内容哈希 —— note 里本来就没有（自举污染使"未篡改快照"不存在，
  详见 `abi/sparrowos_vmcore.h` 的头注释）。
- 不改镜像、不写文件，纯只读。
