> ⚠ **v0 历史存档（已退役，VFS 0.2.1 B6）**
>
> 本文记录的是旧 v0 initramfs（`header.version == 0`，线性 `file_entry` 表、
> `src/include/initramfs/fs_format.h`、`build_utils/initramfs_builder`）的字节布局与
> 解析方式。v0 解析兼容分支、旧格式头、旧 builder 均已在 B6 退役并从仓库删除，
> 现行镜像不再接受 `version == 0`。
>
> **现行契约**：
> - 镜像格式 v2：`Docs/fs/initramfs_format/format_v2_draft.md`
>   （`header.version == 1`，inode/dentry 树，`src/include/initramfs/fs_format_v2.h`）
> - 生产者配置：`Docs/fs/initramfs_format/builder_config_v2_draft.md`
>   （`user_utils/initramfs_builder_v2/`）
>
> 下列历史正文仅供考古，不作为现行契约。

---

# initramfs.img 字节格式解析（代码事实）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 事实来源（2026-12-14，commit `94953a1a`）：
> - 格式定义：`src/include/initramfs/fs_format.h`
> - 生产者：`build_utils/initramfs_builder/{builder.cpp,main.cpp}`
> - 构建入口：`scripts/build_image.sh`
> - UEFI 装载：`../edk2/PlayOSLoaderPkg/main.c`
> - init 侧锚定：`src/init/init_init.cpp` Phase 2.5
> - 运行期查表：`src/init/initramfs_lookup.cpp` / `src/include/init/initramfs_lookup.h`
>
> 定位：**解释现有字节格式**，供 0.2.1「tmpfs 溶解 initramfs」使用。
> 这不是新契约；若本文与代码冲突，以代码为准。
> 旧的 `Docs/initramfs/initramfs_specification.md` 是散文式规范，本文补字节级布局、
> 生产者实现与可执行解析算法。

---

## 0. 一句话总结

`initramfs.img` 是一个**无压缩、无校验、无目录项、无权限/时间戳**的扁平文件包：

```
[ 64B header ][ file_entry 数组 ][ 路径字符串区 ][ 8B 对齐填充 ][ 文件数据拼接区 ]
```

三个偏移全部是**相对偏移**，且基准不同：

| 偏移 | 基准 | 含义 |
|---|---|---|
| `metadata_seg_offset` | 镜像 base | 元数据段起点 |
| `data_seg_offset` | 镜像 base | 数据段起点 |
| `file_path_in_metadata_offset` | **metadata base** | 路径字符串相对元数据段起点 |
| `file_in_dataseg_offset` | **data base** | 文件数据相对数据段起点 |

---

## 1. 生产与消费链

### 1.1 生产

`scripts/build_image.sh` 调用：

```sh
build-gcc/build_utils/initramfs_builder/initramfs-builder \
    --config <abs config.json> \
    --root   <abs PROJECT_ROOT> \
    --out    <abs out/.../initramfs.img>
```

- 配置默认取 `configs/initramfs_config.json`，本机覆盖取 `var/initramfs_config.json`；
- 配置里每条只描述 `dest_path`（镜像内绝对路径）与 `src`（宿主源文件）；
- builder 按配置数组顺序读文件、算偏移、一次性写出；
- 输出先写临时名，成功后原子 `mv` 成 `initramfs.img`。

### 1.2 UEFI 装载

`../edk2/PlayOSLoaderPkg/main.c`：

```c
LoadedFiles[1] = load_file_in_image_filesystem(
    L"\\initramfs.img",
    LOADED_FILE_ENTRY_TYPE_BINARY,
    &Status
);
```

整个文件被连续读入内存，`raw_data` 是**物理地址（PA）**，
`file_size` 是镜像真实字节数。随后通过 `BootInfoHeader_v2.loaded_files`
交给 `init.elf`。

### 1.3 init 侧锚定

`src/init/init_init.cpp::initramfs_mark_used()`（Phase 2.5）：

- 在 `loaded_files` 里按名字 `\initramfs.img` 找到条目；
- `em->ramfs_base = ramfs->raw_data`（PA）；
- `em->ramfs_size = align_up(ramfs->file_size, 4096)`；
- `g_initramfs_pa = em->ramfs_base`；
- 把覆盖区间标成 `kernel_file_property`，**原位锚定，不再搬迁**。

