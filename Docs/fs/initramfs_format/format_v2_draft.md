# initramfs 格式 v2 设计草案

> 最终版 — 2026-12-14
>
> 命名说明：本文称「v2」是**第二代格式**；为避免与旧文档混淆，
> header 里的 `version` 字段按设计方拍板**递增为 `1`**。
> 即：文件布局 v2 ⇔ `header.version == 1`。
>
> 决策来源：2026-12-14 设计方拍板（version 递增到 1；uid/gid/mode 默认值；
> 仅叶子文件允许配置权限；全镜像校验算法沿用 boot_cfg 口径）。
> 本文是 draft；实现落地前可覆盖修改，落代码后按编译/测试/冷却升级。
>
> 旧格式（布局 v1 / `header.version == 0`）的解析说明见
> `initramfs_format.md`，升级后作为旧格式存档保留。

---

## 1. 拍板结论摘要

| 项目 | 决定 |
|---|---|
| 版本 | 保持旧 `INITRAMFS_MAGIC`，header `version` 从 0 递增为 **1**；解析器直接拒绝 v0 |
| 目录/文件表示 | 显式 inode 树：dir inode + regular file inode + 专用 dentry 表 |
| 树来源 | builder 在构建期把配置中的 `dest_path` 集合展开成目录树；**不**递归扫描源目录 |
| 目录元数据 | 固定 `uid=0`、`gid=0`、`mode=S_IFDIR \| 0755`；JSON 不支持目录配置 |
| 文件元数据 | 默认 `uid=0`、`gid=0`、`mode=S_IFREG \| 0644`；允许在 `files[]` 条目用 `permission` / `uid` / `gid` 覆盖 |
| 权限位 | 12 bit（`setuid/setgid/sticky + rwxrwxrwx`），不含类型位；类型位由 inode 类型决定 |
| checksum | 全镜像 FNV-1a 64，计算时 `checksum` 字段按 0 代入；另加显式 `image_size` |
| 校验时机 | init 找到加载的镜像后、任何解析之前；失败 fatal，不继续 |
| 不支持 | 空目录配置、符号链接、设备节点、xattr、hardlink、压缩、逐文件 checksum |

---

## 2. 设计目标与非目标

### 2.1 目标

1. 让 `initramfs.img` 溶解进 tmpfs 时，目录层级、目录元数据、文件元数据
   都是显式的，不需要从路径字符串猜。
2. 目录和普通文件具有独立的 inode；空目录在格式上可表示
   （但本轮 JSON 不提供目录配置，见 §10）。
3. 路径父级复用：dentry 只存单段名字，不再为每个文件重复完整路径。
4. 构建期就能拒绝路径冲突、文件/目录同名等非法树形。
5. 加载后能一次性验证整份镜像的字节完整性与总长度。
6. 布局固定、字段显式、可 `static_assert`，与 `boot_cfg_blob.h` 的
   自描述风格一致。

### 2.2 非目标

- 不做运行期可写文件系统；导入 tmpfs 后以 tmpfs 为准。
- 不做压缩、加密、稀疏文件、增量层。
- 不做 RavenFS 式 B+ 树 dentry 索引；只读一次性镜像用连续表即可。
- 不做通用 archive（tar/cpio）兼容。
- 不做逐文件对齐/4K 填充；只保证段级 8 字节对齐。
- 不做身份认证/防篡改签名；checksum 只解决损坏与截断。

---

## 3. 整体布局

所有整数小端；结构体自然对齐（无 `packed`）；所有偏移溢出检查为强制。

```
镜像 base + 0x00   ┌──────────────────────────────────────────┐
                   │ header（128 B，固定）                    │
base + 0x80        ├──────────────────────────────────────────┤
                   │ inode 表（inode_count × 48 B）           │
                   ├──────────────────────────────────────────┤
                   │ dentry 表（dentry_count × 16 B）         │
                   ├──────────────────────────────────────────┤
                   │ name 段（单段名字字符串连接，NUL 结尾）  │
                   ├──────────────────────────────────────────┤
                   │ 0 填充到 8 字节对齐                      │
                   ├──────────────────────────────────────────┤
                   │ data 段（文件内容首尾相接，无逐文件对齐）│
                   └──────────────────────────────────────────┘
```

