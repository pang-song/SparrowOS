#!/usr/bin/env bash
# =============================================================================
# tcg-trace.sh — SparrowOS TCG(+trace) 单次抓取器：「AI 无状态调试范式」核心工具
#
# 方法论/权威详见 Docs/Debug/TCG_TRACE_ARSENAL.md（同目录 README.md 为薄壳速查）。一句话：用 TCG 复现竞态 panic/死锁，把
# 「CPU trace（in_asm 反汇编 + 异常/中断 + 寄存器 dump）」一次性落盘；
# 命中 ##KSH_READY##/PANIC、或超时、或 trace 体积超帽即停 —— 供事后逐条反汇编 +
# 符号化定位（kernel/kernel.elf）。
#
# 为什么是这一套：
#   * TCG（-cpu max）软件模拟，时序与 KVM 不同 —— 是复现竞态/死锁的档位；
#   * -d in_asm,... 「翻译即记、只记唯一 TB」→ 体积可控（正常 ~27MB/次）；
#   * -d cpu（每 TB 寄存器）约 330MB/s，不可用，明确禁用；
#   * 对 -D 文件设体积帽：故障风暴（异常自旋）会写到十几 GB，必须止损。
#
# 用法:
#   ./tcg-trace.sh [选项]
#     --outdir DIR   输出目录（默认 /mnt/huge_data/sparrowos_debug/traces，
#                     不存在时回退 <BASE>/VMresources/traces）
#     --tag NAME     本次样本名（默认 trace）
#     --timeout SEC  单次墙钟上限（默认 90，超时判 HANG 并停）
#     --cap-gb N     trace 体积帽（默认 3 GB，超帽判 SIZECAP 并停）
#     --stop-on RE  串口命中即停的正则（默认 'PANIC|##KSH_READY##|#WF#'）
#     --fwcfg STR   追加 -fw_cfg（可重复）；如 'name=opt/sparrow/test,string=fonly'
#     --repeat N     连跑 N 次，抓到任一异常样本即停（默认 1）
#     --base DIR     共享资源根（默认 /home/PS/PS_git/OS_pj_uefi；管 VMresources/
#                    host_tools/edk2。⚠️ kernel 产物不走 BASE——固定取脚本所在
#                    仓库根，worktree 里跑即验证该树的构建）
#     --dump-always  连正常样本也转储（默认只对 PANIC/HANG/SIZECAP 转储）
#     --dump-fault-only  仅对 guest 首爆冻结（RESULT=FAULT）转储（避开 AP 类噪声 panic）
#     --skip-noise-re RE 串口命中该正则的样本判【噪声】(RESULT=NOISE)：不转储、不算异常、
#                        连跑继续（用于 12× 等高压下顶出的 AP 启动 IPI 超时等假阳性）
#     --dump-vmcore  异常停止时抓【官方 vmcore】（QMP dump-guest-memory, 非 paging,
#                    物理, 只 RAM, 含全 CPU 寄存器）→ <tag>.vmcore（建议首选）
#     --mkcore       在 vmcore 基础上合成【虚拟视角 GDB core】→ <tag>.core
#                    （隐含 --dump-vmcore；单根 kspace_up_half + 附 .map-report.txt）
#     --screendump   停止时抓一张画面 → <tag>.ppm（QMP screendump，-display none 下
#                    同样可用）。用途：证明 panic.elf 的 GOP 后端真的把字画到了屏上
#     --selfcheck    只校验 QEMU_BIN 是否带 ioport80 魔法断点补丁（不启动 VM）；
#                    通过 ⇒ guest outb(0x80,0xDB) 能让整机暂停、可 dump。
#     -h|--help
#   环境: SMP(默认 6) BASE(同 --base) D_CATS(-d 档位，可覆盖做去 trace 对照；
#         默认 in_asm,int,guest_errors,unimp,cpu_reset,pcall，见 ARSENAL §9)
#         QEMU_BIN(默认 PATH 里的 qemu-system-x86_64)。⚠️ 跑取证请显式指向打过
#                 patches/qemu-ioport80-magic-bp.patch 的构建产物，并用 --selfcheck 自检。
#
#   停止判据（任一）: 串口命中 --stop-on / 串口 #WF#（fault 冻结）或 #TB#（测试截停）/
#                     QMP 观测到 STOP 事件（guest 冻结）/ 超时 / trace 超帽。
#                     guest 冻结的样本 RESULT=FAULT、REASON=MAGICBP（#TB# 见 Tools/wraith/）。
#   噪声：命中 --skip-noise-re 的样本 RESULT=NOISE（不转储、连跑继续）。
#
# 输出: <outdir>/<tag>.trace  (QEMU -D 日志)
#       <outdir>/<tag>.serial (串口)
#       <outdir>/<tag>.vmcore (官方 vmcore；仅 --dump-vmcore 且命中异常时)
#       <outdir>/<tag>.core   (虚拟视角 core + .map-report.txt；仅 --mkcore)
#       末行: TAG= RESULT= REASON= ELAPSED= TRACE= LINES= SERIAL= RAM= VMCORE= CORE=
#       退出码: 0=正常(KSHELL/OTHER) 10=抓到异常样本(PANIC/HANG/SIZECAP)
# =============================================================================
set -uo pipefail

