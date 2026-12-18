# postmortem —— 转储事后分析工具集

**判据、阶段划分、机器可读契约的唯一权威是**
`Docs/Postmortem/postmortem_automation_draft.md`。本 README 只讲**怎么跑**，
不复述判据 —— 两处冲突以文档为准并立刻回来改这里。

---

## 1. 这是什么

拿到一份 `.vmcore`（8 GiB 级）之后，把事实挖出来、写成可复核的报告：

| 阶段 | 干什么 | 现状 |
|---|---|---|
| 0 | 自证：是不是我们的转储、完不完整、**配的 kernel.elf 对不对** | ✅ `pm-dump` + `stage_0.py` |
| 2 | 谁吹的哨：bbs 遗言 / 哨核 / 逐核槽位 | ✅ `pm-dump` + `stage_2.py` |
| 1 | 虚拟视角：用 note 的 kintervals 建稀疏 core 给 gdb | ✅ `stage_1.py` + `pm-mkcore.py` |
| 3 | 线程与栈：阶段判据、A/C 两路枚举、栈体检 | ✅ A+C（`stage_3.py`）；B 路（任务树）未支持 |
| 4 | PT：先 triage 再按需全解 | ✅ triage + 包级全解（`stage_4.py` + `pm-pt`） |

设计边界（为什么不做一个大程序）：文档 §2。一句话——依赖面不重叠，
"只想看遗言"不该被迫装 libipt。

---

## 2. 构建

只依赖内核树里的 ABI 头（`src/include/abi/`），不依赖根工程：

```sh
cmake -S dev_tools/postmortem -B build-postmortem
cmake --build build-postmortem
```

`run.sh` 在缺二进制时会自动做一次（`--no-build` 可关掉）。

---

## 3. 用法

```sh
# 最小：只判"这是不是我们的转储、完不完整"
./dev_tools/postmortem/run.sh /path/to/dump.vmcore

# 带上候选 kernel.elf：做镜像身份对账（§4 的 2×2）
./dev_tools/postmortem/run.sh /path/to/dump.vmcore --elf kernel.elf

# 镜像不符但仍要看符号化结论（报告打水印）
./dev_tools/postmortem/run.sh dump.vmcore --elf other.elf --allow-mismatch

# 指定产物目录 / 只看某个阶段
./dev_tools/postmortem/run.sh dump.vmcore --out out/mydump --stage 0
```

stage 1/3/4 都要符号地址（gate B）：`kspace_up_half`、`g_each_cpu_sched_cmplx`、
`g_pt_capable`……镜像没验明时，按错 elf 的符号读内存只会得到"像模像样的错现场"。
所以默认拒跑；`--allow-mismatch` 放行但**每条结论打水印**（`watermark` 字段 +
报告理由行），口径与 stage 0 的 gate B 一致：

```sh
# 镜像不同的 dump 仍想要 core：打水印放行
./dev_tools/postmortem/run.sh dump.vmcore --elf other.elf --allow-mismatch
gdb kernel.elf out/<stem>/core.virtual
```

注意：SparrowOS 转储里**没有 NT_PRSTATUS**（寄存器在 GS 复合体 / panic 槽位里，
不在 ELF note 里），所以 gdb 会警告 "Couldn't find general-purpose registers"。
读内存、反汇编、按符号查全局都正常；`$rip` 这类要等 stage 3 把槽位上下文
合成进去（后续）。

产物布局（每份 dump 一个目录，可 diff、可复跑）：

```
out/<dump-stem>/
  meta.json       输入指纹 + 完整命令行（复跑第一现场）
  facts.json      pm-dump 写出的唯一机器可读事实源
  stages/*.json   各阶段结论（ok / partial / failed + 理由）
  report.md       骨架 + 事实 + 判据；**结论区留空由人填**
```

退出码：`0` = 报告已生成（结论在 JSON/MD 里，不在退出码里）；
`2` = 用法 / IO / 构建失败。

---

## 4. 直接调 `pm-dump`

`run.sh` 是薄壳；调试工具本身时直接调它：

```sh
build-postmortem/pm-dump dump.vmcore --elf kernel.elf --json facts.json
```

`facts.json` 的形状见 `facts.schema.json`（`schema_version` 在顶层；
**只增不改**，新字段尾部追加）。

`--elf` 做了什么：

1. 从候选 elf 的 `PT_NOTE` 读 `NT_GNU_BUILD_ID`；
2. 按 init phase_3a 的**同一取段规则**（`.text` 前缀 / 其余精确）对四段
   源字节算 FNV-1a 64；
3. 与 note 里的 `kernel_id` 对账；v1 老 dump（note 176 B，无身份字段）
   退化为"用 dump 里的字节现算再比"（`verdict_source = content`）。

判读矩阵（文档 §4.2）落在 `identity.verdict`：`same_file` / `same_code` /
`tampered` / `different` / `unknown`。

### stage 4：triage + 包级全解

triage 不需要 libipt（只是读内存里的 blackbox/ctl），直接跑：

```sh
python3 -m json.tool out/<stem>/stages/stage4.json     # 开没开、环在哪、CTL 配了什么
```

全解要 **libipt** —— 它不在 pacman / AUR 里，得自己构建（源码：Intel 的
`libipt`，BSD-3-Clause）。**构建目录的绝对路径不进本仓**（宪法 §7.8 机器事实），
配置时临时指过去：

```sh
cmake -S /path/to/libipt -B /path/to/libipt/build      # 自己的位置，别写进仓库
cmake -S dev_tools/postmortem -B build-postmortem -DLIBIPT_ROOT=/path/to/libipt/build
cmake --build build-postmortem
```

产出：

```
out/<stem>/pt/
  ring<cpu>.tsv      idx / off / kind / ip / tsc / mtc / cr3 / cpu
  symbols.tsv        ip → 函数名 + file:line（addr2line 批量，一次进程）
  summary.json       每环的包数 / IP 数 / PSB 数 / OVF 数 / TSC 首尾 / 错误
```

**范围边界**：只做**包级**（TIP/FUP/TNT/PIP/TSC/MTC…），不做指令级重建 ——
后者要 x86 解码器，是另一件事。所以它回答"panic 附近在哪些地址之间跳"，
不回答"从入口到 panic 走了哪条指令序列"。

---

## 5. 自测（合成一份"完美匹配"的转储）

真机 dump 的 kernel.elf 经常已经丢了，而 stage 2/3 的符号路径**只有镜像匹配时才该跑**。
没有匹配样本，这条路就永远没被验证过。`selftest.py` 拿真实 `kernel.elf` 合成一份
最小转储（note v2 + 真实段字节 + 一页 bbs + 4 个槽位），跑完整链路并断言判读：

```sh
cmake -S dev_tools/postmortem -B build-postmortem && cmake --build build-postmortem
python3 dev_tools/postmortem/selftest.py            # --keep 保留中间产物
```

它验证的是：身份 `same_file` → gate B 放行 → bbs 找到 → 槽位读出 → 恰好 1 个
FILLED / 1 个 GATED / 1 个败犬、赢家 pid 与 `g_panic_owner-1` 一致。

---

## 6. 不做什么

- ❌ 自动下因果结论（报告里结论区是空表头）。
- ❌ 把"身份未知"当失败 —— 那是老 dump 的正常路径，gate A 照跑。
- ❌ 改转储（全程只读）。
- ❌ 用"扫 magic + 硬编码偏移"找结构体 —— 一律 include `abi/` 头。