### 3.1 偏移基准（四套，别混）

| 偏移字段 | 基准 |
|---|---|
| `*_table_off` / `name_seg_off` / `data_seg_off` | 镜像 base |
| `dentry_entry.name_off` | **name 段 base**（`base + name_seg_off`） |
| `inode_entry.data_off` | **data 段 base**（`base + data_seg_off`） |
| `inode_entry.child_first` / `dentry_entry.inode_index` | 对应表的**元素下标**，不是字节偏移 |

### 3.2 builder 的规范布局顺序与对齐

builder 必须按以下顺序产出（reader 校验范围与不重叠，不强制只能此顺序）：

```
header_off  = 0
inode_off   = sizeof(initramfs_header_v1) = 128
inode_size  = inode_count * sizeof(initramfs_inode_v1)          // 48 B/项
dentry_off  = align_up(inode_off + inode_size, 8)
dentry_size = dentry_count * sizeof(initramfs_dentry_v1)        // 16 B/项
name_off    = align_up(dentry_off + dentry_size, 8)
name_size   = Σ(name_len + 1)
data_off    = align_up(name_off + name_size, 8)
data_size   = Σ(file_size)
image_size  = data_off + data_size
```

- 段间填充字节必须为 `0x00`；
- 表项尺寸本身就是 8 的倍数，所以 `inode_off/dentry_off` 自然对齐；
- `data_off` 只保证 8 字节对齐，**不保证 4K 对齐**；
- 数据段内文件首尾相接，无逐文件对齐、无尾部填充；
- 每个段大小字段记录的是**有效数据字节数**，不含对齐填充。

---

## 4. Header（128 字节）

```cpp
struct initramfs_header_v1 {
    uint64_t magic;            // 0x00
    uint64_t version;          // 0x08  = 1
    uint64_t flags;            // 0x10  = 0（保留）
    uint64_t header_bytes;     // 0x18  = 128
    uint64_t image_size;       // 0x20  整个镜像字节数
    uint64_t checksum;         // 0x28  FNV-1a 64（字段自身按 0 代入）
    uint64_t inode_count;      // 0x30
    uint64_t inode_table_off;  // 0x38
    uint64_t inode_table_size; // 0x40
    uint64_t dentry_count;     // 0x48
    uint64_t dentry_table_off; // 0x50
    uint64_t dentry_table_size;// 0x58
    uint64_t name_seg_off;     // 0x60
    uint64_t name_seg_size;    // 0x68
    uint64_t data_seg_off;     // 0x70
    uint64_t data_seg_size;    // 0x78
};
static_assert(sizeof(initramfs_header_v1) == 128);
```

| 字段 | 值 / 约束 |
|---|---|
| `magic` | 沿用 `INITRAMFS_MAGIC = 0x34a6346adb9e0fe2` |
| `version` | 固定 `1`；非 1 直接拒绝 |
| `flags` | 固定 `0`；当前无 flag，非 0 视为未知格式拒绝 |
| `header_bytes` | 固定 `128`；非 128 拒绝 |
| `image_size` | 必须等于 UEFI/init 实际加载到的文件大小 |
| `checksum` | 见 §8；计算范围是整个 `[0, image_size)`，字段自身 8 字节按 0 代入 |
| `inode_count` | ≥ 1；`inode_table_size == inode_count * 48` |
| `dentry_count` | `dentry_table_size == dentry_count * 16` |
| 各段 | 必须落在 `[header_bytes, image_size]` 内、无溢出、互不重叠 |

---

## 5. inode 表（48 字节/项）

