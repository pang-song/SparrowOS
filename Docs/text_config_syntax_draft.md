# 纯文本键值配置语法（草案）

> 状态：**draft** —— 未经编译 / 测试 / 冷却，随时可能被覆盖
> 适用对象：`/boot.cfg`、`/raw_hampper_reasearch.cfg`，以及将来一切
> 「启动期 / 实验期旋钮」类配置文件
> 一句话：**人写带注释的 `key = value`；打包时去注释、去空白、按键字节序排序；
> 运行时按 key 字符串二分查找。**

---

## 一、为什么放弃二进制 blob

旧 `/boot.cfg` 是构建期把 JSON 对象序列化成 `[header][record × N][string pool]`
的二进制 blob（`boot_cfg.h` 旧 §98-124）。实测代价：

| 代价 | 现象 |
|------|------|
| 键名在产物里消失 | 只有 `key=6 value=1`，人读不出来；`--dump` 也只能打号码 |
| 契约三份 | `boot_cfg.h` 的键表、`boot_cfg.cpp` 的 switch、`dev_tools/kshell-ci/initramfs_patch_bootcfg.py` 里的 `KEY_IDS`；第三份已经漂移（缺 11 / 13 / 0x100） |
| 类型无校验 | 键表只有 `{name,id}`，`"log.uart": "0"` 会被序列化成 STR，运行期 `value != 0` 静默变 `true` |
| 改一个键要重排整张镜像 | 记录变长 → 全部偏移重算，只能整包重写 |
| 产物不可读 | 仓库里不存在任何可读的 `boot.cfg` 文本 |

本语法用「文本 + 字符串键」换掉以上全部代价，代价是运行期要做一次行扫描
（64 条上限，微秒级），可以接受。

---

## 二、两种形态

| | 源形态（人写） | 打包形态（进镜像） |
|---|---|---|
| 谁产生 | 设计方 / AI 手写 | 构建期规范化（`initramfs-builder`） |
| 注释 | 允许 | **全部删除** |
| 空白 | 随意 | 规范化：`key=value\n`，无多余空白 |
| 顺序 | 随意 | **按 key 的字节序升序** |
| 重复键 | 非法（打包报错） | 不可能出现 |
| 体积 | 带注释，较大 | 只留有效行 |
| 落在哪 | `configs/boot.cfg.default`（tracked 默认值）/ `var/boot.cfg`（本地覆盖，gitignored） | initramfs 内 `/boot.cfg.blob`（64B 头 + 偏移表 + canonical text）；init Phase 2.5 按实际大小解包到专属页，三端运行时只读解包区 |

构建期只做「解析 → 排序 → 重写」这一个变换，**不维护任何键表**：
键名原样保留，语义只在消费端解释。

---

## 三、源形态语法

### 3.1 行结构

```
# 整行注释
key = value
key2=value2      # 行尾注释
```

- 一行一条键值；行以 `\n` 结束（`\r\n` 也接受，`\r` 当空白剥掉）。
- 空行、只含空白的行忽略。
- `#` 之后到行尾全部是注释（整行或行尾均可）。
- 分隔符是**第一个** `=`；值里可以再出现 `=`。
- `=` 两侧的空格 / 制表符剥掉；值首尾空白剥掉；值内部空白保留。

### 3.2 key

- 字符集：`A-Z a-z 0-9 . _ -`（区分大小写）。
- 长度：1..64 字节。
- 空 key 非法。
- 建议用点号分层命名（`init.leave_with_log.target_partition_uuid`），
  但**语法不解释层级**——整串就是一个 key。

### 3.3 value

- 长度：0..256 字节（允许空值，语义由消费端定）。
- 只允许可打印 ASCII（`0x20..0x7E`）；非 ASCII、控制字符一律报错。
- **不支持引号、转义、多行**。值不能含 `#`（会当注释起点）。
- 数值一律十进制无符号（是否允许负号/浮点由消费端决定，本语法不管）。

