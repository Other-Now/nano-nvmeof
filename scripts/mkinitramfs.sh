#!/bin/bash
# Pack the test initramfs: busybox, nano-nvmeof, nvme-cli, fio, mke2fs (with
# their shared libraries), and the guest scripts.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
OUT=${1:?out}
T=$NV_BUILD/tools
R=$(mktemp -d)
trap 'rm -rf "$R"' EXIT
mkdir -p "$R"/{bin,sbin,dev,proc,sys,tmp,mnt,lib,lib64,usr/bin,usr/sbin,etc,run}
cp "$T/busybox" "$R/bin/busybox"
cp "$T/nano-nvmeof" "$R/usr/bin/"
cp "$HERE/guest/init" "$R/init"
cp "$HERE/guest/tests.sh" "$R/tests.sh"
chmod +x "$R/init" "$R/tests.sh"
LP=$T/root/usr/lib/x86_64-linux-gnu:$T/root/lib/x86_64-linux-gnu:$T/root/usr/lib/x86_64-linux-gnu/ceph
copy_dyn() {   # binary dest
  cp "$1" "$R/$2"
  LD_LIBRARY_PATH=$LP ldd "$1" | awk '/=>/ {print $3} /^\t\// {print $1}' | while read -r lib; do
    [ -f "$lib" ] || continue
    case $lib in */ld-linux*) cp -L "$lib" "$R/lib64/" ;; *) cp -L "$lib" "$R/lib/" ;; esac
  done
  if LD_LIBRARY_PATH=$LP ldd "$1" | grep -q "not found"; then
    echo "missing libraries for $1:" >&2; LD_LIBRARY_PATH=$LP ldd "$1" | grep "not found" >&2; exit 1
  fi
}
copy_dyn "$T/root/usr/sbin/nvme" usr/sbin/nvme
copy_dyn "$T/root/usr/bin/fio" usr/bin/fio
copy_dyn "$(PATH=$PATH:/usr/sbin:/sbin command -v mke2fs)" usr/sbin/mke2fs
(cd "$R" && find . | cpio -o -H newc --quiet | gzip -1) >"$OUT"
echo "initramfs $OUT: $(du -h "$OUT" | cut -f1)"
