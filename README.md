# nano-nvmeof

A user-space **NVMe-over-TCP target** in C++17, about 1,000 lines. The Linux
kernel's own NVMe/TCP host (`nvme-tcp`, driven by `nvme-cli`) discovers it,
connects to it, runs `mkfs.ext4` on it, mounts it, and runs `fio --verify`.
It is benchmarked against the kernel's built-in target (`nvmet-tcp`) in the
same VM.

What it implements:

| Layer | Implemented |
|---|---|
| NVMe/TCP PDUs | ICReq/ICResp, CapsuleCmd/CapsuleResp, H2CData/C2HData, **R2T**, C2HTermReq (fatal errors), H2CTermReq |
| Fabrics | Connect (admin + I/O queues, dynamic controller IDs), Property Get/Set (CAP, VS, CC, CSTS: enable / shutdown) |
| Admin | Identify (controller, namespace, active NS list, NS descriptors), Get Log Page (+ discovery log 0x70), Set/Get Features (Number of Queues, Keep Alive, VWC, AEC), Keep Alive, Async Event (parked), Abort |
| I/O | Read, Write (in-capsule ≤ 8 KiB, otherwise R2T + H2CData, split at MAXH2CDATA), Flush |
| Discovery | Discovery controller on `nqn.2014-08.org.nvmexpress.discovery`; the log entry carries the address the host connected to |
| Storage | RAM (`mmap`) or a file (`pread`/`pwrite`, Flush = `fdatasync`) |

Not implemented: header/data digests, TLS, multiple namespaces, ANA/multipath,
Write Zeroes/DSM, and keep-alive *timeout enforcement* (the target answers
Keep Alive but never times out a host).

## Design

```
TCP conn (= one NVMe queue) ──recv──▶ Queue::feed(bytes)
                                         │ PduParser: validates the header before buffering
                                         ▼
                              on_icreq / on_capsule / on_h2cdata
                                         │ exec_fabrics / exec_admin / exec_io
                                         ▼
                              Queue::out() ──one send()──▶ TCP conn
```

* **Transport-free state machine.** `Queue` takes bytes and produces bytes. The
  TCP server, the unit tests and the fuzzer all drive the same object.
* **One thread per connection.** NVMe/TCP maps one queue to one TCP connection.
  The host opens one I/O queue per CPU. Responses produced by one `recv` go out
  in one `send`, so a QD32 burst batches by itself.
* **Parser hardening.** The PDU type, the digest flags, HLEN (fixed per type),
  PLEN ≥ HLEN, PLEN − HLEN ≤ the data limit, and PDO all have to pass *before*
  the parser waits for the rest of the PDU. A hostile 4 GiB PLEN is rejected
  with FES 5 ("data transfer limit exceeded"); nothing is allocated for it. Any
  violation sends a C2HTermReq with the spec's fatal-error code, then the
  connection closes.
* **R2T path.** A write larger than the in-capsule limit gets a pending slot.
  Its index is the transfer tag (TTAG). The target sends one R2T for the whole
  length. H2CData must arrive in order inside the window, carry the right
  CCCID/TTAG, and end with LAST_PDU exactly at the final byte. Other capsules
  may arrive between the R2T and the data (this is tested).

## Results

All of these were measured in one KVM guest (4 vCPU, 1 GiB, kernel 6.18.62)
on a laptop under WSL2. The host and both targets talk over loopback TCP in
that guest. The raw logs are in `results/raw/` and the tables in
`results/SUMMARY.md`. CI re-runs everything on GitHub's Ubuntu runners.

### Interop: the kernel's NVMe/TCP host against nano-nvmeof

| Check | Result |
|---|---|
| `nvme discover` | 1 record for our NQN (TRADDR/TRSVCID/SUBNQN correct) |
| `nvme connect` | `/dev/nvme0n1`, model `nano-nvmeof`, 4 hardware I/O queues |
| `mkfs.ext4` + mount + 4×48 MiB + small file, remount, `md5sum -c` | 0 bad files |
| `fio` randwrite 4k–128k, 4 jobs, QD16, `--verify=crc32c` | **0 verify errors** |
| Write paths exercised | 3,883 R2T writes, 645 in-capsule writes, 17 flushes from ext4 |
| Kernel warnings | 0 |

