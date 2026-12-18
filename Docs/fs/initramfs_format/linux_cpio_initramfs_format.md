# Linux initramfs 镜像的“芽孢态”字节格式（SVR4 newc/crc cpio）

> 事实来源（2026-12-14 查证）：
> - Linux 7.3.5 源码树：`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5`
> - 内核解包器：`init/initramfs.c`、`init/initramfs_internal.h`
> - 内建镜像生产者：`usr/gen_init_cpio.c`、`usr/gen_initramfs.sh`、`usr/Makefile`、`usr/Kconfig`
> - 压缩魔数表：`lib/decompress.c`（`decompress_method()`）
> - 嵌入汇编：`usr/initramfs_data.S`
> - 本树配置：`.config`（`CONFIG_INITRAMFS_SOURCE=""`、`CONFIG_BLK_DEV_INITRD=y`、`CONFIG_RD_*=y`、`CONFIG_INITRAMFS_PRESERVE_MTIME=y`）
> - 产物实例：`usr/initramfs_data.cpio`、`usr/initramfs_data.o`、`vmlinux`
>
> 定位：**解释 Linux 侧 initramfs 在“尚未解包、仍以镜像字节存在”这一状态（芽孢态）下的文件结构与字段定义**。
> 本文只描述 Linux 7.3.5 代码与产物的事实，不修改 SparrowOS 自有格式，也不与
> 同目录的 `initramfs_format.md`（SparrowOS 自定义扁平格式）混用。

---

## 0. 一句话总结

Linux 的 initramfs 芽孢态**不是自定义二进制头**，而是标准的 **SVR4 cpio“newc”格式**
（magic `070701`）或其带校验变体 **“crc”格式**（magic `070702`），按配置可选地再套一层
压缩容器（gzip / bzip2 / lzma / xz / lzo / lz4 / zstd）：

```
[ 可选压缩外壳（整段 cpio 流被压缩） ]
  entry[0] = 110B ASCII 头 + 名字(含 NUL，补零到 4B) + 数据(补零到 4B)
  entry[1] = ...
  ...
  entry[n] = "TRAILER!!!" 终止项
  0x00 填充到整个归档长度 512B 对齐（gen_init_cpio 的落盘习惯）
```

每个条目头是 **110 字节的 ASCII 十六进制文本**，固定 13 个 8 字符字段：

```
magic(6B) + ino + mode + uid + gid + nlink + mtime + filesize
          + devmajor + devminor + rdevmajor + rdevminor
          + namesize + check                         // 13 × 8 = 104B
```

芽孢态有两种承载位置：

1. **内建进 `vmlinux`**：`usr/initramfs_data.o` 的 `.init.ramfs` 段，符号
   `__irf_start` / `__irf_end`，大小符号 `__initramfs_size`；
2. **引导器传入的外部 initramfs/initrd**：放在 `initrd_start .. initrd_end`
   指向的内存区间，由同一个 `unpack_to_rootfs()` 解析。

运行期解包后，条目变成 rootfs（ramfs/tmpfs）里的目录、文件、符号链接、设备节点等；
**芽孢态本身没有 inode 表、没有目录树结构、没有超级块，只有顺序排列的 cpio 条目流**。
目录层级完全由每个条目的名字字符串（如 `dev/console`）隐含。

---

## 1. 生产与消费链路

### 1.1 内建 initramfs 的生产（`usr/`）

`usr/Makefile` 的关键分支：

| `CONFIG_INITRAMFS_SOURCE` | 行为 |
|---|---|
| 空 | 使用 `usr/default_cpio_list` 生成最小 initramfs |
| 单个 `*.cpio` 文件 | 直接作为 cpio 输入（`cpio-data := $(ramfs-input)`） |
| 单个 `*.cpio.*` 文件（如 `.cpio.gz`） | 直接使用且 `compress-y := copy`，**避免二次压缩** |
| 目录 / 列表文件（空格分隔多个） | `gen_initramfs.sh` 汇总成 cpio 列表，调用 `gen_init_cpio` 生成 `usr/initramfs_data.cpio` |

本树 `.config` 中：

```
CONFIG_BLK_DEV_INITRD=y
CONFIG_INITRAMFS_SOURCE=""
CONFIG_RD_GZIP=y
CONFIG_RD_BZIP2=y
CONFIG_RD_LZMA=y
CONFIG_RD_XZ=y
CONFIG_RD_LZO=y
CONFIG_RD_LZ4=y
CONFIG_RD_ZSTD=y
CONFIG_INITRAMFS_PRESERVE_MTIME=y
```

因此本树内建镜像来自 `usr/default_cpio_list`：

```
# SPDX-License-Identifier: GPL-2.0-only
# This is a very simple, default initramfs

dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /root 0700 0 0
```

