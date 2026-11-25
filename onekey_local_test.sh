#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Step 0: build (fixed build-gcc + Ninja; 树锁由脚本内保证)
"$SCRIPT_DIR/scripts/build_image.sh"

# Step 1: install & test on this machine
"$SCRIPT_DIR/../installandtestonthismechain.sh"

# Step 2: reboot sequence (try multiple commands)
set +e
reboot_cmds=(
  "systemctl reboot"
  "reboot"
  "shutdown -r now"
)

for cmd in "${reboot_cmds[@]}"; do
  eval "$cmd" && exit 0
  sleep 1
done

echo "All reboot commands failed." >&2
exit 1
