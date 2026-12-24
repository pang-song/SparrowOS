# uelf key-value 配置（boot_cfg_blob + userland 0.1 解析器）— 设计/使用草案

> **草案（使用契约）— 2026-12-17。** 本文记录 uelf 测试/程序如何用 key-value
> 配置文件定制参数；**不改内核源逻辑**，不是新 ABI 冻结。后续若升级为 `_spec.md`
> 仍按编译 + 测试 + 冷却三关；在 draft 期内以代码真值为准：
>
> - 线格式契约：`src/include/abi/boot_cfg_blob.h`（与 `userland/0.1/include/abi/boot_cfg_blob.h` 字节一致）
> - 文本语法/有界常量：`src/include/util/text_cfg.h`（与 `userland/0.1/include/util/text_cfg.h` 字节一致）
> - 解析器：`src/include/boot_blob_praser.hpp` + `src/boot_cfg_praser/boot_blob_praser.cpp`
>   （userland 0.1 自有副本：`userland/0.1/include/boot_blob_praser.hpp` + `userland/0.1/runtime/boot_blob_praser.cpp`）
> - 构建器：`host_tools/boot_cfg_blob_builder/main.cpp`（`--in <cfg源> --out <blob>`）
> - 打包/接线示例：`scripts/build_image.sh`、`configs/initramfs_config.json`、
>   `configs/audit.cfg`、`configs/mmap_mt.cfg`、`configs/mmap_cow_mt.cfg`
> - 本轮 S5 相关：draft `vfs_0.2.2.5_bdev_inode_draft.md` §5/§6.3/§9，
>   `userland/0.1/apps/audit/README.md`

---

## 1. boot_cfg_blob 格式速查（v1）

所有整数小端；布局固定：

```
0x00                       0x40
+--------------------------+---------------------------+-------------------+
| header (64 B)            | key_offsets[4 * count]    | canonical text    |
+--------------------------+---------------------------+-------------------+
                           ^ key_off_table_off=64      ^ text_off          ^ file_bytes
```

`boot_cfg_blob_header`（64 B，字段顺序即字节序，`static_assert` 锁死）：

| 偏移 | 字段 | 值/含义 |
|---|---|---|
| 0x00 | `magic` | `0x31474643544F4F42`（ASCII `BOOTCFG1`） |
| 0x08 | `version` | `1` |
| 0x0A | `header_bytes` | `64` |
| 0x0C | `flags` | `0` |
| 0x10 | `file_bytes` | 整个 blob 字节数（含头/表/文本） |
| 0x18 | `key_count` | 键数量（≤ `TEXT_CFG_MAX_ENTRIES = 64`） |
| 0x1C | `key_off_table_off` | `64` |
| 0x20 | `key_off_table_bytes` | `key_count * 4` |
| 0x24 | `text_off` | `key_off_table_off + key_off_table_bytes` |
| 0x28 | `key_off_table_checksum` | FNV-1a 64（偏移表原始字节） |
| 0x30 | `file_checksum` | FNV-1a 64（整个文件；计算时把两个 checksum 字段按 0 代入） |
| 0x38 | `reserved` | `0` |

canonical text 记录格式：`key=value\n`（最后一条也以 `\n` 结尾）。

不变量（解析器逐条校验，任一失败整份不可信）：

1. `magic/version/header_bytes/flags/reserved` 精确匹配；`file_bytes >= text_off`；
2. 偏移表严格递增、首项 == `text_off`、每项 `< file_bytes`；
3. key 字符集 `[A-Za-z0-9._-]`，长度 `1..64`；value 为可打印 ASCII
   `0x20..0x7E`，长度 `0..256`；文本内不得出现 NUL；
4. 所有 key 按**无符号逐字节升序**（`text_cfg_key_cmp`：前缀短者在前）；
5. 偏移表 FNV-1a 64 与整文件 FNV-1a 64 必须匹配；
6. 读取端字节上限 `BOOT_CFG_BLOB_MAX_BYTES = 20928`
   （64 B 头 + 64×4 B 表 + 64×(64+1+256+1) 文本上限）。

注意：**value 不以 NUL 结尾**，以 `\n` 定界；需要 C 字符串语义时由消费端在有界
缓冲中拷贝。

---

## 2. userland 0.1 自有副本与同步纪律

复用 0.1 runtime（`Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md`），
uelf **不依赖内核源码路径**也不链 libc/STL：

