# nano-nvmeof: study sheet

Read top to bottom once (~2 h), then re-read the Q&A section the day before.

## 1. The protocol in one page

**Model.** A TCP connection *is* one NVMe queue pair: queue 0 is admin, 1..N
are I/O. The host opens N+1 connections to one controller. Commands and
completions travel as **capsules**; bulk data travels as separate PDUs.

**Every PDU** starts with an 8-byte common header:
`type | flags | HLEN | PDO | PLEN(32)`.
* HLEN is the header length (fixed per type).
* PDO is where the data starts (0 means no data).
* PLEN is the total length, which is how the byte stream gets cut into PDUs.
* `src/pdu.cpp` validates these fields in order:
  type → digest flags → HLEN → PLEN bounds → PDO.

**Connection setup:**
```
host                                  target
ICReq (PFV, HPDA, digests, MAXR2T) ─▶
                                   ◀─ ICResp (CPDA, digests, MAXH2CDATA)
CapsuleCmd: Fabrics Connect        ─▶     qid, SQSIZE, KATO + 1 KiB data:
                                          hostid, CNTLID (0xFFFF = "new"), SUBNQN, HOSTNQN
                                   ◀─ CapsuleResp (CNTLID in DW0)
Property Get CAP / Set CC.EN=1 / Get CSTS (RDY)      (fabrics has no BAR registers)
Identify Controller, Set Features(Number of Queues), AER, Identify NS ...
then per I/O queue: new TCP conn, ICReq, Connect(qid=k, CNTLID from above)
```

**Read** (controller to host): CapsuleCmd (SGL = transport data block 0x5A)
→ **C2HData** (LAST_PDU) → CapsuleResp.

**Write**, two ways:
* **In-capsule** (≤ ICD, here 8 KiB): the data rides inside the CapsuleCmd
  (SGL type 0x01, offset 0). The host computes the ICD limit from
  IOCCSZ = (64 + ICD) / 16 in Identify Controller.
* **R2T** (bigger): CapsuleCmd with no data → the target sends **R2T**(CCCID,
  TTAG, offset, length) → the host sends **H2CData** PDUs (each ≤ MAXH2CDATA)
  echoing TTAG, the last one flagged LAST_PDU → the target executes →
  CapsuleResp.
* R2T is *flow control*: the target decides when it has buffer space for the
  data. MAXR2T from ICReq bounds how many R2Ts per command can be outstanding.
  I send one per command.

**Status** in the CQE: bit 0 is the phase, then SC (8 bits), SCT (3 bits),
DNR. Example: LBA out of range = SCT 0 / SC 0x80 + DNR.

**Fatal errors:** C2HTermReq with FES. 1 = bad header field, 2 = PDU sequence
error, 4 = data out of range, 5 = data limit exceeded. The FEI says which
byte. Then close.

**Discovery:** connect to the well-known NQN
`nqn.2014-08.org.nvmexpress.discovery`, then Get Log Page 0x70. You get a
1 KiB header (GENCTR, NUMREC) plus 1 KiB entries (TRTYPE, ADRFAM, SUBTYPE,
TRSVCID@32, SUBNQN@256, TRADDR@512).

## 2. Where things are in the code

| Question | Location |
|---|---|
| How is the stream cut into PDUs, and what is rejected? | `src/pdu.cpp` `PduParser::next` |
| ICReq → ICResp | `target.cpp` `on_icreq` |
| Data direction and SGL type dispatch | `on_capsule` (opcode bits 1:0; FCTYPE for fabrics) |
| R2T slot / TTAG / H2CData reassembly | `on_capsule` (R2T branch), `on_h2cdata` |
| Connect rules (new vs existing controller, granted qid, same host) | `Queue::connect` |
| CC.EN → CSTS.RDY, shutdown | `exec_fabrics` |
| Identify fields Linux actually needs | `identify_ctrl`: SGLS bit 0, ICDOFF = 0, IOCCSZ, MAXCMD, SUBNQN |
| One thread per connection, batching | `src/main.cpp` `serve` |

## 3. The numbers (exact, with caveats)

* **Interop:** discover ✓, connect ✓ (4 hardware queues), mkfs.ext4 + mount +
  md5 after remount 0 bad files, fio verify **0 errors**, 3,883 R2T writes +
  645 in-capsule writes + 17 flushes.
* **kill -9:** kill → live median **1,050 ms** at reconnect_delay = 1 s and
  **2,050 ms** at 2 s (5 kills each). **0 verify errors** with the file
  backend. The RAM control shows 16 bad blocks, which proves the check works.