实际生成物 `usr/initramfs_data.cpio` 为 512 字节，见 §9。

`usr/gen_init_cpio` 支持的列表行语法（`usr/gen_init_cpio.c` 的 `usage`）：

```
file  <name> <location> <mode> <uid> <gid> [<hard links>...]
dir   <name> <mode> <uid> <gid>
nod   <name> <mode> <uid> <gid> <dev_type: b|c> <maj> <min>
slink <name> <target> <mode> <uid> <gid>
pipe  <name> <mode> <uid> <gid>
sock  <name> <mode> <uid> <gid>
```

- `<mode>` 是八进制权限位；生产者负责再或上文件类型位（`S_IFREG` / `S_IFDIR` /
  `S_IFLNK` / `S_IFBLK` / `S_IFCHR` / `S_IFIFO` / `S_IFSOCK`）；
- 名字开头的 `/` 会被生产者去掉（`if (name[0] == '/') name++;`），所以归档内
  标准写法是相对 rootfs 根的名字，如 `dev/console`；
- `gen_init_cpio` 选项：
  - `-t <timestamp>`：统一 mtime（正则文件默认保留源文件 mtime，`-t` 时全部用给定值）；
  - `-c`：生成 `070702` 并写入数据校验和；
  - `-a <data_align>`：尝试把文件数据对齐到给定 4 的倍数，手段是把对齐填充塞进
    `namesize` 区域（best-effort，受 `PATH_MAX` 限制）；
  - `-o <file>`：输出到文件而不是 stdout。

`gen_init_cpio` 生成结束时调用 `cpio_trailer()`，写 `TRAILER!!!` 终止项并把整个
输出补齐到 **512 字节边界**。

### 1.2 压缩外壳（`usr/Makefile`）

`compress-y` 由 `CONFIG_INITRAMFS_COMPRESSION_*` 选择：

| 配置 | `compress-y` | 工具 |
|---|---|---|
| 默认 / `INITRAMFS_COMPRESSION_NONE` | `copy` | 不压缩 |
| `GZIP` | `gzip` | gzip |
| `BZIP2` | `bzip2` | bzip2 |
| `LZMA` | `lzma` | lzma |
| `XZ` | `xzmisc` | xz |
| `LZO` | `lzo` | lzop |
| `LZ4` | `lz4` | lz4 |
| `ZSTD` | `zstd` | zstd |

`initramfs_inc_data` 是压缩后的单一文件，随后由 `usr/initramfs_data.S` 嵌入。

### 1.3 嵌入 `vmlinux`

`usr/initramfs_data.S`：

```asm
.section .init.ramfs,"a"
__irf_start:
.incbin "usr/initramfs_inc_data"
__irf_end:
.section .init.ramfs.info,"a"
.globl __initramfs_size
__initramfs_size:
#ifdef CONFIG_64BIT
        .quad __irf_end - __irf_start
#else
        .long __irf_end - __irf_start
#endif
```

内核在 `init/initramfs.c` 中引用：

```c
extern char __initramfs_start[];
extern unsigned long __initramfs_size;
```

链接后 `.init.ramfs` 就是芽孢态原始字节流（可能已经是压缩格式），
`.init.ramfs.info` 只放一个长度字。

### 1.4 内核消费入口

`populate_rootfs()` 注册为 `rootfs_initcall`，默认异步调度
`do_populate_rootfs()`（可用启动参数 `initramfs_async=0` 改同步）。它依次：

1. `unpack_to_rootfs(__initramfs_start, __initramfs_size)` 解包**内建** initramfs；
   失败直接 `panic`；
2. 若引导器提供了 `initrd_start/initrd_end`，且未启用 `CONFIG_INITRAMFS_FORCE`，
   用**同一个** `unpack_to_rootfs()` 解包外部镜像；失败时若配置了
   `CONFIG_BLK_DEV_RAM`，会把原始字节写成 `/initrd.image`（旧式块 initrd 兼容路径），
   否则打印 `Initramfs unpacking failed`；
3. 解包完成后，除非启动参数 `retain_initrd` / 架构 `keepinitrd`，释放外部 initrd 内存。

`unpack_to_rootfs()` 逐字节流解析，支持：

- 未压缩 cpio（起始字节 `'0'` 且当前偏移 4 字节对齐时直接进入 `write_buffer`）；
- 任意支持算法的压缩流（`decompress_method()` 按 2 字节魔数探测）；
- **多个归档拼接**：前一个归档末尾的 `0x00` 填充会被跳过，遇到下一个 `'0'`
  （未压缩 cpio）或下一个压缩魔数时继续解包；
- 解压器回调解出的流由 `flush_buffer()` 喂给同一个状态机，遇到 `'0'` 或 `0x00`
  重新同步。