因此后续所有解析都建立在 `PHYACC_VA(ramfs_base)` 得到的 init 世界窗口 VA 上。

### 1.4 当前消费方

| 消费方 | 取的文件 | 时机 |
|---|---|---|
| `src/init/phase_3a.cpp` | `/kernel.elf` | init Phase 3a |
| `src/init/phase_3b.cpp` | `/ksym_kernel.ksym` | init Phase 3b，拷贝到内核页 |
| `src/init/util/init_boot_cfg.cpp` | `/boot.cfg.blob` | init |
| `src/init/rowhammer/rh_config.cpp` | `/raw_hampper_reasearch.cfg` | init |
| `src/init/phase_4_panic_prepare.cpp` | `/panic.elf` | init Phase 4 |
| `src/user/elf_image.cpp` | 用户给的任意路径（当前主要是 `/tests/*`） | 运行期 `run`/`wait`（原 `uexec`） |
| `src/kshell_v2/kshell_v2_script.cpp` | `/scripts/*` | 运行期 kshell |
| `src/net/netdev_bringup.cpp`、`r8169_kshell_commands.cpp` | `/firmware/rtl8168h-2.fw` | 运行期 NIC 装配 |

> 0.2.1 的目标是让 `kshell` 和用户进程改走 VFS；
> **不是**让 `initramfs_lookup` 立刻完全消失——boot/init 消费方仍可保留。
> 固件加载这类运行期消费方需要单独盘点，见 §10.4。

---

## 2. 整体字节布局

设镜像起始地址（文件偏移或映射后的 VA/PA 基址）为 `base`：

```
base + 0x00   ┌──────────────────────────────────────────────┐
              │ initramfs_header（8 × uint64 = 64 B）        │
base + 0x40   ├──────────────────────────────────────────────┤
              │ file_entry[0]（24 B）                        │
              │ file_entry[1]                                │
              │ ...                                          │
              │ file_entry[count-1]                          │
              ├──────────────────────────────────────────────┤
              │ 路径字符串区（每条以 '\0' 结尾）             │
              │ "/kernel.elf\0" "/scripts/a.txt\0" ...      │
base+meta_off ├──────────────────────────────────────────────┤
 + meta_size  │ 填充 0，直到 8 字节对齐                     │
base+data_off ├──────────────────────────────────────────────┤
              │ 文件 0 数据                                  │
              │ 文件 1 数据                                  │
              │ ...（首尾相接，无逐文件对齐）               │
base+data_off ├──────────────────────────────────────────────┤
 + data_size  │ 镜像结束（通常无尾部填充）                  │
              └──────────────────────────────────────────────┘
```

关键关系（builder 实际写法）：

```
header_size     = sizeof(initramfs_header) = 64
meta_off        = 64
entries_size    = count * sizeof(file_entry) = count * 24
path_offs[i]    = entries_size + Σ_{j<i}(len(path_j)+1)
meta_size       = entries_size + Σ(len(path_j)+1)
meta_size_pad   = align_up(meta_size, 8)
data_off        = meta_off + meta_size_pad
data_offs[i]    = Σ_{j<i} size_j
data_size       = Σ size_j
```

注意：

- `metadata_seg_size` **不包含** 8 字节对齐填充；
- `data_seg_offset` 由 `meta_off + align8(meta_size)` 得到，所以是 8 字节对齐，
  **但不是页对齐**（当前镜像 `data_off = 0x1370`）；
- 文件数据之间**没有**逐文件对齐，`data_offs[i+1] = data_offs[i] + size_i`；
- 镜像通常**没有**尾部 4K 填充，`align_up(file_size, 4096)` 只发生在 init 侧
  的页状态登记，不改变文件内容。

---

## 3. Header（64 字节）

`src/include/initramfs/fs_format.h`：

