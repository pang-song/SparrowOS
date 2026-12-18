# initramfs builder 配置文件契约 v2 设计草案

> 最终版 — 2026-12-14
>
> 本文**只定义 `initramfs-builder` 的 JSON 配置文件契约与由配置决定的
> 构建行为**。
> 产物镜像的字节布局、header/inode/dentry 结构、checksum 与读取端校验
> 契约独立成文，见 `format_v2_draft.md`。
>
> 命名：本文的 v2 配置文件产出「镜像格式 v2」（`header.version == 1`）。
>
> 决策来源：2026-12-14 设计方拍板（version 递增到 1；uid/gid 默认 0；
> 目录固定 0755、普通文件默认 0644；仅叶子文件允许 `permission/uid/gid`
> 覆盖；`permission` 为八进制字符串；JSON 不支持目录配置）。

---

## 1. 与旧契约的关系

- 顶层结构沿用：只允许 `files` 数组；
- 既有必填键 `dest_path` / `src` 及其校验规则保持兼容；
- 新增可选键：`permission` / `uid` / `gid`；
- 未知键仍然直接报错（防止拼错后静默忽略）；
- 命令行契约不变：
  ```
  initramfs-builder --config <abs config.json> \
                    --root   <abs PROJECT_ROOT> \
                    --out    <abs output image>
  ```
  `--config` / `--root` / `--out` 三必填且必须绝对路径；没有位置参数、
  没有缺省值；除 `-h/--help` 外不接受其它选项；
- 旧配置若完全不写新键，仍合法：所有普通文件默认 `0644`，
  所有自动生成的目录固定 `0755`；
- 旧文档 `Docs/initramfs/initramfs_mkconfig.md` 在代码落地时按本文同步。

---

## 2. JSON 顶层结构

```json
{
  "files": [
    { "dest_path": "/...", "src": "..." }
  ]
}
```

规则：

- 根必须是对象；
- 顶层只允许键 `files`，未知键报错；
- `files` 必须是数组；空数组合法（产出只有根目录的空镜像）；
- 每个数组元素必须是对象。

---

## 3. 文件条目字段

每个 `files[]` 条目允许且仅允许以下键：

| 键 | 必填 | 类型 | 默认 | 说明 |
|---|---|---|---|---|
| `dest_path` | 是 | string | — | 镜像内绝对路径，必须符合 §4 |
| `src` | 是 | string | — | 宿主机源文件路径；唯一支持 `${PROJECT_ROOT}` 变量 |
| `permission` | 否 | string | `"0644"` | 八进制字符串，3–4 位，值 ≤ `07777`；写入 inode 低 12 位权限 |
| `uid` | 否 | JSON 无符号整数 | `0` | 0..0xFFFFFFFF |
| `gid` | 否 | JSON 无符号整数 | `0` | 0..0xFFFFFFFF |

### 3.1 `dest_path`

- 必须是字符串，以 `/` 开头；
- 长度至少 2（`/` 本身不能作为文件）；
- 按 `/` 切分后每段非空（拒绝 `//`、尾部 `/`）；
- 每段不得为 `.` 或 `..`；
- 每段长度 ≤ 255 字节；
- 不能是已存在路径的重复；
- 不能与树中已有节点类型冲突（例如 `/a` 是文件时不能同时出现 `/a/b`，
  也不能重复创建同名目录/文件）；
- 不能包含 NUL 等非法路径字节（按 UTF-8/ASCII 字节写入 name 段）。

### 3.2 `src`

- 先展开 `${PROJECT_ROOT}` 为 `--root` 传入的绝对路径；
- 只支持 `${PROJECT_ROOT}` 这一个变量；展开后仍残留 `${...}` 一律报错；
- 展开后必须是绝对路径；
- 文件必须可读；读取失败报错，不产出半成品镜像；
- builder 不读取宿主源文件的 uid/gid/mode 作为镜像元数据来源。

### 3.3 `permission`

- 类型必须是 JSON 字符串；
- 内容为 3–4 位八进制数字 `[0-7]+`（允许 `"755"`、`"0755"`、`"4755"`，
  统一按八进制解析）；
- 数值范围 `0..07777`（低 12 位：setuid/setgid/sticky + rwxrwxrwx）；
- 不允许带文件类型位（例如 `"0100755"` 是非法长度/非法值）；
- 省略时普通文件默认 `0644`；
- 写入镜像时与类型位组合为 `S_IFREG | permission`；
- `permission` 只作用于该条目对应的叶子普通文件，不递归影响目录。