---

## 2. 未压缩归档的顶层字节布局

设归档基址为 `base`：

```
base + 0
┌─────────────────────────────────────────────────────────────┐
│ entry 0                                                     │
│   +0     cpio_header（110 B，ASCII 文本）                    │
│   +110   name（namesize B，末尾 '\0'）                       │
│   +...   zero pad，使 (header+name) 总长 4B 对齐             │
│   +...   file data（filesize B，仅普通文件/符号链接等有）    │
│   +...   zero pad，使整个条目结束位置 4B 对齐                │
├─────────────────────────────────────────────────────────────┤
│ entry 1 ...                                                 │
├─────────────────────────────────────────────────────────────┤
│ TRAILER 项：mode=0，filesize=0，name="TRAILER!!!\0"         │
│   同样按 4B 对齐                                            │
├─────────────────────────────────────────────────────────────┤
│ 0x00 填充到归档总长度 512B 对齐（gen_init_cpio 的落盘习惯）  │
└─────────────────────────────────────────────────────────────┘
```

关键点：

1. 所有对齐都是**相对归档起始**的 4 字节对齐（`gen_init_cpio` 用全局 `offset`
   变量计算 `padlen(offset, 4)`）；
2. 名字区长度是 `namesize` 再补到 `header(110)+name` 整体 4 字节对齐：补零字节数
   `pad = (4 - ((110 + namesize) & 3)) & 3`；
3. 数据区长度是 `filesize`，之后补零到当前归档偏移 4 字节对齐；
4. 因为 `110 % 4 == 2`，填充规律可写为：
   - 从 110B 头结束到数据开始的距离 = `N_ALIGN(namesize) = ((namesize + 1) & ~3) + 2`
     （`init/initramfs.c` 的宏）；
   - 条目总长 = `110 + N_ALIGN(namesize) + filesize`，再向上 4 字节对齐；
5. 终止项之后按 `gen_init_cpio` 习惯补到 512 字节整数倍；内核解析器只要求
   后续为 `0x00` 填充（`do_reset()`），但外部归档通常也遵守 512B 对齐惯例。

---

## 3. `newc` / `crc` 头字段定义（110 字节）

头格式固定 110 字节，全部为 **ASCII 十六进制文本**，无 NUL 结尾。
前 6 字节是 magic 字符串，后 13 个字段每个 8 个十六进制字符（大写小写均可，
`gen_init_cpio` 用 `%08X` 大写输出）。数值按**文本表示的大端 32 位**编码；
内核 `parse_header()` 用 `hex2bin()` 解码 52 字节到 13 个 `__be32`，再
`be32_to_cpu()` 取主机序。

| 偏移 | 长度 | 字段（惯例名） | `gen_init_cpio` 产出 | 内核语义 |
|---:|---:|---|---|---|
| 0 | 6 | `magic` | `070701` 或 `070702` | 只认这两种；`070707` 报错并提示 `use -H newc option`；其它报 `no cpio magic` |
| 6 | 8 | `c_ino` | 自增 inode 号（初值 721） | 硬链接识别键的一部分 |
| 14 | 8 | `c_mode` | 权限位 \| `S_IFxxx` | 决定条目类型与权限、创建动作 |
| 22 | 8 | `c_uid` | uid | 解包后 `chown` |
| 30 | 8 | `c_gid` | gid | 解包后 `chown` |
| 38 | 8 | `c_nlink` | 普通/特殊文件 1；硬链接组为链接数；dir/pipe/sock 为 2 | `nlink >= 2` 且类型一致时走硬链接查找 |
| 46 | 8 | `c_mtime` | 秒级 Unix 时间戳 | 受 `CONFIG_INITRAMFS_PRESERVE_MTIME` 影响；目录 mtime 延后到子项建完再设 |
| 54 | 8 | `c_filesize` | 数据段字节数 | 普通文件为内容长度；符号链接为目标串（含 NUL）长度；硬链接仅最后一个链接带大小；其它类型为 0 |
| 62 | 8 | `c_devmajor` | `gen_init_cpio` 固定写 3 | 归档所在设备号；仅作硬链接识别键的一部分，不用于创建节点 |
| 70 | 8 | `c_devminor` | `gen_init_cpio` 固定写 1 | 同上 |
| 78 | 8 | `c_rdevmajor` | `nod` 的 maj；其它 0 | 设备节点真实主设备号，`MKDEV` 编码进 `rdev` |
| 86 | 8 | `c_rdevminor` | `nod` 的 min；其它 0 | 设备节点真实次设备号 |
| 94 | 8 | `c_namesize` | `strlen(name)+1`（含结尾 NUL；`-a` 对齐时可能再含尾部补零） | 名字长度；内核校验 `0 < namesize <= PATH_MAX`，且 `name[namesize-1] == '\0'` |
| 102 | 8 | `c_check` | `-c` 时为数据字节和低 32 位；否则 0 | 仅 magic `070702` 时核对：`sum(data bytes) mod 2^32 == c_check` |

