# e1000e I219 TX 路径 · 执行看板 — draft

> 状态：**PM 工作板，不是契约**。需求与设计以
> `e1000e_i219_tx_path_plan_draft.md` 为准。
> 建立 2026-11-26。每跳完成后更新本表（历史细节在 git log / commit message）。

---

## 1. 跳次与状态

| 跳 | 范围 | 代码 | TCG | 真机 | 状态 | commit |
|---|---|---|---|---|---|---|
| H0 | 门禁后移 + `attach_readonly` + `e1000e phy` 只读报告 | ✅ | ✅ `status=OK` | ✅ PASS | **完成** | `ab48e38` + `7c86e32` |
| H1 | `family_ops` 接口 + 共用 MDIC + 82574 profile | ✅ | ✅ `status=OK` | 可选 | **完成** | `ea9785c` + `aad3824` |
| H1.5 | kshell 不阻塞：作业表 + 命令启动即返回 + 前端有界等待 | ✅ | ✅ `RESULT=OK` | 建议 | **完成** | `9aabd3f` + `bddf49a` |
| H2a | PCH profile 只读：HV 地址规则 + `e1000e phy` 走 profile（addr 2 复核） | ✅ | ✅ `status=OK` | ✅ PASS | **完成** | `02be8f1` + `a9d64f2` |
| H2b | PCH 写路径：prepare（gate/ULP/SWFLAG/K1/SMBus/LANPHYPC）+ reset + 82577 | ✅ | ✅ `status=OK` | ✅ 功能 PASS（link 10M 抖动） | **完成（含 H2c 遗留）** | `4f0650c` + `ab91e15` |
| H2b.1 | 长等待改 `kthread_sleep` + 步骤 enter 日志 | ✅ | ✅ `status=OK` | ✅ PASS | **完成** | `d2c8e32` |
| H2c | PCH post-link workaround + link 稳定等待（目标 1000M） | ✅ | ✅ `stable=yes` | ⚠ 仍 10M | **完成（未达 1000M）** | `6d9f5a5` |
| H2d | link 等待优先 1000M（20s，读对端 STAT1000） | ✅ | ✅ `partner 1000=full` / `stable=yes` | ⚠ 仍 10M（stat1000=0 误判） | **完成（未达 1000M）** | `4995bc1` |
| H2d.1 | stat1000=0 视为未知 + LPA_1000FULL=0x0800 | ✅ | ✅ `partner 1000=full` | ⚠ 20s 仍 10M（1G 我方未见） | **完成（未达 1000M，1G 另开）** | `5433f76` |
| H3 | hello 帧（25B/0x88B5）+ 日志契约 + 脚本 + 实机闭环 | ✅ | ✅ 3 条 sent / 正则全匹配 | ✅ **PASS**（3/3 帧，13 项对账全过） | **完成** | `b5e154d` + `61769f5` |
| H3.1 | TX 压测：64B×1000 / 1500B×1000（分块按 free_slots） | ✅ | ✅ 两组 1000/1000、blocks=4 | ✅ PASS（对端 999/1000，见 §20） | **完成（丢帧归因待 H3.1.1）** | `dc7c5e4` |
| H3.1.1 | burst 每帧独立缓冲 + 32bit seq，丢帧可归因 | ✅ | ✅ `seq=1..1000 stride=64/1500` | **待上机** | **代码完成，等实机** | `51d6bfe` |

图例：TCG = stock QEMU 82574L 回归；真机 = PSLaptop I219（设计方执行）。

---

## 2. 每跳门禁（缺一条不算完成）

1. **构建**：`scripts/build_image.sh`（g++ / `build-gcc/`）零错误。
2. **TCG**：`Tools/kshell-ci/run-script.sh --nic e1000e` → `##SCRIPT_DONE##`
   且 `status=OK`、failed/unknown/parse_err 全 0。
3. **PM 复核**：diff 只含本跳范围；无 `-Wno-*`、无 libc、无跨跳混入。
4. **提交**：一个逻辑变更一个 commit，message 写 what/why + 引用计划节。
5. **真机**（标注“必须”的跳）：设计方上机；PM 从
   `/mnt/sparrowOS_logs/sparrowOS_logs/kshell_log_<salt>.txt` 打捞并判定。

