## interop
ok   nvme discover rc=0 records=1
ok   nvme connect -> /dev/nvme0n1 (nano-nvmeof, 524288 sectors, 4 hw queues)
ok   mkfs.ext4 + mount + md5 after remount: bad_files=0
ok   fio verify rc=0 verify_errors=0
ok   both write paths used: r2t=3883 in-capsule=645 (cmds=10433 reads=5852 flushes=17 error-status=1)
ok   kernel splats=0
## reconnect (kill -9 target mid-I/O, restart at once)
| backend | reconnect_delay | n | restart ms | detect ms | kill->live ms | max write clat ms | verify errors | fio rc |
|---|---|---|---|---|---|---|---|---|
| file | 1 s | 1 | 0 | 0 | 1050 | 1046 | 0 | 0 |
| file | 1 s | 2 | 0 | 0 | 1040 | 1035 | 0 | 0 |
| file | 1 s | 3 | 0 | 0 | 1050 | 1045 | 0 | 0 |
| file | 1 s | 4 | 0 | 0 | 1060 | 1060 | 0 | 0 |
| file | 1 s | 5 | 10 | 10 | 1070 | 1055 | 0 | 0 |
| file | 2 s | 1 | 0 | 10 | 2030 | 2018 | 0 | 0 |
| file | 2 s | 2 | 0 | 0 | 2020 | 2010 | 0 | 0 |
| file | 2 s | 3 | 0 | 0 | 2050 | 2042 | 0 | 0 |
| file | 2 s | 4 | 0 | 10 | 2080 | 2070 | 0 | 0 |
| file | 2 s | 5 | 0 | 0 | 2060 | 2052 | 0 | 0 |
| ram | 1 s | 1 | 10 | 10 | 1030 | 1019 | 16 | 1 |

file, reconnect_delay=1s: kill->live median 1050 ms (min 1040, max 1070, n=5)

file, reconnect_delay=2s: kill->live median 2050 ms (min 2020, max 2080, n=5)
ok   file n=1 delay=1: live, 0 verify errors
ok   file n=2 delay=1: live, 0 verify errors
ok   file n=3 delay=1: live, 0 verify errors
ok   file n=4 delay=1: live, 0 verify errors
ok   file n=5 delay=1: live, 0 verify errors
ok   file n=1 delay=2: live, 0 verify errors
ok   file n=2 delay=2: live, 0 verify errors
ok   file n=3 delay=2: live, 0 verify errors
ok   file n=4 delay=2: live, 0 verify errors
ok   file n=5 delay=2: live, 0 verify errors
ok   ram control: verify caught the lost data (16 bad blocks)
## perf (fio libaio; total latency = slat+clat; median of runs; same guest, loopback TCP)
| workload | QD | jobs | nano IOPS | nvmet IOPS | nano/nvmet | nano p50 us | nvmet p50 us | nano p99 us | nvmet p99 us | nano MB/s | nvmet MB/s | runs |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| randread 4k | 1 | 1 | 16,063 | 48,494 | 0.33 | 47 | 17 | 199 | 73 | 63 | 189 | 2/2 |
| randread 4k | 4 | 1 | 29,620 | 47,691 | 0.62 | 129 | 71 | 344 | 197 | 116 | 186 | 2/2 |
| randread 4k | 16 | 1 | 27,108 | 43,768 | 0.62 | 502 | 328 | 3035 | 934 | 106 | 171 | 2/2 |
| randread 4k | 32 | 1 | 28,645 | 28,849 | 0.99 | 1014 | 1153 | 4207 | 6418 | 112 | 113 | 2/2 |
| randread 4k | 64 | 1 | 30,044 | 33,672 | 0.89 | 2011 | 2126 | 6103 | 7873 | 117 | 132 | 2/2 |
| randread 4k | 128 | 1 | 32,308 | 34,343 | 0.94 | 3736 | 3547 | 11534 | 18366 | 126 | 134 | 2/2 |
| randread 4k | 32 | 4 | 167,717 | 112,341 | 1.49 | 664 | 1106 | 2232 | 3498 | 655 | 439 | 2/2 |
| randwrite 4k | 1 | 1 | 16,904 | 43,266 | 0.39 | 45 | 18 | 186 | 86 | 66 | 169 | 2/2 |
| randwrite 4k | 32 | 1 | 36,411 | 45,698 | 0.80 | 807 | 647 | 1925 | 1614 | 142 | 179 | 2/2 |
| read 128k | 1 | 1 | 8,055 | 13,126 | 0.61 | 92 | 60 | 611 | 216 | 1007 | 1641 | 2/2 |
| read 128k | 4 | 1 | 20,538 | 11,951 | 1.72 | 160 | 285 | 696 | 1153 | 2567 | 1494 | 2/2 |
| read 128k | 16 | 1 | 22,350 | 11,411 | 1.96 | 586 | 1212 | 2474 | 4612 | 2794 | 1427 | 2/2 |
ok   perf.jsonl: kernel splats=0
ok   reconnect.jsonl: kernel splats=0

## fuzz (libFuzzer + ASan + UBSan, clang 20, local WSL2)
6,626,160 inputs in 1,201 s (5,517/s), 0 crashes, corpus 389 (16 seeds from unit tests), peak RSS 437 MB