| 文件（userland/0.1） | 内核源真值 |
|---|---|
| `include/abi/boot_cfg_blob.h` | `src/include/abi/boot_cfg_blob.h` |
| `include/util/text_cfg.h` | `src/include/util/text_cfg.h` |
| `include/boot_blob_praser.hpp` | `src/include/boot_blob_praser.hpp` |
| `runtime/boot_blob_praser.cpp` | `src/boot_cfg_praser/boot_blob_praser.cpp` |

同步纪律：上述 4 份是**逐字节副本**。内核/契约侧修改格式或解析器后，必须同步
复制这 4 份并校验：

```sh
cd /home/PS/PS_git/OS_pj_uefi/kernel_runtime_wheels
diff -q src/include/abi/boot_cfg_blob.h        userland/0.1/include/abi/boot_cfg_blob.h
diff -q src/include/util/text_cfg.h             userland/0.1/include/util/text_cfg.h
diff -q src/include/boot_blob_praser.hpp        userland/0.1/include/boot_blob_praser.hpp
diff -q src/boot_cfg_praser/boot_blob_praser.cpp          userland/0.1/runtime/boot_blob_praser.cpp
```

（`userland/0.1/CMakeLists.txt` 的 `ul_0_1_boot_blob_praser` OBJECT 库编译自有
`.cpp`；需要配置的 app 把它和目标文件一起链接，如 `mmap_mt`、`mmap_cow_mt`、
`audit`、`ubdev_*`。）

---

## 3. uelf app 如何消费

0.1 runtime 的 app 入口为经典 `int main(int argc, char** argv)`（参数来自内核按 Linux x86_64 初始栈契约压入的 `argc/argv/envp/auxv`）。
配置路径由 app 自己固定（如 `/tests/audit.cfg.blob`），读取方式与实际代码一致
（S5 各 app 用 openat+read 到静态对齐缓冲；blob 有硬上限 20,928 B，无需 mmap；
若将来文件更大可用 `user_mmap(... MAP_PRIVATE/ANON)`，但当前实现不依赖 mmap）：

```cpp
#include "user_runtime.h"
#include "user_string.h"
#include "boot_blob_praser.hpp"
#include "abi/boot_cfg_blob.h"

alignas(8) static unsigned char g_raw[BOOT_CFG_BLOB_MAX_BYTES];

// 1) openat(AT_FDCWD, "/tests/audit.cfg.blob", O_RDONLY, 0)
// 2) user_fstat 校验 size ∈ [sizeof(header), BOOT_CFG_BLOB_MAX_BYTES]
// 3) user_read 循环读满到 g_raw（g_raw 必须对齐；parser 会整段趟雷读一遍）
// 4) 校验 hp->file_bytes == 实际读入字节数
int rc = 0;
blob_praser pr(reinterpret_cast<const boot_cfg_blob_header*>(g_raw), &rc);
if (rc != static_cast<int>(blob_praser::prase_status::ok)) {
    /* status_name(rc) 只做错误名；明确失败，不静默回退 */
}
const char* v = nullptr; uint32_t vl = 0;
if (!pr.find("audit.device", &v, &vl) || v == nullptr || vl == 0) {
    /* 缺键/格式错误 -> 打印失败并退出非 0 */
}
/* v 指向 blob 内部只读字节，长度 vl，不以 NUL 结尾；拷贝到本地有界缓冲后再用 */
```

解析器接口要点：

- `blob_praser(const boot_cfg_blob_header* fvbase, int* res)`：构造即校验（magic/
  version/头/偏移表/两个 FNV/canonical 文本/键序），失败只写 `rc`，不抛异常、
  不 halt；
- `ok()` / `result()` / `status_name(rc)`；
- `find(key, &value, &value_len)`：返回 value 切片（不含 `\n`，不是 NUL 结尾），
  推荐主入口；
- `find_by_key(key)`：返回 value 首字节，调用方按 `\n` 定界（不假设 NUL）；
- `get_int(pr, key, &out)` / `get_uuid(pr, key, &uuid)`：静态有界转换；
- `count()` / `entry_at(i, &key, &key_len, &value, &value_len)`：按 key 升序遍历；
- app 必须自行校验 key 是否存在、长度/字符集/取值范围；缺键/坏 blob 明确失败
  （audit/ubdev 类测试均 exit 2 并打印 `CFG_FAIL ...`），不静默当默认值；