```cpp
struct initramfs_inode_v1 {
    uint32_t mode;        // 0x00  S_IFMT 类型位 | 低 12 位权限
    uint32_t uid;         // 0x04
    uint32_t gid;         // 0x08
    uint32_t reserved;    // 0x0C  = 0
    uint64_t size;        // 0x10  普通文件字节数；目录为 0
    uint64_t data_off;    // 0x18  相对 data 段；目录为 0
    uint64_t child_first; // 0x20  目录：dentry 表起始下标；文件为 0
    uint64_t child_count; // 0x28  目录：子 dentry 数；文件为 0
};
static_assert(sizeof(initramfs_inode_v1) == 48);
```

### 5.1 mode 编码

沿用 Linux `st_mode` 口径：

| 常量 | 八进制 | 含义 |
|---|---|---|
| `S_IFMT` | `0170000` | 类型掩码 |
| `S_IFDIR` | `0040000` | 目录 |
| `S_IFREG` | `0100000` | 普通文件 |
| 权限掩码 | `0007777` | 低 12 位：setuid/setgid/sticky + rwxrwxrwx |

- 目录：`mode = S_IFDIR | 0755`（即 `0040755`）；
- 普通文件：`mode = S_IFREG | permission`，默认 `permission = 0644`
  （即 `0100644`）；
- 类型位只能取 `S_IFDIR` / `S_IFREG`；
  `mode & ~(S_IFMT | 07777)` 必须为 0；
- `permission` 只能覆盖低 12 位，不能带类型位。

### 5.2 约束

- inode 下标 0 是根目录，必须是 `S_IFDIR`；
- 目录：`size == 0`、`data_off == 0`；`child_first + child_count` 必须在
  dentry 表范围内；
- 普通文件：`child_first == 0`、`child_count == 0`；
  `data_off + size` 必须在 `data_seg_size` 内（允许 `size == 0`）；
- `reserved` 必须为 0；
- 不允许不在上述两种类型内的 inode。

---

## 6. dentry 表（16 字节/项）

```cpp
struct initramfs_dentry_v1 {
    uint64_t name_off;    // 0x00 相对 name 段 base
    uint64_t inode_index; // 0x08 inode 表下标
};
static_assert(sizeof(initramfs_dentry_v1) == 16);
```

- 目录的子 dentry 在表内**连续**，从该目录 inode 的 `child_first` 开始，
  共 `child_count` 项；
- dentry 表项按目录归属分组；不同目录的区间互不重叠且覆盖整张表
  （总子项数 == `dentry_count`）；
- 同一父目录下名字不允许重复（按字节比较）；
- v1 不支持 hardlink：除根 inode 外，每个 inode **恰好被一个 dentry 引用**。

---

## 7. name 段

- 所有 dentry 名字首尾相接存在 name 段；
- 每项是 NUL 结尾的**单段名字**，不含 `/`；
- `name_off` 相对 name 段 base；
- 名字非空、非 `.`、非 `..`，长度 ≤ 255 字节（与
  `TMPFS_MAX_NAME_LEN` 对齐）；
- 字符按不透明字节/UTF-8 处理，当前配置均为 ASCII；
- builder 按目录创建顺序写出名字；允许复用同一组件文本，
  但不强制名字去重（主要节省来自不再重复完整父路径）。

---

## 8. checksum 规范

与 `boot_cfg_blob` 保持同族算法：

```
算法：      FNV-1a 64
offset_basis = 0xCBF29CE484222325
prime        = 0x00000100000001B3
```

计算步骤：

1. 取镜像字节区间 `[0, image_size)`；
2. 把 header 中 `checksum` 字段所在 8 字节视为 `0x00`（不修改原缓冲，
   逻辑代入）；
3. 对每个字节：
   ```
   h ^= byte;
   h *= prime;   // mod 2^64
   ```
4. 结果写入 header 的 `checksum` 字段（小端 u64）。

约束：