---

## 3. 真机协作协议

1. PM 给出「上机卡」：部署命令、要观察的行、预期与失败特征。
2. 设计方负责构建部署 + 启动进 SparrowOS（GRUB 另开 session）。
3. 机器跑完脚本自行 `log flush` + reset；设计方通知 PM。
4. PM 打捞 `/mnt/sparrowOS_logs/sparrowOS_logs/` 下最新 `kshell_log_*`：
   - 抽取 `e1000e` 行；
   - 判定 PASS/FAIL/INCONCLUSIVE；
   - 机器事实与原始日志引用写入 `real_mechain_test`（kernel 仓不收）。

---

## 4. H0 实机结论（2026-11-26）

- 判定：**PASS（取证目标全部达成）**。
- 报告与原始日志：`real_mechain_test/logs/20261126-1844_pslaptop_h0_phy_probe.md`
  + `logs/raw/20261126-1844_pslaptop_h0/`（机器读数只在 test 仓）。
- 关键结论（不含机器原始值）：
  1. MAC 侧与 MDIC 通道正常；RAR0 是合法单播且与预期一致；
  2. **PHY 在 addr 1 上不可见**：MDIC 事务 `ready=1 err=0 echo=ok`，但
     PHY ID/BMCR/BMSR 全 0。**注意**：H0 用 addr 1；Linux PCH 的 page 0
     （IEEE 0..15）在 **addr 2**。全 0 不等于 PHY 停摆，H2 必须按 addr 2
     复核（详见 briefing §1.1 与 test 仓 H0 报告 §3.1）；
  3. ME 未接管（`FW_VALID=0`），PHY 复位未被禁（`RSPCIPHY=1`）；
  4. `GATE_PHY_CFG=1`、`SWFLAG=0`（正常）；PHY 侧 `FORCE_SMBUS` 待 HV 分页；
  5. 实机 `TIPG` 证实 `IPGR2=9`，H3 的“PCH 只改 IPGT”必要；
  6. `located → offline` 守卫生效，未写 MAC 寄存器。
- 预期噪声全部出现（`probe failed`、`tx`/`txhold` 失败、脚本 `status=FAIL`），
  日志完整落盘并 reset 回 Linux。

## 5. H1/H1.5 结论与下一跳

- H1.5 完成（`9aabd3f` + `bddf49a`）：命令启动即返回、前端有界等待、
  作业日志经 `status` 收割；故障注入下 shell 仍可 `status/kglog/log flush`。
- **H2 拆成 H2a/H2b**：H2a 只做 PCH 的 HV 只读地址规则（page 0 → addr 2），
  先上机复核 PHY 是否其实可达；H2b 才写 ULP/SMBus/LANPHYPC/K1。


- H1 完成（`ea9785c` + `aad3824`）：TCG 上 `phyrd 0 2=0x0141`、
  `online=tx_ready`、`tx/txhold` 全过；link 有界轮询 500 ms 落定
  `state=up speed=1000`。
- H1.5（不阻塞作业模型）只跑 TCG；H2 起需要再次上机。
- H2 上机卡将在 H1.5 出关后给出。

---

## 6. H2a 上机卡（只读复核 PHY 地址）

**代码**：`02be8f1` + `a9d64f2`；TCG（82574）`status=OK`。

- 部署：`cd /home/PS/PS_git/OS_pj_uefi && ./installandtestonthismechain.sh`
- 启动：按既有流程（GRUB 另开 session）。
- **看 `[e1000e] phy` 行**（现在 page 0 走 **addr 2**）：
  - 若 `id=0x015400aX`（高 24 位 `0x015400`）→ **PHY 一直可达**，
    H2b 只需按 Linux 顺序补 gate/ULP/SWFLAG/K1；
  - 若仍 `id=0x00000000` → 才走 SMBus 解绑 / LANPHYPC。