### 3.1 magic 与校验和

- `070701`（newc）：`c_check` 约定为 0，内核置 `csum_present = false`，不校验；
- `070702`（crc）：`c_check = Σ datasize_i (uint32 低 32 位)`，内核置
  `csum_present = true`，在 `do_copy()` 写完文件数据后比较 `io_csum != hdr_csum`，
  不等则 `error("bad data checksum")`；
- 注意这不是 CRC32 算法，而是**字节累加和**（`gen_init_cpio` 的
  `cpio_mkfile_csum()` 与内核 `xwrite()` 中的 `io_csum += p[i]` 一致）；
- 0 长度普通文件（`size == 0`）即使 `-c` 也写 `check = 0`；
- 符号链接的 body（目标串）是否计入校验：生产者 `cpio_mkslink()` 写死的 `check`
  字段就是 0；内核只在普通文件 `do_copy()` 中校验。

### 3.2 `c_mode` 类型位

内核按 POSIX `S_IFMT` 位判断条目类型并执行不同动作：

| 类型 | 典型 `mode` 八进制/十六进制 | 内核动作 |
|---|---|---|
| 普通文件 `S_IFREG` | `0100644` / `0x81A4` | 创建/截断文件，写入 `c_filesize` 字节；`chown`/`chmod`；设置 mtime |
| 目录 `S_IFDIR` | `0040755` / `0x41ED` | `init_mkdir`；`chown`/`chmod`；mtime 加入 `dir_list` 延后处理 |
| 符号链接 `S_IFLNK` | `0120777` / `0xA1FF` | 名字后紧跟目标字符串（`c_filesize` 字节，含 NUL），`init_symlink`；lchown |
| 块设备 `S_IFBLK` | `0060600` / `0x61A0` | `init_mknod`，使用 `rdev = MKDEV(rmajor, rminor)` |
| 字符设备 `S_IFCHR` | `0020600` / `0x21A0` | 同上（如 `/dev/console` 为 `c 5 1`） |
| FIFO `S_IFIFO` | `0010644` | `init_mknod` |
| 套接字 `S_IFSOCK` | `0140755` | `init_mknod` |

其它说明：

- 目录/设备/FIFO/套接字条目的 `c_filesize` 必须为 0；内核在 `do_header()` 中
  对非普通文件且 `body_len != 0` 的情况走跳过路径；
- 符号链接的 body 长度受 `PATH_MAX` 限制（`if (body_len > PATH_MAX) return 0;`）；
- 如果同名路径已存在但类型不同，内核 `clean_path()` 会先删掉旧对象
  （目录用 `rmdir`，其它用 `unlink`）再按新条目创建；
- 同名重复条目后出现的会覆盖/替换先出现的（`O_TRUNC` / `clean_path`）。

### 3.3 `c_mtime` 与 `CONFIG_INITRAMFS_PRESERVE_MTIME`

- 字段宽度只有 32 位无符号秒（`time64_t mtime` 由 `be32_to_cpu()` 结果赋值），
  **2106 年溢出**（代码注释 `/* breaks in y2106 */`）；`gen_init_cpio` 对超过
  `0xffffffff` 或负值会裁剪并告警/拒绝；
- 启用 `CONFIG_INITRAMFS_PRESERVE_MTIME` 时：
  - 普通文件在写完数据后 `do_utime_path()`；
  - 符号链接/设备/FIFO/socket `do_utime()`；
  - 目录的 mtime 先记录进 `dir_list`，全部解包完由 `dir_utime()` 统一补设，
    避免创建子项时把目录 mtime 刷掉；
- 未启用时全部 `do_utime*` 为空实现，条目仍解析但 mtime 丢弃。

### 3.4 `c_nlink` / 硬链接

- `gen_init_cpio` 的 `file` 行支持一个源文件挂多个归档路径，产生同一 `c_ino`、
  相同 `c_nlink`、相同 `c_mode`/mtime/uid/gid 的多个条目；
- **只有最后一个链接的 `c_filesize` 非 0 并携带数据**，前面的链接 `filesize=0`；
- 内核 `maybe_link()`：当 `nlink >= 2` 时，以 `(major, minor, ino, mode & S_IFMT)`
  为键在 32 桶哈希表里查已有名字；命中且不是第一次链接则 `init_link(old, new)`；
- 哈希表在遇到 `TRAILER!!!` 或整个归档结束时由 `free_hash()` 释放。

