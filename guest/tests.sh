#!/bin/sh
# Runs inside the test guest (busybox sh, as root).  The kernel's own NVMe/TCP
# host talks to a target on 127.0.0.1:4420 in the same guest.  Results are
# printed as "NV {json}" lines (and fio JSON as "NVFIO {tag} {json}");
# scripts/run-guest.sh collects them.
#   interop    nvme discover / connect, mkfs.ext4 + mount + checksums, fio verify
#   perf       fio: nano-nvmeof vs nvmet-tcp, queue-depth sweeps
#   reconnect  kill -9 the target mid-I/O, measure host reconnect, fio verify
SUITE=${1:-interop}
NQN=nqn.2026-12.io.github.other-now:nano-nvmeof
SIZE_MB=${SIZE_MB:-256}
RT=${RT:-6}
REPS=${REPS:-3}
TPID=

nv() { echo "NV $*"; }
now_ms() { awk '{printf "%d", $1 * 1000}' /proc/uptime; }
# Splats raised after the suite started (boot has one known DEBUG_PAGEALLOC
# __change_page_attr warning in QEMU, the same one nano-blk excludes).
splats() { echo $(( $(dmesg | grep -cE 'BUG:|WARNING:|Oops|general protection') - SPLATS0 )); }
show_splats() { dmesg | grep -A12 -E 'BUG:|WARNING:|Oops|general protection' | head -60; }

start_nano() {   # extra args: backend selection
	nano-nvmeof --addr 127.0.0.1 --port 4420 --nqn $NQN -v "$@" >>/tmp/target.log 2>&1 &
	TPID=$!
	i=0; while ! grep -q "nano-nvmeof:" /tmp/target.log 2>/dev/null && [ $i -lt 200 ]; do usleep 10000; i=$((i+1)); done
}

start_nvmet() {
	S=/sys/kernel/config/nvmet/subsystems/$NQN
	P=/sys/kernel/config/nvmet/ports/1
	mkdir -p $S && echo 1 >$S/attr_allow_any_host
	mkdir -p $S/namespaces/1
	echo /dev/ram0 >$S/namespaces/1/device_path
	echo 1 >$S/namespaces/1/enable
	mkdir -p $P
	echo tcp >$P/addr_trtype; echo ipv4 >$P/addr_adrfam
	echo 127.0.0.1 >$P/addr_traddr; echo 4420 >$P/addr_trsvcid
	echo 8192 >$P/param_inline_data_size     # same in-capsule size as nano-nvmeof
	ln -s $S $P/subsystems/$NQN
}

stop_nvmet() {
	S=/sys/kernel/config/nvmet/subsystems/$NQN
	P=/sys/kernel/config/nvmet/ports/1
	rm -f $P/subsystems/$NQN; rmdir $P
	echo 0 >$S/namespaces/1/enable; rmdir $S/namespaces/1; rmdir $S
}