```cpp
constexpr uint64_t INITRAMFS_MAGIC = 0x34a6346adb9e0fe2;
constexpr uint64_t version = 0;

struct file_entry {
    uint64_t file_size;
    uint64_t file_path_in_metadata_offset;
    uint64_t file_in_dataseg_offset;
};

struct initramfs_header {
    uint64_t magic;
    uint64_t version;
    uint64_t flags;
    uint64_t file_entry_count;
    uint64_t metadata_seg_offset;
    uint64_t metadata_seg_size;
    uint64_t data_seg_offset;
    uint64_t data_seg_size;
};
```

按 x86_64 小端、自然 8 字节对齐，逐字段：

| 文件偏移 | 字段 | 类型 | 当前值 / 语义 |
|---|---|---|---|
| `0x00` | `magic` | u64 | `0x34a6346adb9e0fe2`；唯一硬校验 |
| `0x08` | `version` | u64 | `0`；当前 lookup 不校验 |
| `0x10` | `flags` | u64 | `0`；当前无任何 flag 定义，保留 |
| `0x18` | `file_entry_count` | u64 | 文件条目数 |
| `0x20` | `metadata_seg_offset` | u64 | 相对镜像 base，当前恒 `64` |
| `0x28` | `metadata_seg_size` | u64 | 条目数组 + 路径字符串，**不含对齐填充** |
| `0x30` | `data_seg_offset` | u64 | 相对镜像 base，`64 + align8(meta_size)` |
| `0x38` | `data_seg_size` | u64 | 所有文件字节数之和 |

- `sizeof(initramfs_header) == 64`，`sizeof(file_entry) == 24`；
- 全部是 `uint64_t`，没有隐式 padding；
- 没有 checksum / 签名 / 压缩标志；
- 没有 `header_size` 字段，解析器直接按固定 64 字节读；
- `flags` 目前恒 0，严格解析器应对非 0 值报“未知 flag”，不要静默忽略。

### 3.1 魔数

```cpp
INITRAMFS_MAGIC = 0x34a6346adb9e0fe2
```

当前 `initramfs_lookup()` **只校验 magic**，不校验 `version`、`flags`、
各段范围、路径边界。写新解析器时不要照抄这个宽松度，见 §6。

---

## 4. 元数据段

元数据段起点：

```cpp
meta_base = base + header.metadata_seg_offset;
```

### 4.1 文件条目数组

`file_entry[count]` 紧贴 `meta_base`：

```cpp
struct file_entry {
    uint64_t file_size;                    // 文件字节数
    uint64_t file_path_in_metadata_offset; // 相对 meta_base 的路径偏移
    uint64_t file_in_dataseg_offset;       // 相对 data_base 的数据偏移
};
```

第 `i` 项的地址：

```
entry_i = meta_base + i * 24
```

### 4.2 路径字符串

路径字符串区紧跟在条目数组之后（builder 不插入额外间隙）：

```
path_abs_i = meta_base + entries[i].file_path_in_metadata_offset
```

- 路径是**镜像内绝对路径**，以 `/` 开头；
- 以 `'\0'` 结尾；
- 区分大小写；
- 不做 `.` / `..` 归一化；
- 不做尾部 `/` 归一化；
- 可以有嵌套路径（如 `/scripts/smoke.txt`），但**没有显式目录条目**，
  目录层级完全由路径字符串隐含；
- builder 在构建时拒绝：不以 `/` 开头、长度 `< 2`、含子串 `..`、完全重复的
  `dest_path`；但**不拒绝** `/a` 与 `/a/b` 这种“文件与目录同名”的组合，
  溶解时解析器必须自己处理冲突（见 §10.3）。

### 4.3 段大小

```
metadata_seg_size = count * 24 + Σ(path_len_i + 1)
```

路径区结束于：

```
meta_end = meta_base + metadata_seg_size
```

`meta_end` 到 `data_base` 之间是 0 填充（最多 7 字节）。

---

## 5. 数据段

数据段起点：

```cpp
data_base = base + header.data_seg_offset;
```

第 `i` 个文件的绝对地址与范围：

```
file_base_i = data_base + entries[i].file_in_dataseg_offset
范围 = [file_base_i, file_base_i + entries[i].file_size)
```