### 3.5 `c_namesize` 与 alignment 扩展

- 标准：`c_namesize = strlen(name) + 1`（含结尾 `\0`），名字区再补零到 4 字节；
- `gen_init_cpio -a <align>` 的特殊写法：把**额外对齐零字节算进 `namesize`**，
  使得 `header(110) + namesize` 恰好把后续数据推到 `align` 边界；
  `namesize` 最后仍为 `\0`（名字的实际 NUL 之后还有补零），内核
  `collected[name_len - 1] != '\0'` 检查通过，`strcmp` 在第一个 NUL 停止；
- 任何 `namesize` 超过 `PATH_MAX` 或为 0 的条目，内核直接忽略（`state = SkipIt`）；
- 名字区分大小写，不做路径规范化；`gen_init_cpio` 已去掉开头 `/`，标准归档内
  名字是相对路径（`dev/console`）。

---

## 4. 压缩容器与多段拼接

### 4.1 内核可识别的压缩魔数（`lib/decompress.c`）

`decompress_method()` 只看前 2 字节，并受 `CONFIG_DECOMPRESS_*` 是否编译支持约束：

| 前 2 字节 | 探测名 | 解压器 | 内核配置（由 `CONFIG_RD_*` select） |
|---|---|---|---|
| `1f 8b`、`1f 9e` | `gzip` | `gunzip` | `CONFIG_RD_GZIP` → `DECOMPRESS_GZIP` |
| `42 5a` | `bzip2` | `bunzip2` | `CONFIG_RD_BZIP2` |
| `5d 00` | `lzma` | `unlzma` | `CONFIG_RD_LZMA` |
| `fd 37` | `xz` | `unxz` | `CONFIG_RD_XZ` |
| `89 4c` | `lzo` | `unlzo` | `CONFIG_RD_LZO` |
| `02 21` | `lz4` | `unlz4` | `CONFIG_RD_LZ4` |
| `28 b5` | `zstd` | `unzstd` | `CONFIG_RD_ZSTD` |

若魔数被识别但对应解压器未编入内核，会报
`compression method %s not configured` 并失败；完全不认识的 2 字节报
`invalid magic at start of compressed archive`。

### 4.2 压缩外壳位置

压缩是对**整个 cpio 归档字节流**做的，不是按条目压缩：

```
gzip/zstd/... wrapper {
    cpio entry stream (110B headers + padded names + padded data + TRAILER + zero padding)
}
```

因此芽孢态检查步骤是：

1. 看开头 2 字节是否命中上表；命中就先按该算法解压得到原始 cpio 字节流；
2. 解压结果的字节流必须能被 `unpack_to_rootfs()` 的状态机消费：
   `'0'` 开头（4 字节对齐）进入 cpio 头解析，条目之间/之后允许 `0x00` 填充；
3. 允许一个容器里/流中拼接多个归档段：例如内核自带 initramfs 与引导器传入
   的 initrd 是分两次 `unpack_to_rootfs()` 调用解包的；单个输入流内部也支持
   多段压缩/未压缩归档以零字节分隔后继续（`flush_buffer()` 的 `'0'`/`0` 重同步）。

> 注意：`unpack_to_rootfs()` 对未压缩 cpio 的入口条件是 `*buf == '0' &&
> !(this_header & 3)`；所以未压缩 cpio 必须从 4 字节对齐位置开始，若前面有
> 零填充，内核会逐字节跳过零，直到遇到 `'0'` 且偏移对齐。

---

## 5. 内核解包状态机（与字段的对应关系）

`init/initramfs.c` 的状态机 `enum state`：

```
Start → Collect → GotHeader → SkipIt → GotName → CopyFile → GotSymlink → Reset
```

| 状态/函数 | 行为 |
|---|---|
| `do_start` | 读 110B header 到 `header_buf` |
| `do_header` | 校验 magic（`070701`/`070702`）；`parse_header()` 解码 13 个字段；计算 `next_header = align4(header_end + N_ALIGN(namesize) + filesize)`；`name_len <= 0 || > PATH_MAX` 则跳过；符号链接收集 `N_ALIGN(namesize)+body_len`；普通文件或 `body_len==0`（如目录/设备/TRAILER）收集名字 |
| `do_name` | 校验名字末尾 NUL；`TRAILER!!!` → `free_hash()` 并进入零填充收尾；`clean_path()` 清理类型冲突；按 `S_IFREG`/`S_IFDIR`/`S_IFBLK|CHR|IFO|SOCK` 分派创建；普通文件设置 `vfs_fchown/fchmod`，`body_len` 非 0 时 `vfs_truncate`，转入 `CopyFile` |
| `do_copy` | 流式写普通文件数据；结束时校验 `070702` 的字节和并设置 mtime；`xwrite()` 同时累加 `io_csum` |
| `do_symlink` | 用名字区后的 body 建符号链接，`init_chown(..., AT_SYMLINK_NOFOLLOW)`，设 mtime |
| `do_skip` | 跳过不需要解释的文件数据或整个不需要的条目，按 `next_header` 对齐到下一个条目 |
| `do_reset` | 消耗 `0x00` 填充；若还有非零数据且当前偏移非 4 字节对齐，报 `broken padding` |
| `flush_buffer` | 压缩流回调：把解压出的字节喂状态机；遇到 `'0'` 重置到 `Start`，遇到 `0` 重置到 `Reset`，否则 `junk within compressed archive` |