BASE="${BASE:-/home/PS/PS_git/OS_pj_uefi}"
SMP="${SMP:-6}"
# -d 日志档位可用环境变量覆盖（默认档位与档位纪律见 ARSENAL §9）。
# 对照实验入口：D_CATS=int ⇒ 去掉 in_asm 大落盘，只留 int 事件（含 check_exception
# 的 v=/IP= dump 与 GS/GDT 指纹）——用于量化「观测效应本身对时序敏感竞态的放大」，
# 发病率口径见 Docs/Debug/BUG_ap_bringup_iret_race_incidence.md。
D_CATS="${D_CATS:-in_asm,int,guest_errors,unimp,cpu_reset,pcall}"
QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"

OUTDIR=""; TAG="trace"; TIMEOUT=90; CAP_GB=3; STOP_ON='PANIC|##KSH_READY##|#WF#'; REPEAT=1
DUMP_ALWAYS=0; DUMP_VMCORE=0; DO_MKCORE=0; DO_SELFCHECK=0; DUMP_ONLY_FAULT=0; SKIP_NOISE_RE=""; DUMP_SCREEN=0
FWCFG_ARG=()

usage() { awk 'NR==1{next} /^set /{exit} {print}' "$0"; exit "${1:-0}"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --outdir)  OUTDIR="${2:?}";  shift;;
    --tag)     TAG="${2:?}";     shift;;
    --timeout) TIMEOUT="${2:?}"; shift;;
    --cap-gb)  CAP_GB="${2:?}";  shift;;
    --stop-on) STOP_ON="${2:?}"; shift;;
    --fwcfg)   FWCFG_ARG+=(-fw_cfg "${2:?}"); shift;;
    --repeat)  REPEAT="${2:?}";  shift;;
    --base)    BASE="${2:?}";    shift;;
    --dump-always) DUMP_ALWAYS=1;;
    --skip-noise-re) SKIP_NOISE_RE="${2:?}"; shift;;
    --dump-fault-only) DUMP_ONLY_FAULT=1;;
    --dump-vmcore) DUMP_VMCORE=1;;
    --mkcore)      DO_MKCORE=1; DUMP_VMCORE=1;;
    --screendump)  DUMP_SCREEN=1;;
    --selfcheck)   DO_SELFCHECK=1;;
    -h|--help) usage 0;;
    *) echo "未知参数: $1" >&2; usage 1;;
  esac
  shift
done

