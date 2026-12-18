# SpDB 以太网前端 · QEMU e1000e 端到端落地计划（PM 工作台账）

> 状态：执行中（2026-12-02）
> 角色：设计方 = 决策；PM = 拆解 / 派活 / 复核 / 集成；subagent = 实现
> 目标：**QEMU（TCG 与 KVM）e1000e 模型上跑通以太网 kshell 前端**
> 上位文档：
> - SUT：`Docs/kshell_v2/SPDB_NET_FRONTEND_DRAFT.md`
> - tester：`Docs/kshell_v2/SPDB_TESTER_TOOLSET_DRAFT.md`

---

## 0. 里程碑与判据

| 里程碑 | 内容 | 判据（必须全绿） |
|---|---|---|
| **M1** | SUT S1–S3 + tester T1–T3，QEMU **TCG** 跑通一轮 | `dev_tools/spdb/e2e/run-qemu-e2e.sh --accel tcg` 退出 0；`spdb-run date` 退出 0；stdout 至少 1 条 `INFO` 记录且正文含年份；stderr 摘要 `status=ok` |
| **M2** | 同一套件在 **KVM** 下 | `--accel kvm` 同上 |
| **M3** | S4/T4：confirm + bye + busy | 危险命令走确认；`exit` 后收 `bye`；忙时回 busy 且 CLI 可重发 |
| **M4** | 清理：S5/T5 | 删测试流；`selftest` 无真 SUT 可跑 |

**M1 之外的都不阻塞 M1。** 任何"顺手重构"先记下来，不进 M1。

---

## 1. 文件所有权（两队不交叉）

| 队 | 独占路径 | 明确不许碰 |
|---|---|---|
| SUT | `src/include/boot/boot_cfg.h`、`src/utils/boot_cfg_core.cpp`、`src/net/**`、`src/kshell_v2/kshell_v2_frontends.cpp`、`src/include/shell/kshell_v2_frontends.h`、`src/arch/x86_64/core_hardwares/e1000e/e1000e_kshell_online.cpp` 的一处只读守卫 | `dev_tools/**`、`Docs/kshell_v2/SPDB_*DRAFT.md` |
| tester | `dev_tools/spdb/**`（全新目录） | `src/**`、`Docs/**` |

- 工作区有**他人未提交改动**：`Docs/SparrowOS_user_call/spawn_thread_process_draft.md`、
  `src/arch/x86_64/boot/kinit.cpp`、`src/init/init_init.cpp`、`src/memory/Makefile`、
  `Docs/r8169/txlab_experiment_draft.md`、`outsbmodules/gnu-efi`。**一律不许碰、不许提交。**
- subagent **不许 `git add` / `git commit` / `git checkout` / `git stash`**；
  改完留在工作区，由 PM 复核后提交。

---

## 2. 冻结接口（两队按这个对齐，不许自行改名）

### 2.1 boot.cfg 新键（SUT 实现）

```ini
kshell.frontend   = 2            # SPDB_NET
spdb.nic.driver   = e1000e       # e1000e / r8169
spdb.tester.mac   = 52:54:00:00:00:02
spdb.handshake_retries    = 5
spdb.handshake_timeout_ms = 1000
```

### 2.2 装配层（SUT 实现）

```cpp
// src/net/netdev_bringup.h
namespace netdev {
net::device* bring_up(const char* driver);   // 扫 PCIe → 构造 → probe → ready 才返回
bool         claimed(const char* driver);    // 前端已占用该驱动实例
}
```

- `e1000e`：枚举 class 02/00 + vendor `0x8086`，取 82574 家族（`0x10D3/0x10F6/0x150C`），
  静态存储 + placement new + `probe()`；`ready()` 为 false → nullptr。
- `r8169`：同构；固件从 initramfs `/firmware/rtl8168h-2.fw` 取（复用现有 `load_fw` 逻辑）。
- 多卡取第一张并记日志。失败原因落 kout（前端只看 nullptr）。

### 2.3 单槽接收（SUT 实现）

```cpp
// src/net/spdb/spdb_rx_slot.h
loc_code_t spdb_rx_slot_start(net::device* dev);
loc_code_t spdb_rx_slot_stop();
bool       spdb_rx_slot_ready();
void       spdb_rx_slot_expect(uint16_t subtype);      // 0xFFFF = 不收
bool       spdb_rx_slot_wait();                        // 阻塞到有帧 / quiesce
bool       spdb_rx_slot_take(spdb_frame_view_t* out);  // 非阻塞；有帧才 true
uint32_t   spdb_rx_slot_take_busy();                   // 读走并清零
void       spdb_rx_slot_finish_cmd();
spdb_rx_slot_stats_t spdb_rx_slot_stats();
```

- **必须有非阻塞 `take`**：握手 / confirm 的超时用「`take` 失败 + `kthread_sleep`」实现
  （`block_if_equal_slot` 没有超时出口）。
