# initramfs builder 配置文件契约 v2 设计草案

> 最终版 — 2026-12-19
>
> 本文**只定义 `initramfs-builder` 的 JSON 配置文件契约与由配置决定的
> 构建行为**。
> 产物镜像的字节布局、header/inode/dentry 结构、checksum 与读取端校验
> 契约独立成文，见 `format_v2_draft.md`。
>
> 命名：本文的 v2 配置文件产出「镜像格式 v2」（`header.version == 1`）。
>
> 决策来源：2026-12-14 设计方拍板（version 递增到 1；uid/gid 默认 0；
> 普通文件默认 0644；仅叶子文件允许 `permission/uid/gid` 覆盖；
> `permission` 为八进制字符串；JSON 不支持目录配置）。
> 2026-12-19 设计方拍板（新增顶层 `dirs` 数组做目录 P2P 灌入；
> `dirs` 条目与 `files` 条目同语法；目录树元数据忠实应用 `permission/uid/gid`；
> 不做 exclude；允许 `dest_path: "/"` 整根灌入；符号链接报错；
> 空源目录报错，空子目录静默跳过）。

---

## 1. 与旧契约的关系

- 顶层结构沿用 `files` 数组，并新增顶层 `dirs` 数组：
  - `files[]` = 文件 P2P：一个源文件 → 一个镜像文件；
  - `dirs[]` = 目录 P2P：一个宿主源目录的全部内容 → 一个镜像目标目录；
- `files[]` 条目字段与校验规则保持兼容；`dirs[]` 条目使用完全相同的字段；
- 仅写 `files` 的旧配置行为逐字节不变；
- 未知键仍然直接报错（防止拼错后静默忽略）；
- 命令行契约不变：
  ```
  initramfs-builder --config <abs config.json> \
                    --root   <abs PROJECT_ROOT> \
                    --out    <abs output image>
  ```
  `--config` / `--root` / `--out` 三必填且必须绝对路径；没有位置参数、
  没有缺省值；除 `-h/--help` 外不接受其它选项；
- 旧配置若完全不写 `dirs`，仍合法：所有普通文件默认 `0644`，
  所有自动生成的目录固定 `0755`；
- 旧文档 `Docs/initramfs/initramfs_mkconfig.md` 在代码落地时按本文同步。

---

## 2. JSON 顶层结构

```json
{
  "files": [
    { "dest_path": "/...", "src": "..." }
  ],
  "dirs": [
    { "dest_path": "/...", "src": "..." }
  ]
}
```

规则：

- 根必须是对象；
- 顶层只允许键 `files`、`dirs`，未知键报错；
- `files` 与 `dirs` 至少出现一个；出现时必须为数组；
- 缺失的数组按空数组处理；空数组合法（例如 `{"files": []}` 产出只有根目录的空镜像）；
- 每个数组元素必须是对象。

---

## 3. 条目字段（`files[]` 与 `dirs[]` 通用）

每个条目允许且仅允许以下键：

| 键 | 必填 | 类型 | 默认 | 说明 |
|---|---|---|---|---|
| `dest_path` | 是 | string | — | 镜像内绝对路径，必须符合 §4 |
| `src` | 是 | string | — | 宿主机源路径；唯一支持 `${PROJECT_ROOT}` 变量 |
| `permission` | 否 | string | `"0644"` | 八进制字符串，3–4 位，值 ≤ `07777`；写入 inode 低 12 位权限 |
| `uid` | 否 | JSON 无符号整数 | `0` | 0..0xFFFFFFFF |
| `gid` | 否 | JSON 无符号整数 | `0` | 0..0xFFFFFFFF |

### 3.1 `dest_path`

- 必须是字符串，以 `/` 开头；
- `files[]`：长度至少 2（`/` 本身不能作为文件）；
- `dirs[]`：允许 `dest_path == "/"`，表示灌入镜像根；其余同 `files[]`；
- 按 `/` 切分后每段非空（拒绝 `//`、尾部 `/`）；
- 每段不得为 `.` 或 `..`；
- 每段长度 ≤ 255 字节；
- 不能是已存在路径的重复（`dirs` 合并规则见 §4.4）；
- 不能与树中已有节点类型冲突（例如 `/a` 是文件时不能同时出现 `/a/b`，
  也不能重复创建同名文件）；