- 同时看：
  - `phyrd: page=0 reg=2 => 0x0154`（可达时）；
  - `pch: swflag acquire failed ...` 是否出现（出现 = 固件/ME 占着 SWFLAG，
    这是 H2b 的重要输入）；
  - `pch: prepare not implemented (H2a read-only)` —— **预期**，H2a 不写 PHY；
  - `online` 会先 quiesce 再在 prepare 停下，脚本最终 `status=FAIL` 是预期。
- LpVice 常驻捕获这轮**不应看到帧**（没有 TX）。
- 测完通知 PM，PM 打捞 `/mnt/sparrowOS_logs/sparrowOS_logs/` 最新
  `kshell_log_<salt>.txt`，并可选 `install_spdb_rx.sh harvest` 确认 0 帧。

---

## 7. H2a 实机结论（2026-11-26）

- 判定：**PASS**。H0 的“PHY 不可达”确认是 addr 1 读错地址；
  **PHY 在 addr 2 可达**，ID 属 I217 家族（具体值见 test 仓报告）。
- 现场：无 ME 接管、SWFLAG 空闲、MAC 未强制 SMBus、PHY 未掉电（PDOWN=0）。
- 唯一遗留：**link 未起**（`BMSR.LSTATUS=0` / `STATUS.LU=0`），H2b 的
  `copper_setup` 负责。
- 报告与原始日志：`real_mechain_test/logs/20261126-1957_pslaptop_h2a_phy_addr2.md`。
- H2b 实机验收在“online 成功”之外增加：`link state=up speed=1000 fd=1`，
  且脚本 `e1000e tx` 的三帧应被 LpVice 常驻捕获归类为 `txlab`。

---

## 8. H2b 上机卡（PCH 写路径 + link）

**代码**：`4f0650c` + `ab91e15`；TCG（82574）`status=OK`。

- 部署：`cd /home/PS/PS_git/OS_pj_uefi && ./installandtestonthismechain.sh`
- 启动：按既有流程（GRUB 另开 session）。
- **预期 `[e1000e] pch:` 行**（新）：
  - `gate ok`
  - `ulp ok`（若 `ulp warn`：CV_SMB_CTRL 读失败，不致命，继续看后续）
  - `k1 ok|warn`
  - `accessible ok`（若 `forced-smbus` / `lanphypc` 也正常；`accessible failed`
    才是真问题，会带 FWSM/CTRL_EXT）
  - `reset ok`；`LAN_INIT_DONE timeout (continuing)` 只算 WARNING
- **PHY 段**：`phy: id=0x015400aX`、`power-up ok`、`autoneg started`、
  `link state=up speed=1000 fd=1 waited_ms=...`。
- **作业**：`job: start id=1 kind=online` → `job: done`；随后 `tx`/`txhold`
  各一轮，`tx: wait OK`、`txhold ... blocked=1 woke=1`。
- 脚本最终应 `status=OK`（所有作业成功、`status` 传播 0）。
- **LpVice 侧验收**（比内核日志更硬）：
  ```sh
  cd real_mechain_test
  scripts/install_spdb_rx.sh harvest --since '30 minutes ago' --ethertype 0x88b5
  ```
  预期 `txlab` 3 帧：60B、EtherType `0x88b5`、src 是测试帧的
  `02:00:5e:00:53:01`（H3 才换成 RAR0/hello）。
  `summary.txt` 应显示 3 帧、长度 60B、ethertype 0x88b5。
- 失败特征：
  - `accessible failed` → 记录 FWSM/CTRL_EXT，H2b 之后单独排；
  - `link state=down`（3 s 超时）→ 先看 LpVice 侧 carrier/ethtool；
    TX 的 DD 可能仍成功但帧不上线，所以以 `txlab` 是否收到为准；
  - `copper_setup failed` → 停在该步，记录 page/reg。

---

## 9. H2b 实机故障（2026-11-26 20:07）

- 现象：`job: start online` 后无任何 `pch:` 行；>5 s 未复位；caps lock LED
  不动；无 panic；LpVice 0 帧。
- 判断：**优先怀疑 worker 忙等饿死 BSP**（link 轮询 3 s + LAN_INIT 0.3 s +
  ULP/LANPHYPC 等），不是死锁；日志停在 job start 不代表卡在开头——worker
  的 pch 日志要等 30 s 超时后的 `status` 才会 drain 落盘。
