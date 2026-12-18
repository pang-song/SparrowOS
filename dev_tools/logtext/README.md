# logtext — `init_log_*.txt` / `.bin` → 全量可读文本

把 `init_leave_with_log_sink()` 落进 RavenFS 的**二进制**日志件还原成带时间戳、
序号、级别的纯文本。

> **2026-11-02 起落盘件本身已经是文本**（`/sparrowOS_logs/init_log_<16hex>.log`，
> 宿主侧路径 = `/mnt/huge_data/sparrowOS_logs/`）：sink 在 init 里直接渲染，
> 宿主 `cat` 就能读，本工具**不再需要**跑一次。现在它只服务两种历史/
> 兜底产物：
>
> | 后缀 | 形态 | 需要本工具 |
> |---|---|---|
> | `.log` | 文本（`[ts] [seq] [LEVEL] body`） | ❌ 直接看 |
> | `.bin` | 二进制（环渲染不出记录时的兜底，如环被写坏） | ✅ |
> | `.txt` | 二进制（2026-11-02 之前的老构件） | ✅ |
>
> `.log` 与 `.bin` 同目录同一次运行产出其一；`.bin` 出现本身就是一条信号：
> **那次环没能走通**，值得单独看一眼。

## 为什么需要它（针对二进制件）

落盘件不是文本：

```
[ leave_with_log_header 88B ][ DmesgRingBuffer_v2 的原始环形缓冲 × buffSize ]
```

88 字节头之后全是**二进制记录**（17B 头 + body）。直接 `cat` / `strings` 看到的是
「文本 + 二进制时间戳 + 序号」搅在一起的东西——时间戳和 seq 恰恰是排查时序问题
最需要的那两列，却永远读不出来。本工具按环的写规则重走一遍链，把它们还原成：

```
[15329118] [249] [INFO   ] [INIT] rowhammer: identity: assets ok=24/24 absent=0 bad_size=0
```

## 用法

```sh
# 单文件看
./dev_tools/logtext/logtext.py /mnt/huge_data/init_log_335b1f5619dff719.txt

# 批量落成文本
./dev_tools/logtext/logtext.py -o /tmp/opencode/all.txt /mnt/huge_data/init_log_*.txt

# 管道 / 只要与串口逐字一致的形态
cat some_init_log.txt | ./dev_tools/logtext/logtext.py -
./dev_tools/logtext/logtext.py --no-level some_init_log.txt
```

| 选项 | 作用 |
|---|---|
| `-o FILE` | 写文件（默认 stdout） |
| `-q, --quiet` | 不输出 `#` 开头的信息块 |
| `--no-level` | 去掉 level 列，回到与串口文本逐字节一致的形态 |

退出码：`0` = 至少解出一条记录；`1` = 一条都没解出来；`2` = 参数/读取错误。

## 输出头块

```
# ── /mnt/huge_data/init_log_335b1f5619dff719.txt ──
# leave_with_log: magic=LWL1 version=1 header_bytes=88 payload=2097152 records=249 mileage=21544 uuid=5c9c74b8-...
# ring: buff_size=2097152 valid_bytes=21544 start_mileage=0 wrap=0
# decoded=249 records (seq 1..249) sync_skipped=0
```

`decoded` 与 `records` 不一致、走链中途断开、尾部被 `mileage` 截断，都会另起一行
`# ⚠ ...` 说明——**不静默丢**。

## 盘上格式（工具的唯一依据）

记录头（`kcirclebufflogMgr.h` 的 `log_record_head_t`，packed，恰 17B）：

| 偏移 | 类型 | 字段 |
|---:|---|---|
| 0 | u16 | `len` — body 字节数 |
| 2 | u8 | `level` — 0 INVALID / 1 INFO / 2 NOTICE / 3 WARNING / 4 ERROR / 5 FATAL |
| 3 | u8 | `magic1` = `0xA5` |
| 4 | u32 | `record_seq` — 单调序号（= `accumulate_record_count`） |
| 8 | u64 | `ts_us` — 启动以来微秒（`now_ts_us()`，时钟未就绪时为 0） |
| 16 | u8 | `magic2` = `0x5A` |
| 17 | … | body（UTF-8 文本，`init_printk` 的 body 自带 `[INIT] ` 前缀） |

编排规则（`kcirclebufflogMgr_v2.cpp` 的 `record_add` / `putsk`）：

- 记录基址按**里程** 8 字节对齐；
- 头不允许跨环尾——放不下就整条挪到下一圈圈首（mileage 补到 `buffSize` 整数倍）；
- body 允许跨环尾，写时分成两段。

环语义（`abi/kring_soul.h`）：

```
valid_bytes   = min(mileage, buffSize)
start_mileage = mileage - valid_bytes      # 最老一条可能已被覆盖一半
写点          = mileage % buffSize
```

## 为什么按里程走链，而不是扫 magic

**偏移序 ≠ 时间序**。回绕之后，最新的记录在缓冲前段、次新的在后段。按偏移扫描
会把时间顺序搅乱；按里程走链才与写入顺序一致。起点落在某条记录中段时，先按 8B
步长向前找到第一个完整 magic 再开始走。

## 已知边界

- **`ts_us = 0` 不是 bug**：init 早期（`init_time` 未锚定 RTC）记录的时间戳就是 0，
  串口文本同样会显示 `[0]`。
- **头部快照可能偏旧**：`mileage`/`record_count` 是 sink 落盘时的快照。若某个
  init.elf 版本没在 sink 前刷新它们，尾部记录会读不到——本工具会报
  `decoded != records`，不会假装完整。
- **`payload` 小于 `buff_size` 是正常的**（2026-11-02 起）：sink 只落有效前缀
  `min(mileage, buffSize)`，文件的 `payload_bytes` 就是这个真实长度，`buff_size`
  仍是环的几何真值。本工具按实际长度解析（会往 stderr 打一行提示），结果与
  写满整环时逐条一致。2026-11-02 之前的旧文件 `payload == buff_size == 2 MiB`，
  其中 97% 是零填充。
- **文件时间 1970**：那是 RavenFS inode 时间戳的历史遗留（已在 `d56793f` 修复，
  旧文件不追溯回填），与日志内容无关；判断"哪次实验"请看 `# leave_with_log` 头块
  与 `rowhammer:` 等业务标记。
- 本工具只解析**单文件**；要直接从盘上卷里取，先用 `tests/host/ravenfs_readback_verify.cpp`
  编译出的 readback 工具按名字读回，再喂给本工具。

## 自测

```sh
python3 dev_tools/logtext/selftest.py
```

用 256B 小环合成用例，专门压真实日志压不到的路径：**回绕**、**起点落在记录中段**、
**头贴环尾跳圈**。