The one error status in the run is the host probing Identify CNS 0x06 (the NVM
command set's I/O-command-set-specific controller data). nano-nvmeof answers
Invalid Field, and the kernel accepts that and moves on.

### kill -9 the target mid-I/O, restart it at once

fio writes at 40 MB/s with QD16 and crc32c verify. The target gets `kill -9`
2 s in and is restarted immediately. The host runs with
`--reconnect-delay=N --ctrl-loss-tmo=60`.

| Backend | reconnect_delay | Kills | kill → controller `live` (median, range) | Longest single write | Verify errors |
|---|---|---|---|---|---|
| file | 1 s | 5 | **1,050 ms** (1,040–1,070) | ≈ same as kill→live | **0** |
| file | 2 s | 5 | **2,050 ms** (2,020–2,080) | ≈ same as kill→live | **0** |
| RAM (control) | 1 s | 1 | 1,030 ms | — | 16 (data was lost, as it should be) |

The host notices the dead connection within one 10 ms poll, because the kernel
resets the socket when the process dies. The target is listening again within
10 ms. **Reconnect time is the host's `reconnect_delay` plus about 50 ms**,
not anything the target does. In-flight writes are requeued by the host and
replayed against the new controller, so with a backend that outlives the
process, fio's verify pass finds nothing wrong. The RAM control shows the
verify pass does catch lost data.

### Performance vs nvmet-tcp (same guest, same loopback, same in-capsule size)

nvmet uses `brd` (kernel RAM disk) as its backing store; nano-nvmeof uses its
RAM backend. Both are 256 MiB with 8 KiB in-capsule data. Each run is fio
libaio for 6 s. The figures below are medians over 2 runs per target, and the
two targets alternate rounds. Latency is **total** latency (submission +
completion; see the note below).

| Workload | QD | Jobs | nano IOPS | nvmet IOPS | nano / nvmet | p50 µs nano / nvmet | p99 µs nano / nvmet |
|---|---|---|---|---|---|---|---|
| randread 4k | 1 | 1 | 16,063 | 48,494 | 0.33 | 47 / 17 | 199 / 73 |
| randread 4k | 4 | 1 | 29,620 | 47,691 | 0.62 | 129 / 71 | 344 / 197 |
| randread 4k | 16 | 1 | 27,108 | 43,768 | 0.62 | 502 / 328 | 3,035 / 934 |
| randread 4k | 32 | 1 | 28,645 | 28,849 | 0.99 | 1,014 / 1,153 | 4,207 / 6,418 |
| randread 4k | 128 | 1 | 32,308 | 34,343 | 0.94 | 3,736 / 3,547 | 11,534 / 18,366 |
| **randread 4k** | **32** | **4** | **167,717** | **112,341** | **1.49** | 664 / 1,106 | 2,232 / 3,498 |
| randwrite 4k | 1 | 1 | 16,904 | 43,266 | 0.39 | 45 / 18 | 186 / 86 |
| randwrite 4k | 32 | 1 | 36,411 | 45,698 | 0.80 | 807 / 647 | 1,925 / 1,614 |
| read 128k | 16 | 1 | 2,794 MB/s | 1,427 MB/s | 1.96 | 586 / 1,212 | 2,474 / 4,612 |

**The same suite on a GitHub Actions runner** (run 46930222899, 4 vCPU KVM
guest) reproduces the shape:
* QD1 randread is 22.9k vs 42.5k IOPS (p50 **38 vs 21 µs**).
* One queue is flat at 28–33k IOPS from QD4 to QD128.
* 4 queues: **194.6k vs 125.8k**.
* 128k reads at QD16: 3,274 vs 1,529 MB/s.
* Reconnect: kill→live median 1,020 ms at a 1 s delay and 2,060 ms at 2 s,
  with 0 verify errors.

So the QD1 latency penalty is **1.8–2.8×** depending on the machine.

How to read this:

* **QD1 is where user space pays.** Each I/O wakes the target thread and costs a
  `recv` and a `send` syscall. nvmet handles the PDU in softirq/workqueue
  context on the same CPU. That makes nano 1.8–2.8× worse at p50 (47 vs 17 µs here, 38 vs 21 µs on CI).
* **One queue caps at one thread.** With 1 fio job, the host uses 1 NVMe queue,
  which means 1 TCP connection and 1 target thread. nano is flat at about
  30k IOPS from QD4 to QD128; extra depth only adds latency. **4 jobs → 4
  queues → 168k IOPS (5.6×)**, so the scaling comes from queues, not depth.
* **Where nano is ahead** (4 queues, 128k reads), I have *not* profiled why.
  The laptop is noisy (nvmet's own QD16→QD32 drop is run-to-run variance).
  Treat ratios near 1 as "same", and treat the >1 ratios as unexplained
  measurements, not claims.
* **Why total latency and not clat.** On loopback, nvmet-tcp often finishes
  the whole I/O *inside* `io_submit()`: the softirq runs on the submitting
  CPU. fio then books the time as submission latency, and nvmet's clat p50
  reads **1 µs** at 41k IOPS. The first run compared clat and was wrong (kept
  in `results/raw/perf-fio-clat-run1.jsonl`).

### Fuzzing

`fuzz/fuzz_queue.cpp` runs libFuzzer with ASan and UBSan. Two connections
(admin and I/O) share one target, the feed size is chosen by the fuzzer, and
the seeds are the unit-test sessions. Local run: **6,626,160 inputs in
20 minutes (5.5k/s), 0 crashes, 0 sanitizer reports**; the corpus grew from 16
seeds to 389. Fuzzing found no bugs (interop found the real one). CI fuzzes
5 more minutes on every push.

### Unit tests

325 checks, also run under ASan and UBSan. They cover byte-by-byte vs 7-byte
vs whole-PDU feeding (identical answers), R2T with a read interleaved between
the R2T and the H2CData, H2CData split into 16+16+8 KiB, every Connect
rejection rule, discovery, and 10 malformed-stream cases that each must end in
a C2HTermReq with the right FES.

## A bug that only interop caught

The first `nvme discover` printed the NQN under `traddr:` and the IP address
under `subnqn:`. I had the two 256-byte fields of the discovery log entry
swapped: the order is SUBNQN at offset 256, then TRADDR at 512. The unit test
passed anyway, because it was written from the same misreading of the layout.
A test that encodes your own understanding cannot find errors *in* that
understanding. Only the independent implementation (the kernel and nvme-cli)
could.

## Build and run

```bash
make test                      # unit tests, plain + ASan/UBSan
make fuzz CLANG=clang++-18     # libFuzzer, FUZZ_SECONDS=300
scripts/build-kernel.sh        # guest kernel 6.18.62 with nvme-tcp + nvmet-tcp built in (no root)
scripts/build-tools.sh         # static target, nvme-cli, fio, mke2fs from Ubuntu debs (no root)
scripts/run-guest.sh interop   # also: reconnect, perf
python3 tools/summarize.py     # tables + pass/fail gate
```

Run it by hand on a box that has `nvme-tcp`:

```bash
build/nano-nvmeof --ram 1G -v                    # or --file disk.img --size 1G
sudo nvme discover -t tcp -a 127.0.0.1 -s 4420
sudo nvme connect  -t tcp -a 127.0.0.1 -s 4420 -n nqn.2026-12.io.github.other-now:nano-nvmeof
```

**Why a VM:** WSL2's kernel ships `nvme-tcp`/`nvmet-tcp` as modules, but
loading them needs root. The guest kernel builds both in, which also puts the
baseline target on the same kernel, CPUs and loopback path.