解析失败的 `error()` 只记录第一条错误消息，`unpack_to_rootfs()` 返回该字符串；
内建 initramfs 失败会 panic，外部 initrd 失败则走前述兼容/日志分支。

---

## 6. 本树实际产物实例（512 字节内建镜像）

本树 `.config` 为 `CONFIG_INITRAMFS_SOURCE=""`，使用 `usr/default_cpio_list`。
构建产物 `usr/initramfs_data.cpio` 共 **512 字节**，`file` 识别为
`ASCII cpio archive (SVR4 with no CRC)`，对应 `usr/initramfs_data.o` 的
`.init.ramfs` 段大小为 `0x200`（512B）。按 newc 解析得到：

| 偏移 | magic | ino | mode | uid/gid | nlink | mtime | filesize | dev | rdev | namesize | name |
|---:|---|---:|---|---|---|---:|---:|---|---|---:|---|
| `0x000` | `070701` | 721 | `0o40755` | 0/0 | 2 | 1795083238 | 0 | 3/1 | 0/0 | 4 | `dev\0` |
| `0x074` | `070701` | 722 | `0o20600` | 0/0 | 1 | 1795083238 | 0 | 3/1 | 5/1 | 12 | `dev/console\0` |
| `0x0f0` | `070701` | 723 | `0o40700` | 0/0 | 2 | 1795083238 | 0 | 3/1 | 0/0 | 5 | `root\0` |
| `0x164` | `070701` | 0 | 0 | 0/0 | 1 | 0 | 0 | 0/0 | 0/0 | 11 | `TRAILER!!!\0` |

校验布局：

- 第 0 条：`0x000` 头 110B 到 `0x06E`；名字 `dev\0` 4B 到 `0x072`，补 2 字节到 `0x074`；
- 第 1 条：`0x074` 头 110B 到 `0x0E2`；名字 `dev/console\0` 12B 到 `0x0EE`，补 2 字节到 `0x0F0`；
- 第 2 条：`0x0F0` 头 110B 到 `0x15E`；名字 `root\0` 5B 到 `0x163`，补 1 字节到 `0x164`；
- TRAILER：`0x164` 头 110B 到 `0x1D2`；名字 `TRAILER!!!\0` 11B 到 `0x1DD`，补 3 字节到 `0x1E0`；
- 剩余 `0x1E0..0x200` 共 32 字节全为 `0x00`（512B 对齐）。

内核视角：

```c
extern char __initramfs_start[];
extern unsigned long __initramfs_size; // 0x200
```

`populate_rootfs()` → `unpack_to_rootfs(__initramfs_start, 0x200)` 解出
`/dev`（0755）、`/dev/console`（字符设备 5:1）、`/root`（0700）。

---

## 7. 可执行 Python 解析器（newc/crc）

以下脚本直接解析未压缩的 Linux `newc`/`crc` cpio（若输入是压缩外壳，先用对应工具
解压；脚本只检查前 2 字节并给出提示）：

