# initramfs 镜像格式 v2 设计草案

> 最终版 — 2026-12-14
>
> 命名说明：本文称「v2」是**第二代镜像格式**；header 里的 `version` 字段
> 按设计方拍板**递增为 `1`**，即「镜像格式 v2 ⇔ `header.version == 1`」。
>
> 本文**只定义镜像字节布局与读取契约**。
> 构建工具的 JSON 配置文件契约独立成文，见
> `builder_config_v2_draft.md`。
>
> 旧格式（布局 v1 / `header.version == 0`）的解析说明见
> `initramfs_format.md`，升级后作为旧格式存档保留。

---

## 1. 格式决策摘要

| 项目 | 决定 |
|---|---|
| 版本 | 保持旧 `INITRAMFS_MAGIC`，header `version` 从 0 递增为 **1**；解析器直接拒绝 v0 |
| 目录/文件表示 | 显式 inode 树：dir inode + regular file inode + 专用 dentry 表 |
| 元数据 | 每个 inode 自带 `mode`（类型位 + 12 bit 权限）、`uid`、`gid` |
| 权限位 | 12 bit（`setuid/setgid/sticky + rwxrwxrwx`），不含类型位；类型位由 inode 类型决定 |
| checksum | 全镜像 FNV-1a 64，计算时 `checksum` 字段按 0 代入；另加显式 `image_size` |
| 校验时机 | init 找到加载的镜像后、任何解析之前；失败 fatal，不继续 |
| 不支持 | 压缩、加密、稀疏文件、符号链接、设备节点、xattr、hardlink、逐文件 checksum |

> 默认的 `uid/gid/mode`、JSON 可覆盖范围、目录自动合成规则属于构建工具
> 配置契约，不在本文展开。

---

## 2. 设计目标与非目标

### 2.1 目标

1. 让 `initramfs.img` 溶解进 tmpfs 时，目录层级、目录元数据、文件元数据
   都是显式的，不需要从路径字符串猜。
2. 目录和普通文件具有独立的 inode；格式上可表示空目录。
3. 路径父级复用：dentry 只存单段名字，不再为每个文件重复完整路径。
4. 布局固定、字段显式、可 `static_assert`，与 `boot_cfg_blob.h` 的
   自描述风格一致。
5. 加载后能一次性验证整份镜像的字节完整性与总长度。
6. 解析器能通过结构不变量证明镜像是一棵从根可达的合法目录树。

### 2.2 非目标

- 不做运行期可写文件系统；导入 tmpfs 后以 tmpfs 为准。
- 不做压缩、加密、稀疏文件、增量层。
- 不做 RavenFS 式 B+ 树 dentry 索引；只读一次性镜像用连续表即可。
- 不做通用 archive（tar/cpio）兼容。
- 不做逐文件对齐/4K 填充；只保证段级 8 字节对齐。
- 不做身份认证/防篡改签名；checksum 只解决损坏与截断。
- 不规定构建工具如何读取源文件/配置；那是构建配置契约的事。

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
                   │ data 段（普通文件内容首尾相接）          │
                   └──────────────────────────────────────────┘
