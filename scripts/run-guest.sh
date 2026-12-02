#!/bin/bash
# Boot the test kernel and run one suite:  scripts/run-guest.sh SUITE [MEM_MB] [SMP]
# Console log: results/raw/<suite>.log; "NV {json}" lines -> results/<suite>.jsonl,
# fio JSON ("NVFIO ...") -> results/<suite>-fio.jsonl.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
SUITE=${1:?suite}; MEM=${2:-1024}; SMP=${3:-4}
TIMEOUT=${NV_TIMEOUT:-2400}
K=$NV_BUILD/k-nvmf/arch/x86/boot/bzImage
INITRD=$NV_BUILD/initramfs.cpio.gz
"$HERE/scripts/mkinitramfs.sh" "$INITRD"
mkdir -p "$HERE/results/raw"
LOG=$HERE/results/raw/$SUITE.log
accel=(-accel tcg)
[ -w /dev/kvm ] && accel=(-enable-kvm -cpu host)
# brd sized like nano-nvmeof's namespace (256 MiB) for the nvmet baseline.
CMD="console=ttyS0 nv.suite=$SUITE panic=-1 loglevel=4 brd.rd_nr=1 brd.rd_size=262144"
echo "booting suite=$SUITE mem=${MEM}M smp=$SMP"
start=$(date +%s)
timeout --foreground "$TIMEOUT" $QEMU_X86 "${accel[@]}" -smp "$SMP" -m "$MEM" -kernel "$K" -append "$CMD" \
  -initrd "$INITRD" -nographic -no-reboot -nic none -monitor none -serial stdio </dev/null >"$LOG" 2>&1 \
  || echo "qemu exit $? (124 = host timeout)"
echo "guest ran $(( $(date +%s) - start )) s"
# Match anywhere in the line: the first result can follow BIOS terminal escapes.
tr -d '\r' <"$LOG" | grep -o 'NV {.*' | cut -c4- >"$HERE/results/$SUITE.jsonl" || true
tr -d '\r' <"$LOG" | grep -o 'NVFIO {.*' | cut -c7- >"$HERE/results/$SUITE-fio.jsonl" || true
cat "$HERE/results/$SUITE.jsonl"
grep -q '^NV-END' <(tr -d '\r' <"$LOG") || { echo "guest did not finish (see $LOG)"; exit 1; }
