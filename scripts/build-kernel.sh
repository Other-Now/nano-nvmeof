#!/bin/bash
# Build the guest kernel: x86_64 defconfig + kernel/*.config, with the NVMe/TCP
# host and the nvmet-tcp target built in.  Output: $NV_BUILD/k-nvmf.  No root.
# If a nano-blk x86-perf tree exists ($SEED), start from it so the build is incremental.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
SRC=$NV_BUILD/linux-$KVER
mkdir -p "$NV_BUILD"
if [ ! -d "$SRC" ]; then
  if [ -d "$HOME/nb-build/linux-$KVER" ]; then ln -s "$HOME/nb-build/linux-$KVER" "$SRC"
  else curl -fsSL "https://cdn.kernel.org/pub/linux/kernel/v${KVER%%.*}.x/linux-$KVER.tar.xz" | tar -C "$NV_BUILD" -xJ; fi
fi
OUT=$NV_BUILD/k-nvmf
SEED=${SEED:-$HOME/nb-build/k-x86-perf}
if [ ! -f "$OUT/.config" ] && [ -f "$SEED/vmlinux" ]; then cp -a "$SEED" "$OUT"; fi
mkdir -p "$OUT"
M="make -C $SRC O=$OUT ARCH=x86_64"
[ -f "$OUT/.config" ] || $M defconfig >/dev/null
(cd "$OUT" && ARCH=x86_64 "$SRC/scripts/kconfig/merge_config.sh" -m -O "$OUT" .config \
   "$HERE/kernel/common.config" "$HERE/kernel/nvmf.config" >/dev/null)
$M olddefconfig >/dev/null
for line in $(grep -hE '^CONFIG_[A-Z0-9_]+=' "$HERE"/kernel/*.config); do
  grep -qx "$line" "$OUT/.config" || [ "${line#*=}" = n ] || echo "config: wanted $line, got: $(grep "^${line%%=*}=" "$OUT/.config" || echo unset)"
done
time $M -j"$(nproc)" bzImage
echo "built $OUT"