- 文件按配置顺序首尾相接；
- 无压缩、无加密、无稀疏表示；
- 允许 `file_size == 0`（此时 `file_base` 可以等于下一个文件起点）；
- `data_seg_size` 是各文件大小之和，数据段尾部通常正好结束。

当前 `initramfs_lookup()` 对“文件大小为 0”的条目会返回非 0 地址 +
`out_size = 0`，但多数调用方（ELF 加载、脚本加载）把 `size == 0` 当成
“未找到”。溶解成 tmpfs 时应把零长度文件正常建成空文件，不要沿用这个
调用方习惯。

---

## 6. 解析算法

### 6.1 安全解析步骤

1. 读满 64 字节 header；
2. 校验 `magic == INITRAMFS_MAGIC`；
3. 校验 `version == 0`（未知版本直接拒绝；当前只有 0）；
4. 校验 `flags == 0`（当前无 flag；严格解析器拒绝非 0）；
5. 校验 `metadata_seg_offset >= 64`，且 `metadata_seg_offset + metadata_seg_size`
   不越界、不溢出；
6. 校验 `count * 24 <= metadata_seg_size`，防止 `count` 巨大导致越界；
7. 校验 `data_seg_offset >= metadata_seg_offset + metadata_seg_size`，
   且 `data_seg_offset + data_seg_size` 不越界；
8. 逐条目：
   - 条目必须在 `[metadata_seg_offset, metadata_seg_offset + metadata_seg_size)` 内；
   - `path_abs = meta_off + path_off` 必须落在路径区内，
     且在 `meta_end` 之前能找到 `'\0'`；
   - `data_off + file_size` 不越界，且不超过 `data_seg_size`；
   - 路径非空、以 `/` 开头；
9. 必须处理乘法/加法溢出，不要直接 `count * 24` 后信任。

### 6.2 可执行 Python 解析器

```python
#!/usr/bin/env python3
import struct
import sys

MAGIC = 0x34A6346ADB9E0FE2
HDR = struct.Struct("<8Q")   # 64 B
ENT = struct.Struct("<3Q")   # 24 B


def parse(path):
    blob = open(path, "rb").read()
    if len(blob) < HDR.size:
        raise ValueError("image smaller than header")

    (magic, version, flags, count,
     meta_off, meta_size, data_off, data_size) = HDR.unpack_from(blob, 0)

    if magic != MAGIC:
        raise ValueError(f"bad magic 0x{magic:016x}")
    if version != 0:
        raise ValueError(f"unsupported version {version}")
    if flags != 0:
        raise ValueError(f"unknown flags 0x{flags:x}")

    meta_end = meta_off + meta_size
    data_end = data_off + data_size

    if meta_off < HDR.size or meta_end > len(blob):
        raise ValueError("metadata segment out of range")
    if data_off < meta_end or data_end > len(blob):
        raise ValueError("data segment out of range")
    if count * ENT.size > meta_size:
        raise ValueError("file_entry_count exceeds metadata segment")
    if meta_end > data_off:
        raise ValueError("metadata overlaps data")

    entries = []
    for i in range(count):
        e_off = meta_off + i * ENT.size
        size, path_off, data_offs = ENT.unpack_from(blob, e_off)

        path_abs = meta_off + path_off
        if path_abs < meta_off + count * ENT.size or path_abs >= meta_end:
            raise ValueError(f"entry {i}: path offset out of range")
        nul = blob.find(b"\0", path_abs, meta_end)
        if nul < 0:
            raise ValueError(f"entry {i}: unterminated path")
        name = blob[path_abs:nul].decode("utf-8")

        if not name.startswith("/"):
            raise ValueError(f"entry {i}: path not absolute: {name!r}")
        if data_offs + size > data_size:
            raise ValueError(f"entry {i}: data out of range")

        entries.append({
            "name": name,
            "size": size,
            "offset": data_offs,
            "start": data_off + data_offs,
            "data": blob[data_off + data_offs:data_off + data_offs + size],
        })

    return {
        "version": version,
        "flags": flags,
        "meta_off": meta_off,
        "meta_size": meta_size,
        "data_off": data_off,
        "data_size": data_size,
        "entries": entries,
    }


if __name__ == "__main__":
    img = parse(sys.argv[1])
    print(f"version={img['version']} flags={img['flags']} "
          f"entries={len(img['entries'])} "
          f"meta=({img['meta_off']}, {img['meta_size']}) "
          f"data=({img['data_off']}, {img['data_size']})")
    for e in img["entries"]:
        print(f"{e['size']:>10}  {e['offset']:>10}  {e['name']}")
```

