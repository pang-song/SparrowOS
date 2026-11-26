# e1000e I219 TX 路径 · 执行看板 — draft

> 状态：**PM 工作板，不是契约**。需求与设计以
> `e1000e_i219_tx_path_plan_draft.md` 为准。
> 建立 2026-11-26。每跳完成后更新本表（历史细节在 git log / commit message）。

---

## 1. 跳次与状态

| 跳 | 范围 | 代码 | TCG | 真机 | 状态 | commit |
|---|---|---|---|---|---|---|
| H0 | 门禁后移 + `attach_readonly` + `e1000e phy` 只读报告 | ✅ | ✅ `status=OK` | **待上机** | **代码完成，等实机** | `ab48e38` + `7c86e32` |
| H1 | `family_ops` 接口 + 共用 MDIC + 82574 profile | — | — | 可选 | 待办 | — |
| H1.5 | kshell 不阻塞：作业表 + 命令启动即返回 + 前端有界等待 | — | — | 建议 | 待办 | — |
| H2 | `family_pch.cpp`：HV/SWFLAG/ULP/SMBus/LANPHYPC/K1/82577 | — | — | **必须** | 待办 | — |
| H3 | hello 帧 + 日志契约 + 脚本 + 实机闭环 | — | — | **必须** | 待办 | — |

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

## 4. 当前上机卡（H0）

**代码**：`ab48e38` + `7c86e32`；TCG（QEMU 82574L）`status=OK`，串口
`phy id=0x01410cb1 ... mdic ready=1 err=0 echo=ok`。

- 部署（设计方执行）：
  `cd /home/PS/PS_git/OS_pj_uefi && ./installandtestonthismechain.sh`
- 启动：由设计方另行处理（GRUB 不在本仓）。
- 观察：日志文件里 `[e1000e] phy` 开头的六行。
- 预期：
  - `phy id=0x015400aX`（I219-V18 / I217 家族；高 24 位应为 `0x015400`，
    低 4 位是 revision，不要求恰好 `a0`）；
  - `mdic ready=1 err=0 echo=ok`；
  - `FWSM` 记录即可（2026-11-02 基线 `0x60000040`，若不同也照抄）；
  - `RAR0=40:c2:ba:4c:cb:64`；
  - `STATUS.LU`、`speed`/`fd` 记录即可（H0 不要求 up）；
  - `CV_SMB_CTRL=n/a`、`FORCE_SMBUS(phy)=n/a` 是预期（HV 分页在 H2）。
- **预期噪声（不是回归）**：
  - `e1000e online` 在家族门禁处失败：`probe failed: phase=located dev=8086:550b`；
  - 随后 `e1000e tx` / `txhold` 失败；
  - 脚本最终 `status=FAIL`（failed>0）仍会 `log flush` + reset。
- 失败特征：`id=read-failed` / `mdic err=1` / `mdic ready=0` /
  PHY ID 为 0 或全 1；此时把六行原样保留，H2 从 SMBus 解绑开始。
- 观测完成后：设计方通知 PM，PM 打捞
  `/mnt/sparrowOS_logs/sparrowOS_logs/kshell_log_<salt>.txt`。