- 校验顺序：先做 header 基本合法性（magic/version/flags/header_bytes/
  `image_size == 实际加载大小`），再做 checksum；
- checksum 失败按“整份镜像不可信”处理，**fatal halt**，不进入结构解析；
- checksum 仅防存储/加载损坏与截断，不防恶意篡改；防篡改属于安全启动/
  签名层，不在本格式范围；
- 结构合法性校验（§11）独立于 checksum，checksum 通过后仍必须全量校验。

---

## 9. 目录树结构与构建算法

### 9.1 树不变量

- inode 0 = 根目录 `/`；
- 除根外每个 inode 恰好有一条父 dentry；无环、无孤儿、全部可从根到达；
- 目录的 child 区间构成树；
- 文件/目录不能同名冲突（同一父目录下同名只能出现一次）；
- 任一文件路径的所有前缀都必须是目录 inode，不能是普通文件。

### 9.2 builder 构建步骤

1. 按配置 `files[]` 顺序读取源文件，同时校验配置；
2. 建根目录 inode（index 0，`uid=gid=0`，`mode=S_IFDIR|0755`）；
3. 对每个 `dest_path`：
   - 按 `/` 切分各段；拒绝空段（`//`、尾部 `/`）、`.`、`..`、
     单段长度 > 255；
   - 从根逐段走目录树：缺失则创建新目录 inode
     （`uid=gid=0`，`mode=S_IFDIR|0755`）；遇到普通文件占位则报错；
   - 最后一段创建普通文件 inode：`uid/gid/permission` 取条目覆盖值或默认；
   - 若最后一段已存在（文件或目录）→ 报错重复/冲突；
4. dentry 与名字按首次创建顺序追加；
5. 计算各段偏移与大小，写出文件，再把 checksum 填入 header。

### 9.3 路径规范化拒绝项

v2 builder 不接受以下 `dest_path`：

- 不以 `/` 开头；
- 长度为 1（`/` 本身不是文件）；
- 任意位置出现 `..` 或 `.` 段；
- 出现空段（`/a//b`、`/a/`）；
- 同一路径重复；
- 一条路径是另一条的前缀且类型冲突（`/a` 文件 与 `/a/b` 路径）。

（相比旧版只查 `..` 和完全重复，这些必须卡在构建期，
否则无法无歧义地建树。）

---

## 10. 构建配置（JSON）扩展

### 10.1 条目允许键

顶层仍只允许 `files`。每个 `files[]` 条目：

| 键 | 必填 | 类型 | 说明 |
|---|---|---|---|
| `dest_path` | 是 | string | 镜像内绝对路径，规则见 §9.3 |
| `src` | 是 | string | 源文件；`${PROJECT_ROOT}` 展开规则沿用旧契约 |
| `permission` | 否 | string | 八进制 3–4 位（如 `"0755"`、`"4755"`），值 ≤ `07777`；仅低 12 位权限 |
| `uid` | 否 | uint32 | 0..0xFFFFFFFF；默认 0 |
| `gid` | 否 | uint32 | 0..0xFFFFFFFF；默认 0 |

规则：

- 未知键仍然直接报错；
- `permission` 省略 → 普通文件默认 `0644`；
- `permission` 不允许包含类型位（例如不能写 `"0100755"` 来冒充类型）；
- `uid`/`gid` 省略 → 0；非无符号整数、负数、越界报错；
- **目录不可配置**：JSON 没有目录条目；所有中间目录由 builder 自动合成，
  固定 `uid=0`、`gid=0`、`mode=S_IFDIR|0755`；
- 空目录本轮不支持（没有目录配置入口），这是已知边界；
- builder 的输出不依赖宿主源文件的 uid/gid/mode，保证可重复构建。

示例：