- 静态槽 9014 B，不用 `FreePagesAllocator`。

### 2.4 前端工厂（SUT 实现）

```cpp
// src/include/shell/kshell_v2_frontends.h
const kshell_v2_frontend* kshell_v2_spdb_frontend();
```

- 首次调用做一次性构造：校验三键 → `netdev::bring_up` → `ready` → `rx_start` →
  `spdb_rx_slot_start` → `hello` 握手（截止时间轮询）→ 填静态 frontend。
- 成功缓存指针、失败缓存 nullptr；绝不重复 online。
- 选择链：`SPDB_NET` 失败时 **不经过 CI_MAGICBP**：
  `ENV_BARE_METAL → SCREEN`；`ENV_KVM/ENV_TCG → SCRIPT → SCREEN → NONE`。

### 2.5 tester CLI（tester 实现）

```sh
spdbd --link iface:<ifname> [--sock PATH] [--src-mac MAC]        # 实机 / tap
spdbd --link qemu:<host>:<port>        [--sock PATH] [--src-mac MAC]   # daemon connect
spdbd --link qemu-listen:<host>:<port> [--sock PATH] [--src-mac MAC]   # daemon listen（E2E 用）

spdb-run [--sock PATH] [--confirm=yes] [--timeout MS] <cmd...>
spdb-status [--sock PATH] [--json]
spdb-emu ...        # 自测对端
```

- `SPDB_SOCKET` 环境变量选实例；`--sock` 优先。
- `spdb-run` stdout：`LEVEL\tSEQ\tWALL\tBODY`（Tab 分隔）；摘要走 stderr；
  退出码按 tester 草案 §6.4。
- IPC：JSON Lines，最小消息集见 tester 草案 §4.2。

### 2.6 E2E 脚本（tester 队写，PM 复核）

`dev_tools/spdb/e2e/run-qemu-e2e.sh`：

```
--accel tcg|kvm   --timeout 180   --port 34567   --outdir DIR   --keep
```

- 不改 `VMresources/efi_partion.img`，用副本；
- 生成临时 `boot.cfg`（覆盖段见 §3.1）、blob、initramfs、ESP；
- **先起 `spdbd --link qemu-listen:127.0.0.1:$PORT`，等它打印 `LISTENING`，再起 QEMU**；
- 等串口 `##KSH_READY##` 与 `spdb-status` 的 `session=ready`，
  执行 `spdb-run date`，断言退出码 0 + 输出含年份 + `run_end status=ok`；
- 末行：`RESULT=PASS|FAIL ... OUTDIR=...`，失败退出 1。

---

## 3. QEMU 启动参数（照抄 D1 已验证组合）

### 3.1 boot.cfg 覆盖段

```ini
log.uart = 1
log.gop = 0
kshell.frontend = 2
spdb.nic.driver = e1000e
spdb.tester.mac = 52:54:00:00:00:02
spdb.handshake_retries = 5
spdb.handshake_timeout_ms = 1000
```

### 3.2 命令行

```
-bios $VM/OVMF.fd -smp 4 -m 8192 -machine q35,kernel-irqchip=split
-device intel-iommu,intremap=on,caching-mode=on,aw-bits=39,eim=on,device-iotlb=on
-drive file=$OUT/esp.img,format=raw,if=none,id=efi_disk
-device nvme,serial=beefdead,drive=efi_disk
-device e1000e,bus=pcie.0,netdev=net0,mac=52:54:00:12:34:56
-netdev socket,id=net0,connect=127.0.0.1:$PORT
-display none -monitor none -serial file:$OUT/serial.log -no-reboot
```

- TCG：`-cpu max,+x2apic`；KVM：`-enable-kvm -cpu host,+x2apic,+invtsc`
  （KVM 必须 `+invtsc`，否则内核 `tsc_regist()` panic —— D1 已踩过）。
- `spdbd` 侧 `--src-mac 52:54:00:00:00:02`（与 `spdb.tester.mac` 一致）。
- SUT MAC 由 daemon 从 `hello.src` 自动学（= `52:54:00:12:34:56`）。

### 3.3 参考实现

`dev_tools/e1000e-d1/run-d1-qemu.sh` + `dev_tools/e1000e-d1/qemu_tester.py`
（同一套 `-netdev socket`、同样的 4 B 大端长度前缀、同样的 ESP/initramfs 组装）。

---

## 4. M1 验收流程（PM 执行）

1. `git status` 确认只有两队预期文件变化。
2. SUT 构建：`scripts/build_image.sh --initramfs-config "$PWD/configs/initramfs_config.json"`
   零错误；`nm -n build-gcc/kernel.elf | grep -E 'wrmsr_func|_kernel_Init'` 落在 `.text`。