- 处置：H2b.1 把 ≥1 ms 等待改为 `kthread_sleep`，加步骤 enter 日志；
  复测至少等 35 s 再断电。
- 报告：`real_mechain_test/logs/20261126-2007_pslaptop_h2b_hang.md`。

---

## 10. H2b 实机结论（2026-11-26 20:16）

- **功能 PASS**：online 成功，tx 3 帧 + txhold 4 帧，MSI 唤醒正常；
  LpVice 收到 **7 帧 60B / 0x88b5**（src 为测试帧的 02:00:5e:...）。
  这是首次在实体机确认 e1000e TX 帧到达对端。
- **遗留**：本侧 speed=10；LpVice r8169 日志显示 10M/1G 反复抖动。
  判断缺 PCH post-link workaround（K1_CLK_REQ / PLL clock gate 等）。
- 20:07 的“无响应”同代码本次跑完 → 更像忙等饿死调度 + 提前断电，
  不是永久死锁；H2b.1 的 sleep 改动保留。
- 报告：`real_mechain_test/logs/20261126-2016_pslaptop_h2b_tx_ok.md`。
- 下一步 H2c：稳态 1000M，再进 H3 hello。

---

## 11. H2c 上机卡（稳态 1000M + H2b.1 可响应性）

**代码**：`d2c8e32`（H2b.1 sleep/enter 日志）+ `6d9f5a5`（H2c）。
TCG：`link state=up speed=1000 fd=1`、`stable=yes samples=8 waited_ms=715`。

- 部署：`cd /home/PS/PS_git/OS_pj_uefi && ./installandtestonthismechain.sh`
- 启动：按既有流程。
- **先验证 H2b.1**：日志里应出现 `online_body: enter` / `phy: prepare begin` /
  `pch: enter gate` 等 begin 行；作业期间 caps lock 应能切换（或至少系统
  不冻结）。
- **再验证 H2c**：
  - `phy: link-up workaround applied speed=1000 fd=1`；
  - `phy: link state=up speed=1000 fd=1 waited_ms=...`；
  - `link: stable=yes samples=... waited_ms=...`（<8 s）。
- LpVice 侧：`sudo journalctl -k --since ... | grep r8169` 应看到
  `Link is Up - 1Gbps/Full` 并保持；harvest 应收 7 帧 60B/0x88b5。
- 若仍抖动：看 `stable=no` 与最后的 speed；下一步查 EEE/LPI
  （Linux `e1000_set_eee_pchlan`）与 downshift。
- 复测要求：即使无响应，至少等 **35 s** 再断电（30 s 前端等待 + status drain
  会把最后一条 `enter` 行落盘）。

---

## 12. H2c 实机结论（2026-11-26 20:27）

- **H2b.1 PASS**：begin 行齐全；作业完成、无冻结、正常复位。长等待改
  `kthread_sleep` 的方向正确。
- **H2c 步骤全过**：kglog 里 gate/ULP/swflag/k1/accessible/reset/cfg/
  post-k1/copper 全 ok；文本日志缺 pch 行是 kglog 抢 drain 游标，不是丢日志。
- **link 仍 10M**：本侧 autoneg 落 10M、stable=yes 1.9 s；对端 r8169 在
  **11 s 后**才出现 1G。8 s 等待早已结束，1000M 的 workaround 没机会应用。
- 帧：本次 7 帧 60B/0x88b5（10M 窗口）。
- 下一步 H2d：优先 1000M、最长 20 s、读 `MII_STAT1000` 判断对端能力；
  1G 出现后应用 K1_CLK_REQ/PLL 并观察是否站住。
- 报告：`real_mechain_test/logs/20261126-2027_pslaptop_h2c.md`。

---

## 13. H2d 上机卡（最后一次 link 调优；不成也进 H3）

**代码**：`4995bc1`（含 H2b.1/H2c）。TCG 1000 分支：
`partner 1000=full`、`speed=1000`、`stable=yes samples=15 waited_ms=1415`。