### 3.4 非法情形

以下情况整份文件被判为非法，**运行时回退到编译期默认值**（fail-safe，
不 halt）；构建期则直接报错、拒绝产出镜像：

| 情形 | 状态码 |
|------|--------|
| 文件 > 8192 字节 | `err_too_large` |
| 条目 > 64 条 | `err_too_many` |
| key 为空 / 超长 / 含非法字符 | `err_key_len` / `err_charset` |
| 行内没有 `=` | `err_no_equal` |
| value 超长 / 含非 ASCII | `err_val_len` / `err_charset` |
| 重复 key | `err_dup`（**无论是否要求有序都报错**） |
| 顺序不是严格升序 | `err_unsorted`（仅打包形态检查） |

---

## 四、打包形态（canonical）

构建期对源文件做且只做四件事：

1. 删除注释、空行；
2. 剥掉 `=` 两侧与值首尾空白；
3. 输出 `key=value\n`（每个条目一行，最后一行也带 `\n`）；
4. **按 key 的字节序（无符号逐字节比较，前缀短的在前）升序排列。**

```
# 源形态（boot.cfg）                        # canonical text（blob 内文本区）
# 日志后端                                  init.leave_with_log=1
init.leave_with_log = 1                     init.leave_with_log.dump_full_ram=0
init.log.gop = 0                            init.log.gop=0
log.uart = 1                                kshell.frontend=1
log.gop = 1                                 log.gop=1
kshell.frontend = 1                         log.uart=1
```

规则：

- 产物**没有 header / magic / 版本号**，就是一段排好序的纯文本。
- 空文件合法（等价于「无配置」，全部走编译期默认）。
- 排序键 = key 原始字节，`'.'(0x2E) < '0'..'9' < 'A'..'Z' < '_' < 'a'..'z'`。
- 排序只是为了让运行期能二分，**不承载语义**；不要用行号推断优先级。
- 去注释的理由是省空间（机器不看注释），不是「注释非法」——运行时解析器
  仍然容忍注释，方便宿主工具直接读源文件做校验。

---

## 五、运行时

### 5.1 一次扫描 + 索引

文本是变长行，无法直接对字节流二分。加载时**一次线性扫描**把每条记录切成
`{key_ptr,key_len,val_ptr,val_len,line}` 写入固定大小索引数组
（`text_cfg_view`，零拷贝，指向调用方给的文本缓冲区）。

运行期的文本缓冲区不是 initramfs 原地：init Phase 2.5 解析 `initramfs_lookup`
返回的真实 `size`，按 `ceil(size/4096)` 动态分配专属物理页并精确拷贝（末页
余量清零），bbs 只交 `boot_cfg_pa + boot_cfg_size`。init / kernel / panic
使用同一份 `text_cfg` + `boot_cfg_core` 读这段字节，避免从首尾相接的镜像里
按固定上限越界读。

之后所有按键查询都是**在索引上二分**（`text_cfg_find`）。

### 5.2 排序校验

加载时顺带检查索引严格升序（`memcmp` 语义）。不满足 → 整份拒绝
（`err_unsorted`），回默认值。这条是防「手工改了镜像里的打包文件」和
「构建器排序 bug」，不是给运行时兜底排序。

### 5.3 值解释

解析器只产出字符串切片，**不理解类型**。类型由消费端按 schema 解析：

- bool：只认 `0` / `1`；
- u64：十进制无符号，溢出即拒；
- 文本（UUID）：有界拷贝到定长数组，超长截断并计数。

类型错 / 越界 / 未知 enum → **丢弃该键并计数**，绝不强转。
（旧 blob 的 `value != 0` 强转就是「字符串值静默变 true」的来源。）

### 5.4 未知键的分类

一份文件喂多个映像（init / kernel / panic），所以「不认识」分两种，分别计数：