3. tester 构建：`cmake -S dev_tools/spdb -B /tmp/build-spdb && cmake --build /tmp/build-spdb`。
4. `dev_tools/spdb/e2e/run-qemu-e2e.sh --accel tcg` → PASS。
5. 同一命令 `--accel kvm` → PASS。
6. 负例：不启 `spdbd`，`kshell.frontend=2` 启动 → 5 s 后降级（TCG 落 SCRIPT→SCREEN），
   串口仍出现 `##KSH_READY##`、无 `PANIC`。
7. 逐文件 review：接口命名、锁纪律（sink ISR 不分配）、boot.cfg fail-safe、
   零标准库、无 RTTI/异常。

---

## 5. 已知风险（PM 预判）

| 风险 | 处置 |
|---|---|
| e1000e `probe()` 在 QEMU 上失败（MSI/IOAPIC） | 先用 `e1000e online` 在 QEMU 验证（D1 已验证 RX/TX），失败时抓串口日志 |
| 前端工厂阻塞过久导致 boot 卡 | 握手截止 5 s；`probe()` 秒级是预期，可接受 |
| `block_if_equal_slot` 无超时 | slot 提供非阻塞 `take`，前端用 `kthread_sleep` 轮询截止 |
| 两个驱动实例抢同一张卡 | `netdev::claimed()` + `e1000e online/offline` 守卫 |
| 测试帧被 SUT MAC 过滤 | tester TX `dst` 用 `hello.src` 学到的 SUT MAC |
| 9K 帧在 tap/物理口被丢 | E2E 用 socket 后端无 MTU 限制；实机路径单独验 MTU 9000 |
| 双队改同一文件 | §1 所有权表；PM 复核 `git status` |

---

## 6. 进度

| 项 | 状态 |
|---|---|
| 冻结接口 / 计划 | ✅ 本文档 |
| SUT 队（S1–S3） | ✅ `50e4dd8` |
| tester 队（T1–T3 + E2E） | ✅ `cef8026` |
| M1 TCG | ✅ PASS（2026-12-02，PM 独立构建复跑） |
| M2 KVM | ✅ PASS（同日） |
| M3 confirm/bye/busy | ✅ 实机 confirm 两路径通过（2026-12-03）；bye/busy 走 QEMU/emu |
| M4 清理 | 未开始 |

### 6.1 M1/M2 实测记录（2026-12-02）

```
$ BIN_DIR=/tmp/build-spdb-pm dev_tools/spdb/e2e/run-qemu-e2e.sh --accel tcg
RESULT=PASS ACCEL=tcg RECORDS=2
$ BIN_DIR=/tmp/build-spdb-pm dev_tools/spdb/e2e/run-qemu-e2e.sh --accel kvm
RESULT=PASS ACCEL=kvm RECORDS=2

NOTICE  1  2026-12-02T23:46:22.000119  [cmd] date
INFO    2  2026-12-02T23:46:22.000123  date: epoch=1796226382 utc=2026-12-02 15:46:22 ...
stderr: spdb-run: run_seq=1 status=ok records=2/2 frames=1/1 elapsed=0ms

同一会话连跑：date rc=0 / meminfo rc=0 / --strict date rc=0 /
exit rc=0（bye reason=exit(0)，daemon 回 listen）
```


### 6.3 M3 实机（2026-12-03）

PSLaptop（I219，iface 后端）↔ LpVice（RTL8168H）：hello、date/meminfo/
strict、confirm=yes 预授权、非 tty 拒绝（rc=1、0 s）、拒绝后立即 date、
tty 重敲 reset 批准并复位，全部通过；9K 单帧（help 52 条 ~3.5 KB）正常。
过程中修复两个只在实机暴露的 bug：AF_PACKET 必须 O_NONBLOCK（3aae9e8）、
DANGEROUS 小 run 的 run_end 要 hold 到确认后（ad9fef1）。

机器事实、镜像哈希与原始日志在
`../real_mechain_test/docs/spdb_m3_real_20261203.md` 与
`../real_mechain_test/logs/raw/20261203-0010_pslaptop_spdb_m3/`（宪法 §7.8：
kernel 仓不落机器数据）。多帧日志已补测（4 KB 配置 dump → frames=2/2，records 259/259 与 273/273，--strict rc=0）；未覆盖只剩实机 exit/bye（QEMU 已验）。

### 6.2 未覆盖（下一阶段）

- **confirm 全链路**：daemon 侧只有 `spdb-emu` 自测；真实 SUT 的危险命令
  （如 `rfs_trimmed mount`）还没在 QEMU 上走过确认。
- **r8169 实机**：只编译；QEMU 没有该模型。
- **iface 后端**：AF_PACKET 路径未在真网卡上跑（QEMU 用的是 socket 后端）。
- **M4 清理**：删 D1/D2 脚手架、`spdb-tester` 测试流、memdump 作废。