- 部署：`cd /home/PS/PS_git/OS_pj_uefi && ./installandtestonthismechain.sh`
- 启动后看：
  - `phy: partner 1000=full (stat1000=0x....)`；
  - `phy: link-up workaround applied speed=1000 fd=1`；
  - `phy: link state=up speed=1000 fd=1 waited_ms=... (11000~15000 都可能)`；
  - `link: stable=yes samples=... waited_ms=...`。
- 对端：`sudo journalctl -k --since ... | grep r8169` 应在运行窗口保持
  `1Gbps/Full`，不再 10M/1G 反复。
- 帧：`install_spdb_rx.sh harvest --since '30 minutes ago' --ethertype 0x88b5`
  应收 7 帧 60B（这次在 1G 下）。
- 20 s 等待的代价：若对端始终 10M，online job 会跑满 20 s；前端等待 30 s，
  仍在窗口内。**若看起来“没动静”，等满 35 s 再断电**。
- 失败判读：
  - `partner1000=full` + `stable=no` + 反复 10M/1G → 1G 本身不稳，
    下一步查 downshift/PHY 发射参数；**不再阻塞 H3**；
  - `stat1000` 不含 0x0400 → 对端没通告 1000，回到 10M，属链路/对端问题；
  - `pch:` 行仍只在 `kglog.bin`（文本日志被 kglog 抢游标），需要时读 kglog。
- **PM 决定**：这次若仍拿不到稳定 1G，就按 10M 进 H3（hello 验收不依赖 1G），
  1G 作为独立性能项另开。

---

## 14. H2d 实机结论（2026-11-26 20:33）

- `partner 1000=none (stat1000=0x0000)` → 走 3 样本分支，1.9 s 退出；
  对端 r8169 在 20:33:12/33 等窗口出现 1G，我们已提前退出。
- 本次 7 帧仍在 10M 窗口（20:33:22）。
- 根因：10M 时 `MII_STAT1000` 的 LPA 位尚未生效，读到 0 不能判“不支持 1000”；
  且 `LPA_1000FULL=0x0800`（0x0400 是 half）。
- H2d.1：0/读失败视为未知，等满 20 s；1000 位用 `0x0800|0x0400`。
- 若 H2d.1 仍拿不到稳定 1G，按 PM 决定转 H3（10M 足够 hello），1G 另开。
- 报告：`real_mechain_test/logs/20261126-2033_pslaptop_h2d.md`。

---

## 15. H2d.1 上机卡（最后一次 1G 尝试）

**代码**：`5433f76`（含 H2d/H2c/H2b.1）。TCG：`partner 1000=full`、
`speed=1000`、`stable=yes 1422ms`。

- 部署：`cd /home/PS/PS_git/OS_pj_uefi && ./installandtestonthismechain.sh`
- 启动后看（顺序可能变）：
  - `phy: partner 1000=unknown (stat1000=0x0000 rc=0)` —— 10M 时正常；
  - 1G 窗口出现时应变成 `partner 1000=full`；
  - `phy: link-up workaround applied speed=1000 fd=1`；
  - `link: stable=yes`（1G 连续 1 s）或 `stable=no`（20 s 内没站住）。
- 对端 r8169：`Link is Up - 1Gbps/Full` 是否能保持 >1 s。
- 帧：harvest `--ethertype 0x88b5`，7 帧；看 summary 的时间戳是否落在 1G 窗口。
- **兜底（PM 已定）**：若 `stable=no`，不再调 link，直接进 H3（10M 足够
  hello），1G 另开性能项。
- 复测纪律：20 s 等待 + 30 s 前端窗口，**至少等 35 s** 再断电。
---

## 16. H2d.1 实机结论（2026-11-26 21:01）：10M 定格，按 10M 进 H3

- **link**：`up / 10M / full`、`waited_ms=20079`、`samples=201`、
  `partner1000=unknown`（`stat1000=0x0000` rc=0 全程不变）、`stable=no`。
  201 次采样里 `(speed,fd)` 一次未变 → 我方 20 s 内**从未**看到 1000。