- `foreign`：schema 里有，但属于别的映像（如 init 看到 `panic.mvp`）；
- `unknown`：schema 里根本没有（多半是笔误，或旧镜像配新内核）。

启动横幅里打一行汇总：

```
boot.cfg: applied=10 foreign=2 unknown=0 invalid=0 status=ok
```

摸黑阶段（输出未就绪）**不打印**，状态先落到静态槽；输出子系统起来后补打一次。

### 5.5 fail-safe 边界

- 文件缺失 / 空 → 全部编译期默认，`status=empty`，不算错误。
- 文件损坏 → 全部默认 + `status=err_*`，不 halt。
- 单个键非法 → 只丢该键，其余照常生效。
- `require.*` 这类「硬性要求」键的失败语义仍由消费端决定（boot fatal），
  与解析失败无关——**配置写坏了不等于用户要求了硬指标**。

---

## 六、故意不支持

| 不支持 | 理由 |
|--------|------|
| 引号 / 转义 | 值都是 UUID / 数字 / 枚举，用不上；支持它就要引入解码器和更多 fuzz 面 |
| 多行值 | 同上 |
| 嵌套 / 数组 | 键名用点号扁平表达，消费端不需要树 |
| 浮点 / 负数 / 十六进制 | 消费端只认十进制无符号；真需要就加专门键与专门解析 |
| 非 ASCII / UTF-8 | 启动期配置没有中文需求；挡住编码校验一大片坑 |
| BOM | 会污染第一个 key |
| `#` 出现在值里 | 与行尾注释冲突；真需要时再单开一节语法（需设计方拍板） |
| 环境变量 / `${}` 展开 | 展开是构建工具的事，配置文件只描述最终值 |

---

## 七、契约与实现

| 角色 | 文件 |
|------|------|
| 语法本文档 | `Docs/text_config_syntax_draft.md` |
| 共享解析器（host + 三个 freestanding 映像同一份算法） | `src/include/util/text_cfg.h` / `src/boot_cfg_parser/text_cfg.cpp` |
| 共享解析/落地核心（三端同一批 `.o`） | `src/utils/boot_cfg_core.cpp`（`boot_cfg_apply_blob`） |
| `/boot.cfg.blob` 线格式与校验 | `src/include/abi/boot_cfg_blob.h` + `src/boot_cfg_parser/boot_blob_parser.cpp` |
| `/boot.cfg` 的键名 / 类型 / 归属 | `src/include/boot/boot_cfg.h`（`BOOT_CFG_SCHEMA`） |
| 运行期 blob 来源（三端唯一事实源） | init Phase 2.5 解包区；bbs v10 交 `boot_cfg_pa` + `boot_cfg_size` |
| 构建期打包（源文本 → blob） | `host_tools/boot_cfg_blob_builder/`（只做文本 → blob） |
| 镜像装配 | `host_tools/initramfs_builder/`（不做文本规范化，blob 由前一步生成；旧 `host_tools/initramfs_builder` 已随 B6 退役） |
| 宿主验收 | `tests/host/text_cfg_test.cpp` |
| CI 后补（只改副本里的 `/boot.cfg.blob`） | `dev_tools/kshell-ci/initramfs_patch_bootcfg.py` |

新增一个键 = **两处**：

1. `boot_cfg.h` 的 `BOOT_CFG_SCHEMA` 加一行（name / type / owner）；
2. 消费端 apply 加一个分支（init 与 kernel 各自只认自己 owner 的键）。

构建器、装配、补丁工具都不需要改——这正是换掉 blob 的主要收益。

---

## 八、与其他配置文件的关系

`/raw_hampper_reasearch.cfg` 已经用同一套语法（`rh_config.cpp`），
差别只是它目前**没有走构建期规范化**（打包的是源文件本身，带注释）。
旧的 `"canonical": "keyvalue"` 纯文本构建模式已移除；要做规范化，
统一先转成 blob（`boot_cfg_blob_builder`），`initramfs_builder` 只装文件。