* **Perf vs nvmet-tcp** (same VM, loopback, 2 runs each, noisy laptop):
  * QD1 4k randread p50 47 vs 17 µs laptop, 38 vs 21 µs CI (say "about 2×").
  * 1 queue: about 30k IOPS flat from QD4 to QD128.
  * 4 queues: 168k IOPS (5.6×), vs nvmet's 112k. The >1 ratios are unexplained.
* **Unit:** 325 checks, plain and ASan/UBSan. **Fuzz:** 6.63M inputs / 20 min, 0 crashes (ASan+UBSan). Fuzzing found no bug - say so; interop found the real one.

**Do not say:**
* "faster than the kernel". Single-queue, it's slower, and where it's ahead I
  haven't profiled why.
* any number as if it came from real NICs. Everything ran on loopback inside
  one VM.

## 4. Likely questions with short answers

**Why does reconnect take exactly reconnect_delay?** On a transport error the
host tears the queues down and schedules `reconnect_work` *after*
`reconnect_delay` seconds (default 10). The first attempt can't come sooner.
My target is back in under 10 ms, so the host timer is the whole cost. To
reconnect faster, lower `--reconnect-delay`. `--ctrl-loss-tmo` is how long the
host keeps trying before failing I/O to the filesystem.

**Why did verify pass across a kill -9?** Two reasons. Acknowledged writes
were already `pwrite`n into the page cache, which belongs to the kernel, not to
the dead process. Unacknowledged writes stay owned by the host's blk-mq; they
are requeued and resent to the new controller. The RAM-backend control loses
everything and verify catches it.

**What if the backend were a real disk with a volatile cache?** Then
acknowledged-but-not-flushed data could be lost on *power* loss. Process death
alone doesn't lose it. That is why I advertise VWC = 1 (volatile write cache):
the host then sends Flush, and I map Flush to `fdatasync`. ext4 sent 17.

**Why is QD1 ~2× slower than nvmet?** Per I/O, nvmet runs in softirq/workqueue
on the same CPU. Mine has to wake a user thread blocked in `recv`, plus one
`recv` and one `send` syscall, plus a copy each way. What I'd try first:
busy-polling the socket (SO_BUSY_POLL, or spinning on non-blocking recv) for
QD1; io_uring for multishot recv and batched send; MSG_ZEROCOPY for large
reads.

**Why doesn't one queue scale past QD4?** One connection is one thread, and
that thread does everything serially (recv, parse, memcpy, send). Queue depth
only queues. The NVMe design answer is more queues; the host makes one per CPU.
4 jobs → 4 queues → 5.6×.

**Why validate the header before buffering?** PLEN is attacker-controlled.
Waiting for PLEN bytes means buffering up to 4 GiB per connection. So I check
PLEN − HLEN ≤ the max data size first, and reject with FES 5.

**How do you prevent R2T confusion?**
* The TTAG indexes a fixed slot table (size MQES + 1).
* H2CData must match the CCCID stored in that slot.
* DATAO must equal the bytes received so far (in order).
* DATAO + DATAL must stay ≤ the R2T length (otherwise FES 4).
* DATAL must equal the PDU's payload length.
* LAST_PDU must be set exactly on the final chunk.

**Why answer "no digests" if the host asks for them?** I don't implement
CRC32C on headers and data. The host compares what it asked for with ICResp
and drops the connection. Failing clearly beats silently disagreeing on frame
lengths, which would be off by 4 bytes per digest.

**SQ flow control?** Every completion carries SQHD (the SQ head pointer, mod
SQSIZE + 1), so the host knows which slots it can reuse. Linux disables SQ
flow control only on request.

**Why was the clat comparison wrong?** With loopback, the nvmet path often
completes inside `io_submit` (softirq on the same CPU). fio counts that as
submission latency, so nvmet's clat p50 read 1 µs at 41k IOPS. Fix: use
`--lat_percentiles=1` (total latency). Lesson: check that the metric measures
the same interval for both systems.

**What did interop catch that unit tests didn't?** The swapped SUBNQN/TRADDR
offsets in the discovery entry. My unit test encoded the same wrong layout.

**What's missing for production?**
* Keep-alive *timeout* (today a dead host's controller lives until its TCP
  connection dies).
* Digests and TLS.
* More than one namespace; ANA for multipath.
* Write Zeroes and Deallocate (discard).
* Async events for namespace changes.
* Zero-copy and polling.
* Per-controller limits on the number of controllers a host can create.

## 5. How it connects to the rest of the resume

* **nano-blk:** the same blk-mq machinery is on the host side here (nvme-tcp
  is a blk-mq driver). Also the same fio and fault-injection approach, and the
  same QEMU/initramfs harness, built without root.
* **cdc-store:** crash ordering (an ack means it's in the page cache; flush
  means it's durable), and replay after a crash. Here the "replay" is the host
  requeueing in-flight I/O.