- **时间线重算（2026-11-26 晚修正）**：`kshell_log` 里作业环行的 `[ms]` 是
  **drain 时间**，不是产生时间。用 pcap 帧时间 + 脚本周实时行重算
  （boot ≈ 21:00:54）：online 21:01:09.8 → 等待窗口 21:01:09.8–21:01:30.2；
  对端 1G 出现在 **21:01:05（online 之前，开机残留）** 与 **21:01:41
  （offline/重启之后，Linux 接管）**，窗口内对端**全程 10M**。
  ⇒ 此前「两边矛盾、master/slave 未同步」的判读**作废**。真正结论：
  **我方从未协商到 1G**，且 1G 在「我方不驱动 PHY」时一直存在。
- **帧**：tx 3 + txhold 4，`frames=7/7`、`irqs=2`、`reclaimed=7`；
  LpVice 收到 7 帧 60B `0x88b5`（21:01:30，10M 窗口）。
- **panic**：20:38 的 `#GP` **未复现**。两次 kernel.elf（`5433f76`）与脚本
  完全相同，唯一差异是 panic.elf 堆扩容 → 判定为布局/时序敏感的间歇故障，
  **未修复、只是被掩盖**。`panic_dump=1` 但目标卷 `5c9c74b8-…` 没挂上
  （kshell 用的是 `5572e3f9-…`），所以没有 RIP/vmcore。下次复现必须抓屏
  （`log.uart=1`）或让 panic 转储落到存在的卷。
- **PM 决定落地**：不再调 link，**以 10M 进 H3**（hello 验收不依赖 1G）。
- **1G 独立项**（不阻塞 H3）：候选根因按优先级为
  ① 漏了 `post_phy_reset`/`hv_phy_workarounds` 的收尾（`I82577_MSE_THRESHOLD=0x0034`、
  `k1_gig_workaround_hv(link=true)`、`BM_PORT_GEN_CFG`、NVM 的 `sw_lcd_config`/
  `oem_bits_config`——本阶段完全没读 NVM），叠加我们显式开的 downshift 与
  无 LSC 复核；② `advertise`/`CTRL1000` 是否真的落到铜口。
  一次只读取证（H2e）即可分开：`MII_ADVERTISE(4)`/`MII_LPA(5)`/`MII_CTRL1000(9)`/
  `MII_STAT1000(10)` + `I82577_PHY_STATUS_2(26)`（`0x0200`=1000Mbps，独立于
  MAC STATUS）+ EMI `I82577_MSE_THRESHOLD(0x0887)` + `I82577_CFG(22)`。
- 报告：`real_mechain_test/logs/20261126-2101_pslaptop_h2d1.md`、
  `real_mechain_test/logs/20261126-2038_pslaptop_h2d1_panic.md`。
---

## 17. H3 代码完成与上机卡（hello 25B / 0x88B5）

**代码**：`b5e154d`（TIPG 按家族分流）+ `61769f5`（hello）。
TCG：`status=OK`，`controller ready, src MAC 52:54:00:12:34:56`，
3 条 `tx_hello: sent 25B ... payload="Hello,World" ... frames_sent=1, cycle 1/3..3/3`，
`batches 5/5`、`frames 10/10`、`reclaimed=10`、`free_slots` 回收回 255。
LpVice 侧三条正则（`RE_SENT`/`RE_READY`/`RE_CYCLE`）当场验证全匹配，
`len == 14 + len("Hello,World") == 25`。

- 部署：`cd /home/PS/PS_git/OS_pj_uefi && ./installandtestonthismechain.sh`
- **先武装接收端**（先武装、后冷启动）：LpVice 上
  `spdb-hello-arm`（3 帧 / 900 s）或常驻 `install_spdb_rx.sh`。
- 启动后看：
  - `controller ready, src MAC <RAR0>`；
  - `hello: link state=up speed=10 fd=1`（10M 不影响 hello 验收）；
  - 3 条 `tx_hello: sent 25B dst=ff:ff:ff:ff:ff:ff src=<RAR0> ethertype=0x88b5 payload="Hello,World" (DD observed, frames_sent=1, cycle N/3)`；
  - `job: done id=4 kind=hello rc=0`。