VM="$BASE/VMresources"
MT="$BASE/host_tools/mtools/usr/bin"
SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"   # 供同目录 qmp-*.py 定位
# kernel 产物（init.elf/initramfs.img/kernel.elf）固定取脚本所在仓库根：
# BASE 只管共享资源。worktree 里跑 tcg-trace 即验证该树的构建，不串 master。
REPO_ROOT="$(cd "$SELF_DIR/../.." && pwd)"
# 实验用 initramfs 覆盖（boot.cfg 后补 / 不同 mode）；默认仍是本树构建产物。
OUT_HUMAN="${OUT_HUMAN:-$REPO_ROOT/out/human}"
INIT_ELF="${INIT_ELF:-$OUT_HUMAN/init.elf}"
KERNEL_ELF="${KERNEL_ELF:-$REPO_ROOT/build-gcc/kernel.elf}"
INITRAMFS_IMG="${INITRAMFS_IMG:-$OUT_HUMAN/initramfs.img}"
# 设备表：ESP(serial=beefdead) / Linux root(deadbeef) / RavenFS 整盘 NS(cafed00d, 32GiB 4Kn raw)
#         / blktest GPT 测试盘(0xdead0004, 4GiB, QEMU 默认 512 逻辑块 = 512e 路径)
#         / kernel 日志卷(0xdead0005, 8GiB RavenFS v2.0 整盘 NS, 4Kn)
ESP="${ESP:-$VM/efi_partion.img}"
RAVENFS_NS="${RAVENFS_NS:-$VM/ravenfs-data.img}"   # 32GiB RavenFS 整盘 NS（4Kn，无分区表）
BLKTEST_NS="${BLKTEST_NS:-$VM/blktest.img}"       # 4GiB GPT 测试盘（p1 mkswap / p2 头 16MiB 填 0x5A / p3 备用）
RFS_KERNEL_NS="${RFS_KERNEL_NS:-$VM/rfs-kernel.img}"  # 8GiB RavenFS v2.0 kernel 日志卷（4Kn）
OFF=$((2048 * 512))                       # GPT 分区1起始扇区 2048 → 字节偏移
BOOTLOADER="$BASE/edk2/PlayOSLoaderPkg/BUILD/DEBUG_GCC5/X64/PlayOSLoaderPkg/PlayOSLoaderPkg/DEBUG/PlayOSLoaderPkg.efi"

# ── 魔法断点自检 ──────────────────────────────────────────────
# 512B 探针：outb(0x80,0xDB) 后停机。带补丁的 QEMU 会 vm_stop(DEBUG)。
make_probe() {
  python3 - "$1" <<'PY'
import sys
b = bytearray(512)
b[0:10] = bytes([0xBA,0x80,0x00,0xB0,0xDB,0xEE,0xFA,0xF4,0xEB,0xFC])
b[510], b[511] = 0x55, 0xAA
open(sys.argv[1], "wb").write(b)
PY
}
selfcheck() {
  local probe sock st="NOCONN" s2 i
  probe="$(mktemp /tmp/qemu-magicbp-probe.XXXXXX.img)"
  sock="$(mktemp -u /tmp/qemu-magicbp.XXXXXX.qmp)"
  make_probe "$probe"
  "$QEMU_BIN" -drive "file=$probe,format=raw,index=0,media=disk" \
    -display none -monitor none -no-reboot -m 128 \
    -qmp "unix:$sock,server=on,wait=off" >/dev/null 2>&1 &
  local p=$!
  for i in $(seq 1 30); do
    sleep 0.3
    s2="$(python3 "$SELF_DIR/qmp-status.py" "$sock" 2>/dev/null || true)"
    [ -n "$s2" ] && st="$s2"
    case "$st" in debug|paused) break;; esac
  done
  kill -TERM "$p" 2>/dev/null; wait "$p" 2>/dev/null
  rm -f "$probe" "$sock"
  case "$st" in
    debug|paused) echo "SELFCHECK=PASS  QEMU_BIN=$QEMU_BIN  (魔法断点活着)"; return 0;;
    *)            echo "SELFCHECK=FAIL  QEMU_BIN=$QEMU_BIN  status=${st:-NOCONN}  → 该 QEMU 无 ioport80 魔法断点补丁（见 patches/README.md）" >&2; return 1;;
  esac
}
if [ "$DO_SELFCHECK" = 1 ]; then selfcheck; exit $?; fi