### 6.3 当前内核 lookup 的实际匹配语义

`initramfs_lookup()`：

- 校验 `hdr != null`、`path != null`、`magic`；
- 线性遍历全部条目；
- 对每个条目路径做逐字节比较，包含结尾 `'\0'`；
- 精确匹配才返回 `data_base + file_in_dataseg_offset`；
- 未找到返回 `0`；
- 不排序、不二分、不建索引、不分配内存。

因此：

- 路径必须与构建时的 `dest_path` **完全一致**；
- `/tests/uhello` 与 `/tests//uhello`、`/tests/./uhello` 不相等；
- 重复路径由 builder 阻止，但解析器读取外部镜像时应自己检测重复。

---

## 7. 当前镜像实例

以下是一次构建产物 `out/human/initramfs.img`（2026-12-14）的实测值，
**只作格式样例，不是固定契约**：

| 字段 | 值 |
|---|---|
| `magic` | `0x34a6346adb9e0fe2` |
| `version` | `0` |
| `flags` | `0` |
| `file_entry_count` | `105` |
| `metadata_seg_offset` | `0x40`（64） |
| `metadata_seg_size` | `0x132d`（4909） |
| `data_seg_offset` | `0x1370`（4976） |
| `data_seg_size` | `0x17faf8b`（25,145,227） |
| 文件总大小 | 25,150,203 B |

前几条：

| # | `file_size` | 路径偏移 | 数据偏移 | 路径 |
|---:|---:|---:|---:|---|
| 0 | 18,764,528 | 2520 | 0 | `/kernel.elf` |
| 1 | 249,408 | 2532 | 18,764,528 | `/ksym_kernel.ksym` |
| 2 | 5,599,672 | 2550 | 19,013,936 | `/panic.elf` |
| 3 | 3,283 | 2561 | 24,613,608 | `/raw_hampper_reasearch.cfg` |
| 4 | 619 | 2588 | 24,616,891 | `/boot.cfg.blob` |
| 5 | 600 | 2603 | 24,617,510 | `/scripts/smoke.txt` |

可验证：

- `105 * 24 = 2520`，正好等于第 0 条路径偏移，说明路径区紧贴条目数组；
- `meta_off + meta_size = 64 + 4909 = 4973`；
- `data_off = 4976 = align8(4973)`，中间 3 字节为 0；
- `data_off + data_size = 25,150,203`，等于文件长度，无尾部填充。

> ⚠ 仓库根目录还有一个 `initramfs.img`（`.gitignore` 忽略），它是 2025-11-26
> 的旧内容：只有 7 个文件，包含 `/ksymbols.bin` 而不是 `/ksym_kernel.ksym`，
> 且脚本很少。**不要拿它当当前格式/内容样本**；解析研究请用
> `out/human/initramfs.img` 或现场重新构建。

---

## 8. 格式约束与坑位清单

1. **三套基准别混**：header 偏移相对 base，路径偏移相对 metadata base，
   数据偏移相对 data base。
2. **metadata_seg_size 不含对齐填充**；对齐填充在 `meta_end` 与 `data_base` 之间。
3. **data_seg_offset 只保证 8 字节对齐**，不保证页对齐。
4. **数据条目之间无对齐**；不能假设每个文件从 4K/8B 边界开始。
5. **无目录项**：所有目录由路径隐含，溶解时需要 `mkdir -p` 式建父目录。
6. **无权限/uid/gid/时间戳/链接类型**：溶解时只能合成默认值。
7. **无压缩/无加密/无 checksum**：损坏不会被格式层发现，只能靠上层校验。
8. **无 version 兼容机制**：`version = 0`，未知版本应拒绝而不是猜。
9. **无索引/无排序**：运行期查找是 O(n) 线性扫描。
10. **零长度文件合法**：数据偏移可等于下一个文件起点；但当前多数调用方把
    `size == 0` 当未找到。
