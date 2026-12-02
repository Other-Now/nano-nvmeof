#!/bin/bash
# Guest userspace into $NV_BUILD/tools: static busybox, nano-nvmeof (static),
# and fio / nvme-cli / mke2fs from the Ubuntu archive (dynamic; mkinitramfs
# copies their libraries).  No root: debs are fetched and unpacked.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/scripts/env.sh"
T=$NV_BUILD/tools
mkdir -p "$T"
make -C "$HERE" B="$NV_BUILD/out" "$NV_BUILD/out/nano-nvmeof-static" >/dev/null
cp "$NV_BUILD/out/nano-nvmeof-static" "$T/nano-nvmeof"

fetch() {   # dest-root pkg...
  local root=$1; shift
  mkdir -p "$T/debs" "$root"
  (cd "$T/debs" && apt-get download "$@" >/dev/null 2>&1 || true
   for p in "$@"; do for d in ${p%%:*}_*.deb; do if [ -f "$d" ]; then dpkg-deb -x "$d" "$root"; fi; done; done)
}
[ -x "$T/root/usr/sbin/nvme" ] || fetch "$T/root" nvme-cli libnvme1t64 libjson-c5 libkeyutils1
[ -x "$T/root/usr/bin/fio" ] || fetch "$T/root" fio libaio1t64 libnuma1 libibverbs1 librdmacm1t64 libglusterfs0 \
  libgfapi0 libgfrpc0 libgfxdr0 librbd1 librados2 libnl-3-200 libnl-route-3-200 libpmem1 libndctl6 libdaxctl1 \
  libtcmalloc-minimal4t64 libnbd0 libboost-thread1.83.0 libboost-iostreams1.83.0 libboost-program-options1.83.0 \
  libboost-context1.83.0 libboost-coroutine1.83.0 libboost-filesystem1.83.0
if [ ! -x "$T/busybox" ]; then
  if file /usr/bin/busybox 2>/dev/null | grep -q 'statically linked'; then cp /usr/bin/busybox "$T/busybox"
  else fetch "$T/bb" busybox-static; cp "$T/bb/usr/bin/busybox" "$T/busybox" 2>/dev/null || cp "$T/bb/bin/busybox" "$T/busybox"; fi
fi
ls -la "$T/nano-nvmeof" "$T/busybox" "$T/root/usr/sbin/nvme" "$T/root/usr/bin/fio"
command -v mke2fs   # packed from the build host (e2fsprogs is in every Ubuntu base)