# connect [extra nvme-cli args]; sets DEV and CTRL
connect() {
	nvme connect -t tcp -a 127.0.0.1 -s 4420 -n $NQN "$@" >/tmp/connect.txt 2>&1
	rc=$?
	cat /tmp/connect.txt
	DEV=; i=0
	while [ -z "$DEV" ] && [ $i -lt 300 ]; do DEV=$(ls /dev/nvme*n1 2>/dev/null | head -1); usleep 10000; i=$((i+1)); done
	CTRL=$(ls /sys/class/nvme | head -1)
	echo none >/sys/block/${DEV#/dev/}/queue/scheduler 2>/dev/null
	return $rc
}
disconnect() { nvme disconnect -n $NQN >/dev/null 2>&1; i=0; while ls /dev/nvme*n1 >/dev/null 2>&1 && [ $i -lt 300 ]; do usleep 10000; i=$((i+1)); done; }

t_discover() {
	nvme discover -t tcp -a 127.0.0.1 -s 4420 >/tmp/disc.txt 2>&1
	rc=$?
	cat /tmp/disc.txt
	found=$(grep -c "subnqn: *$NQN" /tmp/disc.txt)
	nv "{\"test\":\"discover\",\"rc\":$rc,\"records_for_nqn\":$found}"
}

t_connect_info() {
	nvme list 2>&1
	nq=$(ls -d /sys/block/${DEV#/dev/}/mq/* 2>/dev/null | wc -l)
	sz=$(cat /sys/block/${DEV#/dev/}/size)
	mn=$(cat /sys/class/nvme/$CTRL/model | tr -d ' ')
	nv "{\"test\":\"connect\",\"rc\":$1,\"dev\":\"$DEV\",\"model\":\"$mn\",\"sectors\":$sz,\"hw_queues\":$nq}"
}

t_fs() {
	/usr/sbin/mke2fs -t ext4 -q -F $DEV >/tmp/mkfs.txt 2>&1; mk=$?
	cat /tmp/mkfs.txt
	mkdir -p /mnt/t && mount -t ext4 $DEV /mnt/t; mt=$?
	dd if=/dev/urandom of=/tmp/src bs=1M count=48 2>/dev/null
	for i in 1 2 3 4; do cp /tmp/src /mnt/t/f$i; done
	dd if=/dev/urandom of=/mnt/t/small bs=4k count=300 2>/dev/null
	( cd /mnt/t && md5sum f1 f2 f3 f4 small ) >/tmp/sums
	sync; umount /mnt/t
	echo 3 >/proc/sys/vm/drop_caches
	mount -t ext4 $DEV /mnt/t
	( cd /mnt/t && md5sum -c /tmp/sums ) >/tmp/check.txt 2>&1; ck=$?
	bad=$(grep -vc ': OK$' /tmp/check.txt)
	ref=$(md5sum /tmp/src | cut -d' ' -f1)
	same=$(grep -c "^$ref " /tmp/sums)
	umount /mnt/t
	nv "{\"test\":\"fs\",\"mkfs_rc\":$mk,\"mount_rc\":$mt,\"md5_rc\":$ck,\"bad_files\":$bad,\"copies_matching_source\":$same}"
}

t_fio_verify() {
	# 4k-128k random writes: <=8 KiB go in-capsule, larger ones take the R2T path.
	fio --name=verify --filename=$DEV --direct=1 --ioengine=libaio --iodepth=16 \
	    --rw=randwrite --bsrange=4k-128k --numjobs=4 --size=48M --offset_increment=48M \
	    --verify=crc32c --verify_fatal=1 --do_verify=1 --group_reporting >/tmp/fio.txt 2>&1
	rc=$?
	tail -4 /tmp/fio.txt
	errs=$(grep -c 'verify: bad' /tmp/fio.txt)
	nv "{\"test\":\"fio_verify\",\"rc\":$rc,\"verify_errors\":$errs}"
}

target_stats() {   # sum the per-queue counters the target logs on disconnect
	awk -v tag="$1" '/^queue / { for (i = 1; i <= NF; i++) { split($i, kv, "="); if (kv[1] ~ /^(cmds|reads|writes|flush|errors)$/) s[kv[1]] += kv[2]; }
	    if (match($0, /r2t=[0-9]+/)) s["r2t"] += substr($0, RSTART + 4, RLENGTH - 4);
	    if (match($0, /inline=[0-9]+/)) s["inline"] += substr($0, RSTART + 7, RLENGTH - 7); }
	  END { printf "NV {\"test\":\"target_stats\",\"tag\":\"%s\",\"cmds\":%d,\"reads\":%d,\"writes\":%d,\"r2t_writes\":%d,\"inline_writes\":%d,\"flushes\":%d,\"errors\":%d}\n",
	        tag, s["cmds"], s["reads"], s["writes"], s["r2t"], s["inline"], s["flush"], s["errors"] }' /tmp/target.log
}

suite_interop() {
	start_nano --ram ${SIZE_MB}M
	t_discover
	connect; t_connect_info $?
	t_fs
	t_fio_verify
	disconnect
	usleep 200000
	target_stats interop
	kill $TPID; wait $TPID 2>/dev/null
	grep -E '^(connect|qid|status)' /tmp/target.log | sort | uniq -c | head -20
	show_splats
	nv "{\"test\":\"interop_done\",\"splats\":$(splats)}"
}

# Percentiles are of TOTAL latency (slat + clat).  On loopback, nvmet-tcp often
# completes the whole I/O inside io_submit() (softirq on the submitting CPU),
# so its clat alone reads ~1 us and would make the comparison meaningless.
fio_run() {   # tag rw bs qd rep [numjobs]
	nj=${6:-1}
	fio --name=p --filename=$DEV --direct=1 --ioengine=libaio --rw=$2 --bs=$3 --iodepth=$4 \
	    --numjobs=$nj --group_reporting --size=${SIZE_MB}M --time_based --runtime=$RT --ramp_time=1 \
	    --lat_percentiles=1 --percentile_list=50:99:99.9 --output-format=json >/tmp/p.json 2>/dev/null
	echo "NVFIO {\"target\":\"$1\",\"rw\":\"$2\",\"bs\":\"$3\",\"qd\":$4,\"jobs\":$nj,\"rep\":$5} $(tr -d '\n\t' </tmp/p.json)"
}

perf_sweep() {
	tag=$1
	# Precondition: write the whole range once so reads hit allocated memory.
	fio --name=fill --filename=$DEV --direct=1 --ioengine=libaio --rw=write --bs=1M --iodepth=8 --size=${SIZE_MB}M >/dev/null 2>&1
	for rep in $(seq 1 $REPS); do
		for qd in 1 4 16 32 64 128; do fio_run $tag randread 4k $qd $rep; done
		for qd in 1 32; do fio_run $tag randwrite 4k $qd $rep; done
		for qd in 1 4 16; do fio_run $tag read 128k $qd $rep; done
		# 4 jobs on 4 CPUs -> 4 NVMe queues -> 4 TCP connections / target threads.
		fio_run $tag randread 4k 32 $rep 4
	done
}

suite_perf() {
	mount -t configfs none /sys/kernel/config 2>/dev/null
	nv "{\"test\":\"perf_env\",\"cpus\":$(nproc),\"mem_kb\":$(awk '/MemTotal/ {print $2}' /proc/meminfo),\"rt\":$RT,\"reps\":$REPS}"
	# Alternate the two targets per round so drift on the host hits both.
	for round in 1 2; do
		start_nano --ram ${SIZE_MB}M
		connect >/dev/null; REPS=1 perf_sweep nano
		disconnect; kill $TPID; wait $TPID 2>/dev/null
		start_nvmet
		connect >/dev/null; REPS=1 perf_sweep nvmet
		disconnect; stop_nvmet
	done
	nv "{\"test\":\"perf_done\",\"splats\":$(splats)}"
}

# kill -9 the target while fio is writing; restart it at once and measure
# how long until the host's controller is live again and I/O completes.
reconnect_once() {   # n backend-args...
	n=$1; shift
	rm -f /tmp/target.log
	start_nano "$@"
	connect --reconnect-delay=$RDELAY --ctrl-loss-tmo=60 >/dev/null
	fio --name=rc --filename=$DEV --direct=1 --ioengine=libaio --iodepth=16 --rw=randwrite \
	    --bsrange=4k-64k --size=128M --rate=40m --verify=crc32c --do_verify=1 --verify_fatal=0 \
	    --output-format=json --output=/tmp/rc.json >/tmp/rc.txt 2>&1 &
	FPID=$!
	ioerr0=$(dmesg | grep -c 'I/O error')
	sleep 2
	t_kill=$(now_ms)
	kill -9 $TPID; wait $TPID 2>/dev/null
	start_nano "$@"
	t_up=$(now_ms)
	# Host notices (state leaves "live"), then comes back.
	i=0; while [ "$(cat /sys/class/nvme/$CTRL/state 2>/dev/null)" = live ] && [ $i -lt 500 ]; do usleep 2000; i=$((i+1)); done
	t_detect=$(now_ms)
	i=0; while [ "$(cat /sys/class/nvme/$CTRL/state 2>/dev/null)" != live ] && [ $i -lt 6000 ]; do usleep 5000; i=$((i+1)); done
	t_live=$(now_ms)
	wait $FPID; frc=$?
	errs=$(grep -c 'verify: bad' /tmp/rc.txt)
	echo "NVFIO {\"backend\":\"$BACKEND\",\"reconnect_delay\":$RDELAY,\"n\":$n} $(tr -d '\n\t' </tmp/rc.json)"
	ioerr=$(( $(dmesg | grep -c 'I/O error') - ioerr0 ))
	nv "{\"test\":\"reconnect\",\"n\":$n,\"backend\":\"$BACKEND\",\"reconnect_delay\":$RDELAY,\"restart_ms\":$((t_up - t_kill)),\"detect_ms\":$((t_detect - t_kill)),\"kill_to_live_ms\":$((t_live - t_kill)),\"state\":\"$(cat /sys/class/nvme/$CTRL/state)\",\"fio_rc\":$frc,\"verify_errors\":$errs,\"kernel_io_errors\":$ioerr}"
	tail -3 /tmp/rc.txt
	disconnect
	kill $TPID; wait $TPID 2>/dev/null
}

suite_reconnect() {
	# File backend: acknowledged writes live in the page cache, so they survive
	# the target process.  In-flight writes are retried by the host.
	BACKEND=file
	for RDELAY in 1 2; do
		for n in 1 2 3 4 5; do rm -f /tmp/ns.img; reconnect_once $n --file /tmp/ns.img --size ${SIZE_MB}M; done
	done
	# Control: RAM backend loses everything on kill -9 -> verify must catch it.
	BACKEND=ram; RDELAY=1
	reconnect_once 1 --ram ${SIZE_MB}M
	nv "{\"test\":\"reconnect_done\",\"splats\":$(splats)}"
}

dmesg -n 1
SPLATS0=$(dmesg | grep -cE 'BUG:|WARNING:|Oops|general protection')
ip link set lo up
mkdir -p /etc/nvme /run
echo "nqn.2014-08.org.nvmexpress:uuid:6e616e6f-2d6e-766d-6500-686f73743031" >/etc/nvme/hostnqn
echo "6e616e6f-2d6e-766d-6500-686f73743031" >/etc/nvme/hostid
case $SUITE in
	interop) suite_interop ;;
	perf) suite_perf ;;
	reconnect) suite_reconnect ;;
	*) nv "{\"test\":\"suite\",\"error\":\"unknown $SUITE\"}" ;;
esac
dmesg | grep -iE 'nvme|nvmet' | tail -40