11. **路径不做归一化**：构建时只查 `..` 和完全重复，不处理 `//`、`/./`、
    尾部 `/`；溶解器要自己定义严格策略。
12. **文件与目录同名可能**：builder 不阻止 `/a` 与 `/a/b` 同时存在；
    溶解时必须先检测冲突，不能一边 `create("/a")` 一边 `mkdir("/a")`。
13. **镜像没有页对齐**：init 侧只是把覆盖区间按 4K 扩起来标记
    `kernel_file_property`，不要据此认为数据段从页边界开始。

---

## 9. 地址空间语义（v4 必读）

`initramfs_lookup()` 内部是 `hdr + offset` 的指针算术，**返回值与传入的
`hdr` 处于同一地址空间**：

- 传窗口 VA（如 `PHYACC_VA(ramfs_pa)`）→ 返回窗口 VA；
- 传裸 PA（仅恒等蹦床仍有效的早期世界）→ 返回裸 PA。

调用方拿到返回值后**不得再套一次 `PHYACC_VA`**。当前代码里的标准写法：

```cpp
const auto* hdr = reinterpret_cast<const initramfs_header*>(
    static_cast<uintptr_t>(PHYACC_VA(file.base_ppn << 12)));
uint64_t size = 0;
uint64_t va = initramfs_lookup(hdr, path, &size);
// va 已经是 VA，不要再 PHYACC_VA(va)
```

`g_initramfs_pa` 是 init 世界暴露的**物理基址**，晚到的 init 业务入口用：

```cpp
const auto* hdr = (const initramfs_header*)PHYACC_VA(g_initramfs_pa);
```

内核侧则通过资产表拿 `movable_file_entry_t{ base_ppn, size }`，
再 `PHYACC_VA(base_ppn << 12)` 构造 header 指针。

---

## 10. 面向 0.2.1：溶解为 tmpfs 根的研究备忘

> 本节是可行性梳理，**不是已拍板设计**。决策以设计方为准。

### 10.1 当前事实

- 0.2.0 已有 VFS core + tmpfs + 全局 dcache + `vfs_view_t`；
- `vfs_mount_tmpfs(view, mountpoint, opts, out)` 必须显式给
  `max_pages` / `max_inodes`，0 不解释成无限；
- 当前 tmpfs 只支持根挂载，非根 mountpoint 返回 `-EOPNOTSUPP`；
- `kshell_view` 尚未接管 initramfs 内容（0.2.1 才做）；
- 当时 `uexec` 仍通过 `elf_image_load()` → `initramfs_lookup()` 取
  `/tests/*`（现由 `run` 经 VFS 装载）。

### 10.2 溶解的最小步骤

1. 从资产表取 `asset_names::initramfs` 的 `movable_file_entry_t`；
2. 用 `PHYACC_VA(base_ppn << 12)` 构造 `initramfs_header*`；
3. 创建 `kshell_view`，挂一个新 tmpfs 作 `/`；
   `max_pages` 至少覆盖镜像数据字节（按 4K 向上取整），
   `max_inodes` 至少覆盖文件数 + 隐含目录数 + 预留；
4. 遍历文件表：
   - 按 `/` 拆路径，逐级 `mkdir` 缺失目录；
   - 创建普通文件，写入 `[data_base + data_off, +size)` 的字节；
5. `kshell` 的普通命令改走 VFS 路径解析；
6. `run`（原 `uexec`）把调用者/kshell 的 `vfs_view_t*` 传给用户进程；
7. 运行期 `initramfs_lookup` 只保留 boot/init 消费方。

### 10.3 溶解时必须先回答的问题