```python
#!/usr/bin/env python3
"""Parse Linux SVR4 newc/crc cpio initramfs archive."""
import struct
import sys

HDR = 110
FIELDS = (
    "ino", "mode", "uid", "gid", "nlink", "mtime", "filesize",
    "devmajor", "devminor", "rdevmajor", "rdevminor", "namesize", "check",
)

MAGICS = {
    b"\x1f\x8b": "gzip", b"\x1f\x9e": "gzip",
    b"\x42\x5a": "bzip2",
    b"\x5d\x00": "lzma",
    b"\xfd\x37": "xz",
    b"\x89\x4c": "lzo",
    b"\x02\x21": "lz4",
    b"\x28\xb5": "zstd",
}


def parse_hdr(blob, off):
    h = blob[off:off + HDR]
    if len(h) != HDR:
        raise ValueError(f"truncated header at 0x{off:x}")
    magic = h[:6].decode("ascii")
    if magic not in ("070701", "070702"):
        raise ValueError(f"unsupported cpio magic {magic!r} at 0x{off:x}")
    vals = {}
    for i, name in enumerate(FIELDS):
        s = h[6 + i * 8:14 + i * 8].decode("ascii")
        vals[name] = int(s, 16)
    return magic, vals


def pad4(x):
    return (x + 3) & ~3


def parse(path):
    blob = open(path, "rb").read()
    if len(blob) >= 2 and blob[:2] in MAGICS:
        raise SystemExit(
            f"compressed ({MAGICS[blob[:2]]}); decompress first, e.g. gzip -dc"
        )
    entries = []
    off = 0
    while True:
        hdr_off = off
        magic, f = parse_hdr(blob, off)
        name_off = off + HDR
        namesize = f["namesize"]
        if namesize == 0:
            raise ValueError(f"namesize=0 at 0x{hdr_off:x}")
        name_raw = blob[name_off:name_off + namesize]
        if len(name_raw) != namesize or name_raw[-1] != 0:
            raise ValueError(f"bad name at 0x{hdr_off:x}")
        name = name_raw[:-1].decode("utf-8", "surrogateescape")

        # header + name padded to 4B relative to archive start
        data_off = pad4(name_off + namesize)
        size = f["filesize"]
        data = blob[data_off:data_off + size]
        if len(data) != size:
            raise ValueError(f"truncated data for {name!r}")

        if magic == "070702":
            csum = sum(data) & 0xFFFFFFFF
            if size and csum != f["check"]:
                raise ValueError(f"checksum mismatch for {name!r}: "
                                 f"0x{csum:x} != 0x{f['check']:x}")

        entries.append({
            "offset": hdr_off,
            "magic": magic,
            "name": name,
            **f,
            "data": data,
        })

        if name == "TRAILER!!!":
            off = pad4(data_off + size)
            break
        off = pad4(data_off + size)

    tail = blob[off:]
    if any(tail):
        raise ValueError(f"non-zero trailing padding at 0x{off:x}")
    return entries, len(blob)


if __name__ == "__main__":
    entries, total = parse(sys.argv[1])
    print(f"archive={sys.argv[1]} size={total}")
    for e in entries:
        print(f"0x{e['offset']:06x} {e['magic']} ino={e['ino']} "
              f"mode={e['mode']:#o} uid={e['uid']} gid={e['gid']} "
              f"nlink={e['nlink']} mtime={e['mtime']} "
              f"size={e['filesize']} dev={e['devmajor']}/{e['devminor']} "
              f"rdev={e['rdevmajor']}/{e['rdevminor']} "
              f"check=0x{e['check']:08x} name={e['name']!r}")
```

对本文树的实例运行：

```sh
python3 parse_linux_cpio.py \
  /mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/usr/initramfs_data.cpio
```

应输出 4 条（`dev`、`dev/console`、`root`、`TRAILER!!!`），总长 512。

---

## 8. 与 SparrowOS 自定义 `initramfs.img` 的对照

两者都叫“initramfs”，但**字节格式完全不同，不能互解析**：

| 维度 | Linux initramfs | SparrowOS `initramfs.img`（见 `initramfs_format.md`） |
|---|---|---|
| 芽孢态格式 | SVR4 cpio `newc`（`070701`）或 `crc`（`070702`） | 自定义 64B header（magic `0x34a6346adb9e0fe2`） |
| 元数据形态 | 每条当前条目一个 110B ASCII 头 + 名字字符串 | 集中 `file_entry[count]`（24B/条）+ 路径字符串区 |
| 文件类型 | 有 `mode` 类型位：普通/目录/符号链接/设备/FIFO/socket | 只有普通文件条目，无类型字段 |
| 权限/属主 | `mode`、`uid`、`gid` | 无 |
| 时间戳 | `mtime` 32 位秒 | 无 |
| 硬链接/设备 | `ino` + `nlink` 硬链接；`rdevmajor/rdevminor` | 无 |
| 校验 | 可选字节累加和（`070702` 的 `check`） | 无 |
| 对齐 | 每段 4 字节相对归档对齐；末尾常 512B 对齐 | metadata 8B 对齐；文件数据无逐文件对齐 |
| 终止符 | `TRAILER!!!` 条目 | 由 `file_entry_count` 计数，无终止符 |
| 压缩 | 可选整段压缩（gzip/bzip2/lzma/xz/lzo/lz4/zstd） | 当前无压缩 |
| 承载 | 嵌入 `vmlinux` `.init.ramfs`；或引导器传入 initrd | 作为文件由 `PlayOSLoader` 读入内存，再由 init 解析 |
| 解析入口 | 内核 `init/initramfs.c::unpack_to_rootfs()` | init/user 侧 `initramfs_lookup()` / 未来溶解为 tmpfs |