if [ -z "$OUTDIR" ]; then
  STORE="${SPARROW_DEBUG_STORE:-/mnt/huge_data/sparrowos_debug}"
  if [ -d "$(dirname "$STORE")" ]; then OUTDIR="$STORE/traces"
  else OUTDIR="$VM/traces"; fi
fi
mkdir -p "$OUTDIR"
for f in "$MT/mcopy" "$VM/OVMF.fd" "$INIT_ELF" "$INITRAMFS_IMG" \
         "$BOOTLOADER" "$ESP" "$VM/arch-root.qcow2" "$RAVENFS_NS" "$BLKTEST_NS" "$RFS_KERNEL_NS"; do
  [ -e "$f" ] || { echo "缺少: $f" >&2; \
                   [ "$f" = "$RAVENFS_NS" ] && echo "      生成: $BASE/mk-ravenfs-ns.sh" >&2; \
                   [ "$f" = "$BLKTEST_NS" ] && echo "      生成: $BASE/mk-blktest-ns.sh" >&2; \
                   [ "$f" = "$RFS_KERNEL_NS" ] && echo "      生成: $BASE/mk-rfs-kernel-ns.sh" >&2; \
                   exit 1; }
done

stage_esp() {
  "$MT/mmd"   -i "$ESP@@$OFF" ::/EFI ::/EFI/BOOT 2>/dev/null || true
  "$MT/mcopy" -i "$ESP@@$OFF" -o "$INITRAMFS_IMG" ::/initramfs.img          >/dev/null
  "$MT/mcopy" -i "$ESP@@$OFF" -o "$INIT_ELF"       ::/init.elf               >/dev/null
  "$MT/mcopy" -i "$ESP@@$OFF" -o "$BOOTLOADER"                 ::/EFI/BOOT/BOOTX64.efi   >/dev/null
}