- 对账：`spdb-hello-recv --replay <pcap> --log <kshell_log>` 期望
  src/payload/长度/ethertype 四项全 PASS；线上帧 60B（PSP 补齐），
  25B 前缀逐字节为契约。
- 观测项（不阻塞）：TCG 的 `irq:` 行出现 `unhandled=5`（每次 TX 完成
  带一个非 TXDW 的 ICR 位，被 `IMC` 摘掉）。实机要盯这一项是否为 0；
  若实机也出现，说明有 LSC/其它原因被永久 mask，需在 ISR 日志里补
  `unhandled_mask=0x%08x` 再定性（另立小跳，不塞进 H3）。
- `TIPG` 现在 PCH 不再整写：实机应保持 `IPGR2=9`（`e1000e regs` 可验），
  82574 仍是 `0x00602008`。
---

## 18. H3 实机结论（2026-11-26 21:20）：PASS

- **3 轮 hello 全部到达**：LpVice 在 `21:20:38.96` 收到 3 帧 60B
  （PSP 补齐 35B，逻辑 25B），载荷前缀 `Hello,World`，
  `src` = RAR0，`ethertype=0x88b5`；两侧对账 **13 pass / 0 fail**。
- 驱动侧：`controller ready, src MAC ...`、3 条 `tx_hello: sent 25B ... cycle N/3`、
  `job done rc=0`。
- **`unhandled=0`**（实机）→ TCG 里那个「每次 TX 完成多一个 ICR 位」确认是
  QEMU 模型行为，观测项关闭。
- 中断/环：5 批 5 次唤醒（`blocks=5 wakeups=5 races=0`）、`frames=10/10`、
  `reclaimed=10`、`bad_status=0`、`rejected_no_room=0`。
- link 仍在 10M 窗口内（对端 21:20:20 10M → 21:20:39 Down → 21:20:50 1G），
  与 §16 的修正结论一致。
- 报告：`real_mechain_test/logs/20261126-2120_pslaptop_h3_hello.md`。
- 下一跳：**H3.1 压测**（64B×1000 / 1500B×1000，分块按 `free_slots`）。
---

## 19. H3.1 代码完成与上机卡（66B/1500B × 1000 压测）

**代码**：`dc7c5e4` —— `e1000e burst <len> <n>`（默认 64/1000，n 上限 4096）。
分块**只用现场 `tx_free_slots()`**（已扣留空槽），1000 帧在 256 环上自然切成
`255+255+255+235` 四块；数组容量 256 只做兜底 clamp，不参与准入。
每累计 256 帧一条 progress，收尾一条固定格式 `burst: done ...`。

TCG（`--tag h31`）：

```
burst: done len=64   n=1000 blocks=4 frames=1000/1000 irqs=4 elapsed_ms=0
burst: batches=4/4  reclaimed=1010 free_slots=255
burst: done len=1500 n=1000 blocks=4 frames=1000/1000 irqs=4 elapsed_ms=0
burst: batches=4/4  reclaimed=2010 free_slots=255
status: tx free_slots=255 batches=13/13 frames=2010/2010 reclaimed=2010
reject: not_ready=0 no_room=0 bad_len=0 bad_arg=0 bad_status=0 stuck=0
```

> TCG 的 `elapsed_ms=0` 是虚拟时钟只走了几百 µs，`fps` 由微秒外推、**不代表吞吐**；
> 实机才有效。

- 部署：`cd /home/PS/PS_git/OS_pj_uefi && ./installandtestonthismechain.sh`
- 脚本已自动包含（hello 之后、offline 之前）：
  `e1000e burst 64 1000` → `status` → `kglog` → `log flush`，然后
  `e1000e burst 1500 1000` → 同样收尾。一次启动跑完全套。
- 实机预期：
  - 10M 下 `64×1000` ≈ 0.5–1 s；`1500×1000` ≈ **12–13 s**；
  - 两组都应是 `frames=1000/1000 blocks=4`，`reclaimed` 累计 +1000；
  - 每组后的 `status` 应显示 `free_slots=255`、`reject ... 全 0`。