### 3.4 `uid` / `gid`

- 类型必须是 JSON 整数，且非负；
- 范围 `0..0xFFFFFFFF`（超出 uint32 报错）；
- 省略时为 `0`；
- 仅作用于该条目对应的叶子普通文件。

### 3.5 禁止的键

- 目录没有任何配置入口：不能通过 JSON 声明目录条目、目录权限或空目录；
- 所有中间目录由 builder 根据 `dest_path` 自动合成；
- 未知键、拼错的键（如 `permision`、`mode`）一律报错。

---

## 4. 元数据默认值与目录合成规则

### 4.1 默认元数据

| 节点类型 | uid | gid | mode |
|---|---|---|---|
| 目录（自动合成） | `0` | `0` | `S_IFDIR \| 0755`（`0040755`） |
| 普通文件（未指定 permission） | `0` | `0` | `S_IFREG \| 0644`（`0100644`） |
| 普通文件（指定 permission） | 条目 `uid` 或 0 | 条目 `gid` 或 0 | `S_IFREG \| permission` |

### 4.2 目录合成

- 根目录 `/` 固定创建为 inode 0，元数据固定 `0:0`、`0755`；
- 遍历每个 `dest_path` 的所有前缀段；不存在的段自动创建目录 inode，
  元数据固定 `0:0`、`0755`；
- 目录不可通过 JSON 修改元数据；
- 空目录本轮不可表达（没有目录配置入口）；若配置目录为空不会产生目录；
- 同名目录在不同文件中复用同一个 inode，不重复创建。

### 4.3 构建确定性与顺序

- builder 按 `files[]` 数组顺序处理条目；
- inode 下标分配顺序：
  - inode 0 = 根目录；
  - 随后按 `files[]` 顺序，首次遇到路径前缀时分配目录 inode；
  - 再分配该条目的普通文件 inode；
- 目录的 dentry 按首次创建顺序追加；
- name 段按 dentry 顺序写单段名字 + NUL；
- 同一份配置 + 同一份源文件内容 → 同一份字节镜像（不依赖宿主
  uid/gid/mode、时间戳或 umask）。

---

## 5. 构建流程（配置视角）

1. 解析 JSON 严格校验顶层与每个条目；
2. 展开 `src` 变量并检查绝对路径；
3. 建根目录 inode；
4. 按 `files[]` 顺序逐个处理 `dest_path`：
   - 按 `/` 切段并校验 §3.1；
   - 沿树走前缀：缺失则建目录 inode；若节点是普通文件则报路径冲突；
   - 最后一段：若已存在（文件或目录）报重复；否则读取 `src` 内容并创建
     普通文件 inode，设置 `uid/gid/mode`；
5. 计算各段偏移/大小；
6. 写出 header、inode 表、dentry 表、name 段、对齐填充、data 段；
7. 计算全镜像 FNV-1a 64 checksum 并写回 header；
8. 原子落盘到 `--out`。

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
    },
    {
      "dest_path": "/scripts/smoke.txt",
      "src": "${PROJECT_ROOT}/scripts/kshell/smoke.txt"
    },
    {
      "dest_path": "/scripts/root_only.txt",
      "src": "${PROJECT_ROOT}/scripts/kshell/root_only.txt",
      "permission": "0600",
      "uid": 0,
      "gid": 0
    }
  ]
}
```

生成结果：

- 自动生成目录 `/tests`、`/scripts`，均为 `0:0`、`0755`；
- `/kernel.elf`、`/scripts/smoke.txt` 默认 `0:0`、`0644`；
- `/tests/uhello` 为 `0:0`、`0755`；
- `/scripts/root_only.txt` 为 `0:0`、`0600`。

---

## 7. 与镜像格式契约的边界

| 属于本文（构建配置契约） | 属于 `format_v2_draft.md`（镜像契约） |
|---|---|
| JSON 允许的键与类型 | header/inode/dentry 字节布局 |
| 默认 uid/gid/mode | mode 位编码与类型位 |
| 目录固定 `0:0/0755` 的生成策略 | checksum 算法与字段位置 |
| `dest_path`/`src` 校验规则 | 段偏移基准与对齐 |
| builder 建树/遍历顺序 | 读取端结构不变量与校验顺序 |
| 配置错误报告 | 镜像版本号与兼容策略 |