```json
{
  "files": [
    {
      "dest_path": "/kernel.elf",
      "src": "${PROJECT_ROOT}/build-gcc/kernel.elf"
    },
    {
      "dest_path": "/tests/uhello",
      "src": "${PROJECT_ROOT}/userland/0.0/build/uhello",
      "permission": "0755"
    },
    {
      "dest_path": "/scripts/smoke.txt",
      "src": "${PROJECT_ROOT}/scripts/kshell/smoke.txt",
      "permission": "0644",
      "uid": 0,
      "gid": 0
    }
  ]
}
```

> `/tests/*` 当前需要可执行位，因此配置里显式写 `"permission": "0755"`；
> 是否由构建脚本统一生成这些覆盖项属于实现细节，不改变 JSON 键契约。

---

## 11. Reader 校验顺序与不变量

解析器（init Phase 2.5 / 溶解入口）必须按下列顺序，任何一步失败即 fatal：

1. **文件长度**：加载字节数 ≥ 128；
2. **header 基本合法性**：
   - `magic == INITRAMFS_MAGIC`
   - `version == 1`
   - `flags == 0`
   - `header_bytes == 128`
   - `image_size == 加载到的文件长度`
3. **全镜像 checksum**：按 §8 计算并比对 `checksum`；
4. **段范围**：
   - `inode_table_size == inode_count * 48`
   - `dentry_table_size == dentry_count * 16`
   - 各段 `[off, off+size)` 在 `[128, image_size]` 内且不重叠、无溢出；
   - builder 规范布局下段间填充为 0（reader 可检查或至少跳过）；
5. **inode 表**：
   - `inode_count >= 1`；
   - 根 inode 0 类型为目录；
   - 每个 inode：类型只允许 DIR/REG，`reserved == 0`，
     mode 高位无未定义位；
   - 文件数据范围合法；目录 child 范围合法、`size/data_off == 0`；
   - 文件 `child_first/child_count == 0`；
6. **dentry 表与名字**：
   - `inode_index < inode_count`；
   - `name_off` 在 name 段内，能找到 NUL 结尾，名字规则见 §7；
   - 每个目录的 child 区间不重叠、覆盖整张 dentry 表；
   - 同父目录下名字不重复；
7. **树完整性**：
   - 从根遍历能到达全部 inode；
   - 除根外每个 inode 入度恰为 1（无环、无孤儿、无 hardlink）；
   - 任一文件路径的前缀在树中都是目录；
8. 全部通过后才允许暴露给消费方/导入 tmpfs。

---

## 12. 对 0.2.1 溶解的影响

v2 导入 tmpfs 不再需要解析路径字符串、不再猜目录、不再做路径冲突处理：

1. 取根 inode 0，在 `kshell_view` 的 `/` 上挂新 tmpfs；
2. 按目录 inode 的 `child_first/child_count` 递归/遍历 dentry；
3. 每个 dir inode 直接带 `mode/uid/gid` 建目录；
4. 每个 file inode 直接带 `mode/uid/gid` 建文件，按
   `data_off/size` 拷贝数据；
5. 校验与建树在导入前全部完成；失败不留下半棵 tmpfs 树。

---

## 13. 兼容与迁移

- **旧格式 `version == 0` 不再支持**：解析器看到 `version != 1` 直接拒绝；
- 仓库根旧 `initramfs.img` / 旧 `out` 产物不兼容，必须用新 builder 重建；
- `build_image.sh` 固定走新 builder，无运行时双格式分支；
- 需要同步修改：
  - `src/include/initramfs/fs_format.h`（新结构 + `static_assert`）
  - `build_utils/initramfs_builder/{builder.cpp,builder.hpp}`（建树、配置键）
  - `src/init/initramfs_lookup.cpp` / `src/init/init_init.cpp`（校验与查表）
  - 所有消费 `initramfs_header` / `file_entry` 的代码
  - `Docs/initramfs/initramfs_mkconfig.md`（JSON 新键契约）
- 旧解析文档 `initramfs_format.md` 保留为 v0 历史说明，不描述新格式。