- **无 libc/STL**：解析器只依赖 `<stdint.h>/<stddef.h>` 与自身有界循环；app 的
  字符串/打印用 0.1 的 `user_string.h`、`user_printf.h`，不得引入 `<vector>`/
  `<string>`/`std::` 等（S5 audit app 由 `check_no_libc.sh` 在构建期强制检查）。

---

## 4. 如何定制 key-value 配置（重点）

### 4.1 cfg 源文件语法

`Docs/text_config_syntax_draft.md`：`key = value`，`#` 起注释；源文件允许乱序、
空白和注释（构建器解析时 `require_sorted=false`，输出时按 key 字节升序重排）。
上限：64 条、key ≤64 B、value ≤256 B（可打印 ASCII）。重复 key 报错。

### 4.2 构建 blob（实际命令）

```sh
# 先有 build/kernel（唯一构建入口 scripts/build_image.sh 或现有 build/kernel）
/home/PS/PS_git/OS_pj_uefi/kernel_runtime_wheels/build/kernel/host_tools/boot_cfg_blob_builder/boot_cfg_blob_builder \
  --in  /abs/path/audit.cfg \
  --out /abs/path/audit.cfg.blob
```

构建器会做自检（`verify_blob`）并打印 key 数/字节数；输出原子替换由调用脚本负责。

### 4.3 接入 `scripts/build_image.sh` 与 initramfs

`scripts/build_image.sh` 已固定接线（与 `mmap_mt`/`mmap_cow_mt` 同源）：

- 新增参数 `--audit-cfg <绝对路径>`（默认 `configs/audit.cfg`）；
- 构建期调用 `boot_cfg_blob_builder` 生成 `var/audit.cfg.blob`；
- `configs/initramfs_config.json` 把它装到镜像 `/tests/audit.cfg.blob`；
- app 源文件装到 `/tests/audit`（`permission: 0755`），脚本装到 `/scripts/*.txt`。

实际命令（可复跑）：

```sh
cd /home/PS/PS_git/OS_pj_uefi/kernel_runtime_wheels

# 默认 QEMU 通用模板：audit.device=/dev/nvme1n1 / bdev.test.device=/dev/nvme1n1
scripts/build_image.sh \
  --initramfs-config /home/PS/PS_git/OS_pj_uefi/kernel_runtime_wheels/configs/initramfs_config.json

# 覆盖为另一份 key-value 配置（不重编 app；只重生成 blob + 重打包 initramfs）
scripts/build_image.sh \
  --audit-cfg /abs/path/my_audit.cfg \
  --initramfs-config /home/PS/PS_git/OS_pj_uefi/kernel_runtime_wheels/configs/initramfs_config.json
```

> 注意：`scripts/build_image.sh` 的 `var/` 物化纪律是「缺失才从 `configs/` 拷」；
> 若本地 `var/initramfs_config.json` 存在会优先于 `configs/initramfs_config.json`，
> 测试时请显式传 `--initramfs-config` 指向期望的配置文件（本仓 S5 复跑即如此）。

### 4.4 新增/修改一个 key 不重编 app

- **改值**（如把 `audit.device` 从 `/dev/nvme1n1` 改为 `/dev/nvme0n1p5`）：只改
  `.cfg` 源 → builder 生成 blob → 重打包 initramfs；app 二进制无需重编。
- **新增 key**：写入同一 cfg 源即可（若 app 尚不消费该 key，仅多一条记录，不影响
  已有 app；消费端需要新增 `pr.find("new.key", ...)` 并**只重编该 app**，不涉及
  内核或 blob 格式）。构建器/解析器对未知 key 不报错（只做语法/排序校验）。

### 4.5 blob 放进 initramfs 的路径约定

| 用途 | cfg 源（kernel 仓） | 构建产物 | initramfs 路径 |
|---|---|---|---|
| 启动/内核配置 | `configs/boot.cfg.default` + `var/boot.cfg` | `var/boot.cfg.blob` | `/boot.cfg.blob` |
| mmap_mt | `configs/mmap_mt.cfg` | `var/mmap_mt.cfg.blob` | `/tests/mmap_mt.cfg.blob` |
| mmap_cow_mt | `configs/mmap_cow_mt.cfg` | `var/mmap_cow_mt.cfg.blob` | `/tests/mmap_cow_mt.cfg.blob` |
| **S5 audit/bdev** | `configs/audit.cfg` | `var/audit.cfg.blob` | `/tests/audit.cfg.blob` |

### 4.6 机器专属值 / real_mechain_test 注入（§7.8 边界）