- 不能包含 NUL 等非法路径字节（按 UTF-8/ASCII 字节写入 name 段）。

### 3.2 `src`

- 先展开 `${PROJECT_ROOT}` 为 `--root` 传入的绝对路径；
- 只支持 `${PROJECT_ROOT}` 这一个变量；展开后仍残留 `${...}` 一律报错；
- 展开后必须是绝对路径；
- `files[]`：`src` 必须是普通文件，读取失败报错；
- `dirs[]`：`src` 必须是目录，且自身不得是符号链接；目录读取失败报错；
- builder 不读取宿主源文件的 uid/gid/mode 作为镜像元数据来源。

### 3.3 `permission`

- 类型必须是 JSON 字符串；
- 内容为 3–4 位八进制数字 `[0-7]+`（允许 `"755"`、`"0755"`、`"4755"`，
  统一按八进制解析）；
- 数值范围 `0..07777`（低 12 位：setuid/setgid/sticky + rwxrwxrwx）；
- 不允许带文件类型位（例如 `"0100755"` 是非法长度/非法值）；
- 省略时默认 `0644`；
- 写入镜像时与类型位组合：
  - `files[]` 条目：`S_IFREG | permission`；
  - `dirs[]` 条目：该条目导入树的普通文件用 `S_IFREG | permission`，
    目录用 `S_IFDIR | permission`（忠实覆盖，不做 0755 修正；因此目录若
    需要进入必须显式给 x 位）。

### 3.4 `uid` / `gid`

- 类型必须是 JSON 整数，且非负；
- 范围 `0..0xFFFFFFFF`（超出 uint32 报错）；
- 省略时为 `0`；
- `files[]` 条目：仅作用于该条目对应的叶子普通文件；
- `dirs[]` 条目：作用于该条目导入树创建的所有普通文件和目录。

### 3.5 禁止的键

- 没有任何目录排除/过滤语法（无 `exclude` / glob / ignore）；
- `files[]` 不能配置目录，`dirs[]` 不能配置单文件；
- 未知键、拼错的键（如 `permision`、`mode`）一律报错。

---

## 4. 元数据默认值与建树规则

### 4.1 默认元数据

| 来源 | uid | gid | mode |
|---|---|---|---|
| 根目录 `/`（固定） | `0` | `0` | `S_IFDIR \| 0755`（`0040755`） |
| `files[]` 自动合成目录 | `0` | `0` | `S_IFDIR \| 0755`（`0040755`） |
| `files[]` 普通文件（未指定 permission） | `0` | `0` | `S_IFREG \| 0644`（`0100644`） |
| `files[]` 普通文件（指定 permission） | 条目 `uid` 或 0 | 条目 `gid` 或 0 | `S_IFREG \| permission` |
| `dirs[]` 导入的普通文件 | 条目 `uid` 或 0 | 条目 `gid` 或 0 | `S_IFREG \| permission` |
| `dirs[]` 导入的目录 | 条目 `uid` 或 0 | 条目 `gid` 或 0 | `S_IFDIR \| permission` |

### 4.2 `files[]` 目录合成

- 根目录 `/` 固定创建为 inode 0，元数据固定 `0:0`、`0755`；
- 遍历每个 `dest_path` 的所有前缀段；不存在的段自动创建目录 inode，
  元数据固定 `0:0`、`0755`；
- 同名目录在不同文件中复用同一个 inode，不重复创建。

### 4.3 `dirs[]` 目录灌入

- `src` 目录**下面的内容**递归映射到 `dest_path` 下；不把源目录自身的
  basename 带进镜像（`dest_path` 就是目标目录路径）；
- `dest_path: "/"` 合法，表示灌入镜像根；根目录元数据仍固定 `0:0/0755`，
  若条目的元数据与根不一致则报元数据冲突；
- 源树中只接受普通文件与目录：
  - 符号链接（无论指向文件还是目录）直接报错；
  - FIFO / socket / 设备节点等非普通文件直接报错；