本文只作为 Linux 侧参考事实；SparrowOS 侧的字段与解析约束仍以同目录
`initramfs_format.md` 和对应代码为准。

---

## 9. 坑位清单

1. **不要用 `070707` 老 ASCII cpio 或二进制 cpio**：内核只接受 `070701`/`070702`，
   看到 `070707` 直接报 `incorrect cpio method used: use -H newc option`。
2. **头是 110B ASCII，不是二进制结构体**：所有字段都是 8 字符十六进制文本，
   没有 C 结构体对齐/padding，解析时不要直接 `memcpy` 成整型。
3. **13 个字段都是 32 位**：mtime 在 2106 年溢出，filesize 上限 4GiB-1，
   uid/gid/major/minor 等也是 32 位语义；`gen_init_cpio` 在 host 侧对 mtime /
   文件大小做了裁剪或拒绝。
4. **`c_namesize` 含结尾 NUL**；名字区补零不属于 `namesize`（除非 `-a` 对齐模式
   把填充算进 `namesize`，此时 NUL 后还有零，内核只检查最后一个字节是 NUL）。
5. **对齐基准是归档起始偏移**：`header+name` 整体 4B 对齐、`header+name+data`
   整体 4B 对齐；不是每个字段各自对齐。
6. **不要把 `c_devmajor/c_devminor` 当成设备节点号**：真正用于 `mknod` 的是
   `c_rdevmajor/c_rdevminor`；前者只参与硬链接键。
7. **`070702` 的 `check` 是字节累加和，不是 CRC**；`070701` 的 `check` 不校验。
8. **TRAILER 后到归档/段尾应为零填充**；内核允许通过零填充拼下一段归档，但
   非零垃圾会触发 `junk within compressed archive` / `broken padding`。
9. **压缩是整段而非逐条**：外部 `.cpio.gz` 等直接交给内核时，要求内核编入对应
   `CONFIG_RD_*`/`DECOMPRESS_*`；单 `.cpio.*` 源路径要避免 build 再压一次。
10. **内建与外部镜像先后叠加到同一个 rootfs**：同名条目后者覆盖/替换前者，
    类型冲突由 `clean_path()` 处理；不是“二选一”。
11. **内建 initramfs 解析失败是 panic**；外部 initrd 解析失败可落到旧式
    `/initrd.image` 或错误日志。
12. **目录 mtime 是延迟设置的**（`dir_list` → `dir_utime()`），顺序解析时不要
    假设目录头里的 mtime 在子项创建前就已落地。

---

## 10. 检查与验证命令

### 10.1 看文件类型与原始头

```sh
cd /mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5
file usr/initramfs_data.cpio
xxd -g1 -l 160 usr/initramfs_data.cpio
```

### 10.2 看嵌入 ELF 段与符号

```sh
readelf -SW usr/initramfs_data.o
readelf -sW usr/initramfs_data.o
objdump -s -j .init.ramfs usr/initramfs_data.o | head -30
```

### 10.3 看内核侧配置与链接符号

```sh
grep -E 'CONFIG_INITRAMFS_SOURCE|CONFIG_BLK_DEV_INITRD|CONFIG_INITRAMFS_PRESERVE_MTIME|CONFIG_RD_' .config
nm -n vmlinux | grep -E '__initramfs_start|__initramfs_size|__irf_'
```

### 10.4 用内核自带/宿主 cpio 工具

```sh
# 若系统装了 cpio
cpio -itv < usr/initramfs_data.cpio

# 对压缩的 initramfs 先按魔数解压再喂解析器，例如 gzip：
gzip -dc some-initramfs.img | python3 parse_linux_cpio.py -
```

---

## 11. 源码索引

| 作用 | 路径（相对 Linux 7.3.5 源码根） |
|---|---|
| 内核解包器与状态机 | `init/initramfs.c` |
| 头长度常量 `CPIO_HDRLEN 110` | `init/initramfs_internal.h` |
| 解包单元测试（边界样本） | `init/initramfs_test.c` |
| cpio 归档生成器 | `usr/gen_init_cpio.c` |
| 目录/列表汇总脚本 | `usr/gen_initramfs.sh` |
| 默认最小 initramfs 列表 | `usr/default_cpio_list` |
| 构建规则与压缩选择 | `usr/Makefile` |
| Kconfig（INITRAMFS_SOURCE / RD_* / 压缩模式 / mtime） | `usr/Kconfig`、`init/Kconfig` |
| 嵌入段汇编 | `usr/initramfs_data.S` |
| 压缩魔数探测 | `lib/decompress.c` |
| 本树配置 | `.config` |
| 本树生成物 | `usr/initramfs_data.cpio`、`usr/initramfs_data.o`、`vmlinux` |