kernel 仓只放**机器无关**默认模板（QEMU 第二块盘 `/dev/nvme1n1`）。真实机器的
设备路径/卷 UUID/序列号等机器事实留在 `real_mechain_test`，不得写进 kernel 仓。

接口约定（本轮不改 `real_mechain_test` 仓文件，实际矩阵执行时在 test 侧接线）：

1. 在 `real_mechain_test/machines/<m>/` 写机器专属 `audit.cfg`（例如
   `audit.device=/dev/nvme0n1p5`，`bdev.test.device` **不要**指向真实数据卷；
   audit 只读目标与写测试目标必须分离）。
2. 让 test 侧 `build_sparrow_image.sh` 把 `--audit-cfg <绝对路径>` 透传给 kernel
   的 `scripts/build_image.sh`（当前 test 脚本只透传 `--mmap-mt-cfg` /
   `--mmap-cow-mt-cfg`；这是一个**尚未落地的 test 侧待办**，不应伪装成已完成）。
   等价地，可手工调用 kernel 构建入口：
   ```sh
   K=/home/PS/PS_git/OS_pj_uefi/kernel
   $K/scripts/build_image.sh \
       --boot-cfg /abs/machine_boot.cfg \
       --audit-cfg /abs/machine_audit.cfg \
       --initramfs-config /abs/machine_initramfs_config.json \
       --out-dir /abs/work/<machine>
   ```
   随后按正常部署流程（仅在设计方放行后）推 ESP/启动；**本轮 S5 不执行真机**。
3. 若一定要在 initramfs config 层叠加 blob，注意 `tools/initramfs_extra.py`
   会拒绝与 kernel base config 已存在的 `/tests/audit.cfg.blob` 撞车的
   `initramfs_extra_files` 项；应走 `--audit-cfg` 或提供不含该 dest 的自定义
   initramfs config。

### 4.7 最小完整示例（与当前 S5 代码一致）

`configs/audit.cfg`：

```
audit.device = /dev/nvme1n1
bdev.test.device = /dev/nvme1n1
```

构建 + 打包：

```sh
cd /home/PS/PS_git/OS_pj_uefi/kernel_runtime_wheels
scripts/build_image.sh --initramfs-config "$PWD/configs/initramfs_config.json"
# 内部等价于：
#   build/kernel/host_tools/boot_cfg_blob_builder/boot_cfg_blob_builder \
#       --in configs/audit.cfg --out var/audit.cfg.blob
#   initramfs-builder-v2 把 var/audit.cfg.blob 装成镜像 /tests/audit.cfg.blob
```

生成测试镜像并挂为 QEMU 第二块 NVMe（QEMU 测试盘，非实体机）：

```sh
mkdir -p /tmp/s5
truncate -s 64M /tmp/s5/good.img
../ravenfs/build_v20/mkfs/mkfs.ravenfs -f --v2.0 /tmp/s5/good.img
dev_tools/kshell-ci/run-script.sh --mode tcg \
  --script /scripts/bdev_audit_smoke.txt \
  --test-disk /tmp/s5/good.img --test-disk-lbs 4096
```

app 读 key/value 的实际入口：`/tests/audit`（`apps/audit/src/audit_main.cpp`）
打开 `/tests/audit.cfg.blob` → `blob_praser` → `find("audit.device")` → 打开
`/dev/nvme1n1` 只读审计；串口输出与 host audit 比对的脚本：
`dev_tools/kshell-ci/verify_bdev_audit.py --serial <serial> --host-out <host_audit_out>`。

---

## 5. 使用注意（非格式本身）

- **禁止 `--trace`**（2026-12-17 设计方硬约束）：guest audit app 不提供/
  不接受 `--trace`/`-t`，`AUDIT_TRACE` 编译期裁掉；脚本/文档/实机测试永不传
  `--trace`（2TB 全量 trace ≈ 1.8M 行 / ~250MB）。`check_no_libc.sh` 会检查
  目标 ELF 不含 `[TRACE]`/`--trace` 字符串。
- 真实机只读审计必须走 `open(O_RDONLY)` + `mmap(PROT_READ, MAP_SHARED|
  MAP_NORESERVE)`；**不要**把 `bdev.test.device` 配到真实数据卷（写测试会写盘）。
- 日志抓取只抓默认摘要/`bdevstat` 行；不要把未裁剪 trace 重定向到串口/日志文件。
- `boot_cfg_blob` 是构建期产物；运行时改配置必须重打包 initramfs（或按
  `real_mechain_test` 管线重建机器镜像），没有运行时配置文件写入面。