- 源目录本身为空（没有目录项）报错；
- 源树中的空子目录（包括“仅含空子目录”的子树）静默跳过，不创建对应镜像
  目录；镜像中不产生空目录；若跳过之后整个条目没有任何可导入节点，报错；
- 目标目录可以不存在（创建）或已存在（合并）；已存在的目录要求元数据
  完全一致，否则报目录元数据冲突；
- 多个 `dirs[]` 条目可以落到同一 `dest_path` 下合并；任何文件/文件、
  文件/目录冲突报错，不覆盖。

### 4.4 构建确定性与顺序

- builder 先按 `files[]` 数组顺序处理文件条目，再按 `dirs[]` 数组顺序处理
  目录条目；只写 `files` 的旧配置 inode 顺序与旧版完全一致；
- `dirs[]` 每个源目录内部：每层目录项按名字的原始字节序升序排序；
  深度优先先序展开（先创建目录 inode，再递归其中内容；普通文件按序遍历）；
  不依赖宿主 `readdir`、locale 或文件系统枚举顺序；
- 目录的 dentry 按创建顺序追加；name 段按 dentry 顺序写单段名字 + NUL；
- 同一份配置 + 同一份源文件内容 → 同一份字节镜像（不依赖宿主
  uid/gid/mode、时间戳或 umask）。

---

## 5. 构建流程（配置视角）

1. 解析 JSON 严格校验顶层与每个条目（`files` + `dirs`）；
2. 展开 `src` 变量并检查绝对路径；
3. 建根目录 inode；
4. 按 `files[]` 顺序逐个处理文件条目：建前缀目录（固定 `0:0/0755`），
   读取 `src` 内容并创建普通文件 inode；
5. 按 `dirs[]` 顺序逐个处理目录条目：
   - 校验 `src` 是目录且非符号链接；
   - 按字节序递归扫描源树，跳过空子目录、拒绝符号链接/特殊文件；
   - 在镜像树中创建/校验目标目录（应用条目元数据），按遍历顺序创建
     目录/普通文件 inode，并读取普通文件内容；
6. 计算各段偏移/大小；
7. 写出 header、inode 表、dentry 表、name 段、对齐填充、data 段；
8. 计算全镜像 FNV-1a 64 checksum 并写回 header；
9. 原子落盘到 `--out`。

任何校验/读取失败均返回非 0 并报错；不得留下半成品输出文件。

---

## 6. 示例

```json
{
  "files": [
    {
      "dest_path": "/kernel.elf",
      "src": "${PROJECT_ROOT}/build/kernel/kernel.elf"
    },
    {
      "dest_path": "/tests/uhello",
      "src": "${PROJECT_ROOT}/userland/0.0/build/uhello",
      "permission": "0755"
    }
  ],
  "dirs": [
    {
      "dest_path": "/scripts",
      "src": "${PROJECT_ROOT}/scripts/kshell",
      "permission": "0755"
    },
    {
      "dest_path": "/tests",
      "src": "${PROJECT_ROOT}/userland/0.1/build",
      "permission": "0755"
    }
  ]
}
```

生成结果：

- `/scripts` 及 `scripts/kshell` 下的所有普通文件、子目录镜像到 `/scripts/...`；
  它们统一使用条目元数据 `0:0`、`0755`；
- `/tests` 合并 `files[]` 的 `/tests/uhello` 与 `dirs[]` 导入的
  `userland/0.1/build/*`；该目标目录元数据 `0:0/0755` 与 `files[]`
  自动合成的目录一致，允许合并；
- 若 `userland/0.1/build` 里存在符号链接，构建失败；空子目录被跳过。

---

## 7. 与镜像格式契约的边界

| 属于本文（构建配置契约） | 属于 `format_v2_draft.md`（镜像契约） |
|---|---|
| JSON 允许的键与类型（`files` / `dirs`） | header/inode/dentry 字节布局 |
| 默认 uid/gid/mode 与目录元数据忠实覆盖 | mode 位编码与类型位 |
| 目录灌入、排序、空目录/符号链接规则 | checksum 算法与字段位置 |
| `dest_path`/`src` 校验规则 | 段偏移基准与对齐 |
| builder 建树/遍历顺序 | 读取端结构不变量与校验顺序 |
| 配置错误报告 | 镜像版本号与兼容策略 |