- **等待上限**：脚本前端默认 `kshell.script.job_wait_ms=30000`。若 1500B 组
  因 10M + 链路抖动超过 30 s，`status` 会看到 `pending` 并判 FAIL —— 那是
  前端有界等待生效，**不是驱动 bug**；届时显式调大该键，不要改驱动。
- LpVice 侧：`spdb_pcap_analyze.py` 看两组窗口的帧数/长度；burst 帧沿用的是
  tx 测试帧内容（src `02:00:5e:…`、payload `NOPQRSTUVWXYZ[]`），与 hello 帧
  （src=RAR0、payload `Hello,World`）在分类工具里分属 `txlab` / `hello` 两类。
- 若 `burst: free_slots=0 (stuck)`：说明回收没跟上（DD 未回），看 `tx_stuck_polls`
  与 `bad_status`，按硬件挂死处理，不要改成忙等重试。
---

## 20. H3.1 实机结论（2026-11-26 21:29）：线速达标，1 帧差异待归因

- 驱动：`64×1000` → `blocks=4 frames=1000/1000 elapsed_ms=57 fps=17328`；
  `1500×1000` → `blocks=4 frames=1000/1000 elapsed_ms=1219 fps=820`；
  `batches 13/13`、`reclaimed=2010`、`free_slots` 回 255、`reject` 全 0、
  `bad_status=0`、`irqs=13 entries=13`、`unhandled=0`。
- 分块实测 `255+255+255+235`——**准入判据（free_slots 已扣留空槽）成立**，
  没有一次 `rejected_no_room`。
- 对端线速：64B 组 1000/1000（13.7k fps、约 9.6 Mbit/s）；
  1500B 组 **999/1000**（817 fps、9.97 Mbit/s ≈ 10M 上限）。
- **1 帧差异**：驱动侧 DD 全到，对端 pcap 少一帧 1500B；帧内容无序号且
  一批共享同一 DMA 缓冲，无法区分「MAC→线缆丢」与「对端 RX/capture 丢」。
  对端 `rx_missed/errors` 是累计值无基线，不能归因。
- 下跳 **H3.1.1**：burst 改**每帧独立缓冲**（描述符指向不同物理地址，更接近
  真实发送）+ payload 前 4B 大端 `seq`，收尾行报 `seq=first..last`；
  接收侧小分析器按 seq 报缺失/重复。
- 报告：`real_mechain_test/logs/20261126-2128_pslaptop_h31_burst.md`。
---

## 21. H3.1.1 代码完成与上机卡（丢帧归因）

**代码**：`51d6bfe`。burst 改为**每帧独立缓冲**（描述符指向 `burst_pa + i*len`，
379 KiB 专用 DMA 区，与 tx/hello 的 `g_frame_pa` 互不影响），payload 偏移
14..17 写**大端 32 位 seq**（每轮从 1 起），收尾补
`burst: seq=1..1000 stride=<len>`；`done` 行一字节未改。
`len < 18` 降级 `seq=off`，不拒绝小帧。

TCG：两组仍 `frames=1000/1000 blocks=4`、`free_slots=255`、`reject` 全 0，
`burst: seq=1..1000 stride=64` 与 `stride=1500` 均出现。

**接收侧工具**（`real_mechain_test` 仓 `96a8f2d`）：
`tools/spdb_burst_check.py` —— 按 `frame.len` 分组核对 seq，报缺失区间/
重复/乱序/fps/线速，缺帧时退出码 1。

**上机卡**：

1. 部署 `51d6bfe` 后跑同一脚本（burst 段未改）；
2. harvest：`install_spdb_rx.sh harvest --since '<启动时刻>' --out /tmp/h311_rx`；
3. `tools/spdb_burst_check.py /tmp/h311_rx/*.pcap --len 64 --len 1500`；
4. 判读：
   - `缺 0 重 0` → 上一轮 1500B 的 999 是对端 capture 一次性丢包；
   - **固定缺同一个号** → 先查我们侧（描述符/门铃边界）；
   - 缺随机号 → 更像对端 RX/capture；
   - 缺整段 → 环/回收问题（先看驱动 `bad_status`/`stuck`）。
5. 复测纪律：整套约 15 s 传输 + flush，**至少等 60 s 再断电**。