```

### 3.1 统一偏移坐标系

**镜像内所有 `_off` 字段一律是相对镜像 base 的字节偏移。**

| 字段类别 | 含义 |
|---|---|
| header 的 `*_table_off` / `name_seg_off` / `data_seg_off` | 相对镜像 base |
| `dentry_entry.name_off` | 相对镜像 base（不是相对 name 段） |
| `inode_entry.data_off` | 相对镜像 base（不是相对 data 段） |
| `inode_entry.child_first` / `dentry_entry.inode_index` | 对应表的**元素下标**，不是字节偏移 |

读取端访问名字/数据时统一写成：

```cpp
const char*    name = (const char*)(img + dentry.name_off);
const uint8_t* data = img + inode.data_off;
```

不再保留「name 段 base」「data 段 base」作为第二套偏移基准；段起点
`name_seg_off` / `data_seg_off` 只用于**范围校验**。

### 3.2 规范布局顺序与对齐

写入端按以下顺序产出：

```
header_off      = 0
inode_table_off = sizeof(initramfs_header_v1) = 128
inode_table_size= inode_count * sizeof(initramfs_inode_v1)      // 48 B/项
dentry_table_off= align_up(inode_table_off + inode_table_size, 8)
dentry_table_size= dentry_count * sizeof(initramfs_dentry_v1)   // 16 B/项
name_seg_off    = align_up(dentry_table_off + dentry_table_size, 8)
name_seg_size   = Σ(name_len + 1)
data_seg_off    = align_up(name_seg_off + name_seg_size, 8)
data_seg_size   = Σ(file_size)
image_size      = data_seg_off + data_seg_size
```

写入 inode / dentry 时，条目内的绝对偏移按段起点加相对位置得到：

```
inode.data_off       = data_seg_off + 文件在数据段内的相对偏移
dentry.name_off      = name_seg_off + 名字在 name 段内的相对偏移
```

- 段间填充字节必须为 `0x00`；
- 表项尺寸本身就是 8 的倍数，所以 `inode_table_off/dentry_table_off`
  自然对齐；
- `data_seg_off` 只保证 8 字节对齐，**不保证 4K 对齐**；
- 数据段内文件首尾相接，无逐文件对齐、无尾部填充；
- 每个段大小字段记录的是**有效数据字节数**，不含对齐填充；
- 读取端校验各段范围与不重叠；不要求只能此顺序（规范写入顺序用于
  可重复构建）。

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
    uint64_t data_off;    // 0x18  相对镜像 base 的数据起始偏移；目录为 0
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

- 类型位只能取 `S_IFDIR` / `S_IFREG`；
- `mode & ~(S_IFMT | 07777)` 必须为 0；
- 低 12 位是权限位，可包含 setuid/setgid/sticky；
- 目录 `mode` 必须带 `S_IFDIR`，普通文件必须带 `S_IFREG`；
- 具体默认值与可配置范围由构建配置契约定（见 `builder_config_v2_draft.md`），
  镜像格式本身只规定编码与合法取值。

### 5.2 约束

- inode 下标 0 是根目录，必须是 `S_IFDIR`；
- 目录：`size == 0`、`data_off == 0`；`child_first + child_count` 必须在
  dentry 表范围内；
- 普通文件：`child_first == 0`、`child_count == 0`；
  `[data_off, data_off + size)` 必须完全落在
  `[data_seg_off, data_seg_off + data_seg_size]` 内（允许 `size == 0`，
  此时 `data_off` 可等于 `data_seg_off + data_seg_size`）；
- `reserved` 必须为 0；
- 不允许不在上述两种类型内的 inode。

---

## 6. dentry 表（16 字节/项）

```cpp
struct initramfs_dentry_v1 {
    uint64_t name_off;    // 0x00 相对镜像 base 的名字起始偏移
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
- `name_off` 是相对镜像 base 的字节偏移，必须落在
  `[name_seg_off, name_seg_off + name_seg_size)` 内，且 NUL 结尾也在该段内；
- 名字非空、非 `.`、非 `..`，长度 ≤ 255 字节（与
  `TMPFS_MAX_NAME_LEN` 对齐）；
- 字符按不透明字节/UTF-8 处理，当前配置均为 ASCII；
- 允许复用同一组件文本，但不强制名字去重（主要节省来自不再重复完整父路径）；
- name 段内未被任何 dentry 引用的字节是合法还是错误由读取端校验策略决定；
  推荐要求所有名字都从合法 `name_off` 开始且以 NUL 结尾，不要求名字区紧凑
  无空洞（便于写入端简单拼接）。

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
2. 把 header 偏移 `0x28` 处 `checksum` 字段的 8 字节视为 `0x00`
   （不修改原缓冲，逻辑代入）；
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
- 结构合法性校验（§10）独立于 checksum，checksum 通过后仍必须全量校验。

---

## 9. 目录树语义与不变量

镜像表达的是一棵**只读目录树**：

- inode 0 = 根目录 `/`；
- 除根外每个 inode 恰好有一条父 dentry；无环、无孤儿、全部可从根到达；
- 目录的 child 区间构成树；
- 文件/目录不能同名冲突（同一父目录下同名只能出现一次）；
- 任一文件路径的所有前缀都必须是目录 inode，不能是普通文件；
- 普通文件内容只读，`size == 0` 表示空文件；
- 目录可以有 `child_count == 0`（空目录），格式合法；
- 不存在符号链接、设备、FIFO、socket 等其它 inode 类型；
- 不存在 hardlink（每个非根 inode 只有一个父 dentry）。

构建工具如何从配置/源文件生成这棵树属于构建配置契约；
只要满足本节不变量，读取端就应按同一语义解释。

---

## 10. Reader 校验顺序与不变量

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
   - 规范写入布局下段间填充为 0（reader 可检查或至少跳过）；
5. **inode 表**：
   - `inode_count >= 1`；
   - 根 inode 0 类型为目录；
   - 每个 inode：类型只允许 DIR/REG，`reserved == 0`，
     mode 高位无未定义位；
   - 文件：`data_off >= data_seg_off`，且
     `[data_off, data_off + size)` 不越出
     `[data_seg_off, data_seg_off + data_seg_size]`（空文件允许
     `data_off == data_seg_off + data_seg_size`）；
   - 目录 child 范围合法、`size/data_off == 0`；
   - 文件 `child_first/child_count == 0`；
6. **dentry 表与名字**：
   - `inode_index < inode_count`；
   - `name_off >= name_seg_off`，且
     `name_off < name_seg_off + name_seg_size`；
     NUL 结尾必须出现在 `[name_off, name_seg_off + name_seg_size)` 内，
     名字规则见 §7；
   - 每个目录的 child 区间不重叠、覆盖整张 dentry 表；
   - 同父目录下名字不重复；
7. **树完整性**：
   - 从根遍历能到达全部 inode；
   - 除根外每个 inode 入度恰为 1（无环、无孤儿、无 hardlink）；
   - 任一文件路径的前缀在树中都是目录；
8. 全部通过后才允许暴露给消费方/导入 tmpfs。

---

## 11. 对 0.2.1 溶解的影响

v2 导入 tmpfs 不再需要解析路径字符串、不再猜目录、不再做路径冲突处理：

1. 取根 inode 0，在 `kshell_view` 的 `/` 上挂新 tmpfs；
2. 按目录 inode 的 `child_first/child_count` 遍历 dentry；
3. 每个 dir inode 直接带 `mode/uid/gid` 建目录；
4. 每个 file inode 直接带 `mode/uid/gid` 建文件，按
   `data_off/size` 拷贝数据；
5. 校验与建树在导入前全部完成；失败不留下半棵 tmpfs 树。

---

## 12. 兼容与迁移

- **旧格式 `version == 0` 不再支持**：解析器（`src/init/initramfs_lookup.cpp`）只接受
  `version == 1`，v0 结构校验/查表分支已随 VFS 0.2.1 B6 删除；
  `src/include/initramfs/fs_format.h` 已从仓库移除，`INITRAMFS_MAGIC` 并入
  `src/include/initramfs/fs_format_v2.h`；
- 仓库根旧 `initramfs.img` / 旧 `out` 产物不兼容，必须用新 builder 重建；
- 生产端：`host_tools/initramfs_builder/`（独立宿主工具，`scripts/build_image.sh`
  经 host_tools/CMakeLists.txt 由根 CMake 在 build/kernel/ 下构建并调用）；旧 `host_tools/initramfs_builder` 已随 B6 删除，
  不再从根 `CMakeLists.txt` 构建；
- 实际落地文件（B6 收口事实）：
  - 格式头：`src/include/initramfs/fs_format_v2.h`（本契约的字节布局 + `static_assert`）
  - 解析器：`src/init/initramfs_lookup.cpp` / `src/include/init/initramfs_lookup.h`
  - 生产端：`host_tools/initramfs_builder/`，配置契约见
    `Docs/fs/initramfs_format/builder_config_v2_draft.md`
  - 旧配置说明 `Docs/initramfs/initramfs_mkconfig.md` 已标为 v0 历史存档；
- 旧解析文档 `Docs/fs/initramfs_format/initramfs_format.md` 顶部已标为 **v0 历史存档**，
  正文保留考古但不描述新格式。