| 问题 | 现状 | 需要定的事 |
|---|---|---|
| 文件与目录同名 | builder 允许 `/a` 与 `/a/b` 并存 | 拒绝镜像，还是定优先级 |
| 路径归一化 | builder 不处理 `//`、`/./`、尾部 `/` | 溶解器统一拒绝还是归一化 |
| 重复路径 | builder 阻止；外部镜像未必 | 解析时检测并报错 |
| 零长度文件 | 格式合法，部分消费者当缺失 | tmpfs 是否建空文件 |
| 权限/时间戳 | 格式没有 | 合成 `0644` / `0755`、固定时间还是当前时间 |
| 内存策略 | 镜像已整块常驻 | 拷贝进 tmpfs（约 25 MB 额外占用）还是零拷贝共享页 |
| 镜像释放 | init 标 `kernel_file_property` | 哪些 boot 资产还要用，何时允许释放 |
| 未知 version/flags | 当前 lookup 忽略 | 新解析器是否严格拒绝 |

### 10.4 消费方迁移盘点

| 消费方 | 0.2.1 处理方向 |
|---|---|
| init Phase 3a `/kernel.elf` | 保留 `initramfs_lookup`（boot 阶段） |
| init Phase 3b `/ksym_kernel.ksym` | 保留（boot 阶段） |
| init `/boot.cfg.blob`、rowhammer cfg | 保留（boot 阶段） |
| init Phase 4 `/panic.elf` | 保留（boot/panic 准备） |
| kshell `/scripts/*` | **迁到 VFS**（`kshell_view`） |
| `run` / `wait`（原 `uexec`）`/tests/*` | **迁到 VFS**（传 view） |
| r8169 `/firmware/rtl8168h-2.fw` | 需单独决策：暴露为根内文件走 VFS，还是继续走资产表 |
| initramfs 资产本身 | 保留，作为 tmpfs 根的来源和 boot 资产来源 |

> 0.2.1 判绿口径（草案 §11）：
> kshell 经 VFS 读 `/tests`、`/scripts`；用户进程与 kshell 同根；
> 运行期 `initramfs_lookup` 只剩 boot/init 消费者。
> 固件属于运行期消费者，必须在 0.2.1 前明确归属，避免“只剩 boot/init”
> 这句话与代码事实不符。

---

## 11. 检查与验证命令

### 11.1 直接看 header

```sh
xxd -g8 -l 64 out/human/initramfs.img
```

### 11.2 用本文解析器

把 §6.2 存成 `parse_initramfs.py`，然后：

```sh
python3 parse_initramfs.py out/human/initramfs.img | head -20
```

### 11.3 重新构建镜像

```sh
scripts/build_image.sh
```

产物固定发布到 `out/human/`（或 `--out-dir` 指定目录）。

### 11.4 校验文件内容

```sh
python3 - <<'PY'
import struct
b = open('out/human/initramfs.img','rb').read()
h = struct.unpack('<8Q', b[:64])
meta = h[4]
for i in range(h[3]):
    size, po, do = struct.unpack('<3Q', b[meta+i*24:meta+i*24+24])
    path = b[meta+po:b.index(b'\0', meta+po)].decode()
    if path == '/scripts/smoke.txt':
        data = b[h[6]+do:h[6]+do+size]
        print(path, size, data[:80])
PY
```

---

## 12. 相关文件索引

| 作用 | 路径 |
|---|---|
| 格式定义 | `src/include/initramfs/fs_format.h` |
| 查找实现 | `src/init/initramfs_lookup.cpp` |
| 查找接口/地址空间说明 | `src/include/init/initramfs_lookup.h` |
| 构建器 | `build_utils/initramfs_builder/builder.cpp` |
| 构建器 CLI | `build_utils/initramfs_builder/main.cpp` |
| 构建入口 | `scripts/build_image.sh` |
| 打包配置 | `configs/initramfs_config.json`、`var/initramfs_config.json` |
| 配置契约 | `Docs/initramfs/initramfs_mkconfig.md` |
| 旧散文规范 | `Docs/initramfs/initramfs_specification.md` |
| UEFI 装载 | `../edk2/PlayOSLoaderPkg/main.c` |
| init 锚定 | `src/init/init_init.cpp`（`initramfs_mark_used`） |
| tmpfs 入口 | `src/include/fs/tmpfs/tmpfs.h` |
| 0.2.1 切片定义 | `Docs/vfs/vfs_0_2_draft.md` §11 |
| tmpfs 结构契约 | `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md` |
