#!/usr/bin/env python3
"""Turn guest results into the README tables, and gate CI on correctness.

usage: summarize.py [results-dir]      (exit 1 if any correctness check failed)
"""
import json
import pathlib
import statistics
import sys

R = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "results")
failures = []


def need(cond, what):
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures.append(what)


def lines(name):
    p = R / name
    if not p.exists():
        return []
    return [json.loads(l) for l in p.read_text().splitlines() if l.strip()]


def check_interop():
    rs = lines("interop.jsonl")
    if not rs:
        return
    print("## interop")
    for r in rs:
        t = r.get("test")
        if t == "discover":
            need(r["rc"] == 0 and r["records_for_nqn"] >= 1, f"nvme discover rc={r['rc']} records={r['records_for_nqn']}")
        elif t == "connect":
            need(r["rc"] == 0 and r["dev"] != "", f"nvme connect -> {r['dev']} ({r['model']}, {r['sectors']} sectors, {r['hw_queues']} hw queues)")
        elif t == "fs":
            need(r["mkfs_rc"] == 0 and r["mount_rc"] == 0 and r["md5_rc"] == 0 and r["bad_files"] == 0
                 and r["copies_matching_source"] == 4, f"mkfs.ext4 + mount + md5 after remount: bad_files={r['bad_files']}")
        elif t == "fio_verify":
            need(r["rc"] == 0 and r["verify_errors"] == 0, f"fio verify rc={r['rc']} verify_errors={r['verify_errors']}")
        elif t == "target_stats":
            need(r["r2t_writes"] > 0 and r["inline_writes"] > 0,
                 f"both write paths used: r2t={r['r2t_writes']} in-capsule={r['inline_writes']} "
                 f"(cmds={r['cmds']} reads={r['reads']} flushes={r['flushes']} error-status={r['errors']})")
        elif t == "interop_done":
            need(r["splats"] == 0, f"kernel splats={r['splats']}")


def fio_lines(name):
    """'{tag} {fio json}' per line -> [(tag, fio)]"""
    p = R / name
    out = []
    if not p.exists():
        return out
    dec = json.JSONDecoder()
    for line in p.read_text().splitlines():
        if not line.strip():
            continue
        tag, end = dec.raw_decode(line)
        try:
            out.append((tag, json.loads(line[end:].strip())))
        except json.JSONDecodeError:
            print(f"FAIL unparsable fio output for {tag}")
            failures.append(str(tag))
    return out


def check_reconnect():
    rs = [r for r in lines("reconnect.jsonl") if r.get("test") == "reconnect"]
    if not rs:
        return
    # Longest single write in the run = how long I/O stalled across the kill.
    stall = {}
    for tag, fio in fio_lines("reconnect-fio.jsonl"):
        if fio.get("jobs"):
            stall[(tag["backend"], tag["reconnect_delay"], tag["n"])] = fio["jobs"][0]["write"]["clat_ns"]["max"] / 1e6
    for r in rs:
        r["max_clat_ms"] = round(stall.get((r["backend"], r["reconnect_delay"], r["n"]), float("nan")))
    print("## reconnect (kill -9 target mid-I/O, restart at once)")
    print("| backend | reconnect_delay | n | restart ms | detect ms | kill->live ms | max write clat ms | verify errors | fio rc |")
    print("|---|---|---|---|---|---|---|---|---|")
    for r in rs:
        print(f"| {r['backend']} | {r['reconnect_delay']} s | {r['n']} | {r['restart_ms']} | {r['detect_ms']} | "
              f"{r['kill_to_live_ms']} | {r['max_clat_ms']} | {r['verify_errors']} | {r['fio_rc']} |")
    for d in sorted({r["reconnect_delay"] for r in rs if r["backend"] == "file"}):
        xs = [r["kill_to_live_ms"] for r in rs if r["backend"] == "file" and r["reconnect_delay"] == d]
        print(f"\nfile, reconnect_delay={d}s: kill->live median {statistics.median(xs)} ms "
              f"(min {min(xs)}, max {max(xs)}, n={len(xs)})")
    for r in rs:
        if r["backend"] == "file":
            need(r["state"] == "live" and r["verify_errors"] == 0 and r["fio_rc"] == 0,
                 f"file n={r['n']} delay={r['reconnect_delay']}: live, 0 verify errors")
        else:
            need(r["verify_errors"] > 0, f"ram control: verify caught the lost data ({r['verify_errors']} bad blocks)")


def perf():
    p = R / "perf-fio.jsonl"
    if not p.exists():
        return
    dec = json.JSONDecoder()
    rows = {}
    for line in p.read_text().splitlines():
        if not line.strip():
            continue
        tag, end = dec.raw_decode(line)
        try:
            fio = json.loads(line[end:].strip())
        except json.JSONDecodeError:
            print(f"FAIL unparsable fio output for {tag}")
            failures.append(str(tag))
            continue
        if not fio.get("jobs"):
            continue
        j = fio["jobs"][0]
        side = j["read"] if tag["rw"] in ("randread", "read") else j["write"]
        # Total latency (slat + clat): see fio_run in guest/tests.sh for why not clat.
        lat = side["lat_ns"] if "percentile" in side.get("lat_ns", {}) else side["clat_ns"]
        pct = lat.get("percentile", {})
        key = (tag["rw"], tag["bs"], tag["qd"], tag.get("jobs", 1), tag["target"])
        rows.setdefault(key, []).append((side["iops"], pct.get("50.000000", 0) / 1000, pct.get("99.000000", 0) / 1000,
                                         side["bw"] / 1024))
    print("## perf (fio libaio; total latency = slat+clat; median of runs; same guest, loopback TCP)")
    print("| workload | QD | jobs | nano IOPS | nvmet IOPS | nano/nvmet | nano p50 us | nvmet p50 us | nano p99 us | nvmet p99 us | nano MB/s | nvmet MB/s | runs |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    seen = sorted({k[:4] for k in rows}, key=lambda k: (["randread", "randwrite", "read"].index(k[0]), k[3], k[2]))
    for rw, bs, qd, nj in seen:
        n = rows.get((rw, bs, qd, nj, "nano"), [])
        k = rows.get((rw, bs, qd, nj, "nvmet"), [])
        if not n or not k:
            continue
        med = lambda xs, i: statistics.median(x[i] for x in xs)
        print(f"| {rw} {bs} | {qd} | {nj} | {med(n,0):,.0f} | {med(k,0):,.0f} | {med(n,0)/med(k,0):.2f} | "
              f"{med(n,1):.0f} | {med(k,1):.0f} | {med(n,2):.0f} | {med(k,2):.0f} | {med(n,3):.0f} | {med(k,3):.0f} | {len(n)}/{len(k)} |")


def other():
    for name in ("perf.jsonl", "reconnect.jsonl"):
        for r in lines(name):
            if r.get("test") in ("perf_done", "reconnect_done"):
                need(r["splats"] == 0, f"{name}: kernel splats={r['splats']}")
            if "error" in r:
                need(False, f"{name}: {r}")


check_interop()
check_reconnect()
perf()
other()
sys.exit(1 if failures else 0)