run_one() {
  local tag="$1" tr="$OUTDIR/$1.trace" ser="$OUTDIR/$1.serial"
  local cap=$(( CAP_GB * 1024 * 1024 * 1024 ))
  local qsock="$OUTDIR/$1.qmp"
  # 仅转储/抓图时才挂 QMP（避免非转储轮被多一个 chardev 扰动 TCG 交织）
  local qmp_arg=()
  if [ "$DUMP_VMCORE" -gt 0 ] || [ "$DUMP_SCREEN" -gt 0 ]; then
    rm -f "$qsock"; qmp_arg=(-qmp "unix:$qsock,server=on,wait=off")
  fi
  stage_esp
  "$QEMU_BIN" \
    -no-reboot -bios "$VM/OVMF.fd" -smp "$SMP" \
    -drive file="$ESP",format=raw,if=none,id=efi_disk \
    -device nvme,serial=beefdead,drive=efi_disk \
    -machine q35,kernel-irqchip=split \
    -device intel-iommu,intremap=on,caching-mode=on,aw-bits=39,eim=on,device-iotlb=on \
    -device virtio-net-pci,bus=pcie.0,netdev=net0 \
    -device intel-hda,bus=pcie.0 \
    -drive file="$VM/arch-root.qcow2",format=qcow2,if=none,id=nvme_disk \
    -device nvme,serial=deadbeef,drive=nvme_disk \
    -drive file="$RAVENFS_NS",format=raw,if=none,id=ravenfs_disk \
    -device nvme,serial=cafed00d,drive=ravenfs_disk,logical_block_size=4096,physical_block_size=4096 \
    -drive file="$BLKTEST_NS",format=raw,if=none,id=blktest_disk \
    -device nvme,serial=0xdead0004,drive=blktest_disk \
    -drive file="$RFS_KERNEL_NS",format=raw,if=none,id=rfs_kernel_disk \
    -device nvme,serial=0xdead0005,drive=rfs_kernel_disk,logical_block_size=4096,physical_block_size=4096 \
    -netdev user,id=net0 -m 8192 \
    -cpu "max,+x2apic" -serial stdio -display none -monitor none \
    "${FWCFG_ARG[@]}" \
    "${qmp_arg[@]}" \
    -D "$tr" -d "$D_CATS" >"$ser" 2>&1 </dev/null &
  local pid=$! s=$SECONDS reason="" sz flag="" wpid=""
  # QMP「STOP 事件」常驻等待器：guest 冻结（魔法断点）时零轮询开销地通知本脚本
  if [ "${#qmp_arg[@]}" -gt 0 ]; then
    flag="$(mktemp -u /tmp/qemu-stop.XXXXXX.flag)"
    python3 "$SELF_DIR/qmp-wait-stop.py" "$qsock" "$flag" $(( TIMEOUT + 20 )) >/dev/null 2>&1 &
    wpid=$!
  fi
  while kill -0 "$pid" 2>/dev/null; do
    if grep -qE '#WF#|#TB#' "$ser" 2>/dev/null; then reason=MAGICBP; break; fi   # guest 冻结记号（#WF#=fault / #TB#=测试截停；独立于 --stop-on）
    grep -qE "$STOP_ON" "$ser" 2>/dev/null && { reason=MATCH; break; }
    if [ -n "$flag" ] && [ -e "$flag" ]; then reason=MAGICBP; break; fi
    [ $((SECONDS - s)) -ge "$TIMEOUT" ] && { reason=TIMEOUT; break; }
    sz=$(stat -c %s "$tr" 2>/dev/null || echo 0)
    [ "$sz" -ge "$cap" ] && { reason=SIZECAP; break; }
    sleep 0.2
  done
  [ -z "$reason" ] && reason=EXIT
  local el=$((SECONDS - s))
  sleep 1                                   # 命中 PANIC 时给 dump 落盘时间

  # 先分类（在杀 QEMU 之前），再决定是否需要内存转储
  local res=OTHER
  if   [ "$reason" = MAGICBP ]; then res=FAULT
  elif grep -q '##SYNC_PASS##' "$ser" 2>/dev/null; then res=SYNC_PASS
  elif grep -q '##SYNC_FAIL'   "$ser" 2>/dev/null; then res=SYNC_FAIL
  elif grep -qE 'kshell>|##KSH_READY##' "$ser" 2>/dev/null; then res=KSHELL
  elif grep -q 'PANIC'   "$ser" 2>/dev/null; then res=PANIC
  elif [ "$reason" = TIMEOUT ]; then res=HANG
  elif [ "$reason" = SIZECAP ]; then res=SIZECAP
  fi

  # 噪声过滤：命中 --skip-noise-re 的样本判 NOISE（不转储、不算异常、连跑继续）。
  # 用途：高负载会把"最便宜的时序失败"（如 AP 启动 IPI 超时）顶出来，非目标竞态；
  # 否则狩猎会在第一枚假阳性上就停。默认关闭（SKIP_NOISE_RE 为空）。
  if [ -n "$SKIP_NOISE_RE" ] && grep -qE "$SKIP_NOISE_RE" "$ser" 2>/dev/null; then res=NOISE; fi

  # 转储门控：默认对所有异常结局转储；--dump-fault-only 时只对 guest 冻结(FAULT)转储
  local want_dump=0
  if   [ "$DUMP_ALWAYS" -gt 0 ]; then want_dump=1
  elif [ "$DUMP_ONLY_FAULT" -gt 0 ]; then { [ "$res" = FAULT ] && want_dump=1; }
  elif [ "$res" != KSHELL ] && [ "$res" != OTHER ] && [ "$res" != NOISE ]; then want_dump=1
  fi

  # ⚠️ QEMU QMP 是【单客户端】：常驻的 qmp-wait-stop 必须先退场，否则下方
  #    qmp-dump-vmcore.py 连上却收不到 greeting（KSHELL/HANG/SIZECAP 样本不触发
  #    STOP ⇒ 它不会自行退出，会把唯一的 QMP 槽一直占着）。
  if [ -n "$wpid" ]; then kill "$wpid" 2>/dev/null; wait "$wpid" 2>/dev/null; wpid=""; sleep 0.3; fi

  # ── 画面：QMP screendump（stop → 抓 PPM → cont；不改变后续行为）──
  local ppm="-"
  if [ "$DUMP_SCREEN" -gt 0 ] && [ "${#qmp_arg[@]}" -gt 0 ]; then
    if python3 "$SELF_DIR/qmp-screendump.py" "$qsock" "$OUTDIR/$1.ppm" 2>&1 | sed 's/^/  /'; then
      ppm="$(du -h "$OUTDIR/$1.ppm" 2>/dev/null | cut -f1)"
    else
      ppm="DUMPFAIL"; rm -f "$OUTDIR/$1.ppm"
    fi
  fi

  # ── 官方 vmcore：dump-guest-memory（自带 stop/resume；只 RAM + 全 CPU 寄存器）──
  local vmcore="-" core="-"
  if [ "$DUMP_VMCORE" -gt 0 ]; then
    if [ "$want_dump" = 1 ]; then
      if python3 "$SELF_DIR/qmp-dump-vmcore.py" "$qsock" "$OUTDIR/$1.vmcore" \
                 --timeout "${VMCORE_TIMEOUT:-900}" 2>&1; then
        vmcore="$(du -h "$OUTDIR/$1.vmcore" 2>/dev/null | cut -f1)"
        if [ "$DO_MKCORE" -gt 0 ]; then
          if python3 "$SELF_DIR/vmcore-mkcore.py" "$OUTDIR/$1.vmcore" "$ser" \
                     --kernel "$KERNEL_ELF" --out "$OUTDIR/$1.core" \
                     --report "$OUTDIR/$1.map-report.txt" 2>&1 | sed 's/^/  /'; then
            core="$(du -h "$OUTDIR/$1.core" 2>/dev/null | cut -f1)"
          else
            core="MKFAIL"
          fi
        fi
      else
        vmcore="DUMPFAIL"; rm -f "$OUTDIR/$1.vmcore"
      fi
    fi
  fi

  kill -TERM "$pid" 2>/dev/null; sleep 0.3; kill -KILL "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
  [ -n "$wpid" ] && kill "$wpid" 2>/dev/null
  rm -f "$qsock" "$flag"

  printf 'TAG=%s RESULT=%s REASON=%s ELAPSED=%ss TRACE=%s LINES=%s SERIAL=%s VMCORE=%s CORE=%s PPM=%s\n' \
    "$tag" "$res" "$reason" "$el" \
    "$(du -h "$tr" 2>/dev/null | cut -f1)" \
    "$(wc -l <"$tr" 2>/dev/null || echo 0)" "$ser" "$vmcore" "$core" "$ppm"
  case "$res" in KSHELL|OTHER|NOISE) return 0;; *) return 10;; esac
}

rc=0
if [ "$REPEAT" = 1 ]; then
  run_one "$TAG" || { rc=10; echo ">>> 抓到样本: $TAG"; }
else
  for i in $(seq -w 1 "$REPEAT"); do
    if run_one "${TAG}${i}"; then continue; fi
    rc=10; echo ">>> 抓到样本: ${TAG}${i}"; break
  done
fi
exit "$rc"
