import os
#!/usr/bin/env python3
"""
parse_phase45.py - Parse phase45_perf_results.txt with steal_pct < 1% filtering
and compute mean +/- std across multi-trial Phase 4 & Phase 5 experiments.
"""
import collections
import math
import re
import statistics
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.environ.get("DATA_DIR", "data/results"), "phase45_perf_results.txt")
with open(path, "r", encoding="utf-8", errors="replace") as f:
    text = f.read()


def fmt_ms(vals, div=1.0, dec=1):
    if not vals:
        return "N/A"
    vs = [v / div for v in vals]
    m = statistics.mean(vs)
    s = statistics.stdev(vs) if len(vs) > 1 else 0.0
    return f"{m:.{dec}f}±{s:.{dec}f}"


# 1. Parse P4_URING and P4_ESSD blocks
uring_groups = collections.defaultdict(list)
for m in re.finditer(r"=== (P4_URING|P4_ESSD) (.*?) ===\n(.*?)(?=\n=== |\Z)", text, re.S):
    kind, hdr, body = m.group(1), m.group(2), m.group(3)
    kv = dict(re.findall(r"(\w+)=([^\s]+)", hdr))
    rec = {}
    for ln in body.splitlines():
        if ln.startswith(("RESULT ", "CPU ", "TOTAL_avg_us=", "WRITE_avg_us=", "FSYNC_avg_us=", "READ_avg_us=")):
            for k, v in re.findall(r"(\w+)=([\d.]+)", ln):
                rec[k] = float(v)
    if not rec:
        continue
    if rec.get("steal_pct", 0.0) >= 1.0:
        continue
    tag = kv.get("tag", "essd")
    key = (kind, tag, kv.get("mode", ""), int(kv.get("conc", 0)), int(kv.get("ac", 0)))
    uring_groups[key].append(rec)

print("### 1. PHASE 4 MULTI-TRIAL MICROBENCHMARKS (steal < 1% filtered, mean±std)")
print(f"{'Tag':<24} {'Mode':<16} {'C':>3} {'AC':>2} {'N':>2} | {'Thr(k/s)':>13} {'TotP99(us)':>15} {'RdThr(k/s)':>12} {'RdP99(us)':>13} | {'CPU/op':>11} {'WQ%':>9} {'Ctx/op':>9}")
print("-" * 145)
for key in sorted(uring_groups.keys()):
    kind, tag, mode, conc, ac = key
    rs = uring_groups[key]
    thr = fmt_ms([r.get("throughput_ops", 0) for r in rs], div=1000.0, dec=1)
    p99 = fmt_ms([r.get("TOTAL_p99_us", 0) for r in rs], dec=1)
    rthr = fmt_ms([r.get("read_ops", 0) for r in rs], div=1000.0, dec=1) if mode == "mixed_rw" else "-"
    rp99 = fmt_ms([r.get("READ_p99_us", 0) for r in rs], dec=1) if mode == "mixed_rw" else "-"
    cpu = fmt_ms([r.get("total_us_op", 0) for r in rs], dec=2)
    wq = fmt_ms([r.get("iowq_cpu_pct", 0) for r in rs], dec=1)
    ctx = fmt_ms([r.get("ctxt_per_op", 0) for r in rs], dec=2)
    print(f"{tag:<24} {mode:<16} {conc:>3} {ac:>2} {len(rs):>2} | {thr:>13} {p99:>15} {rthr:>12} {rp99:>13} | {cpu:>11} {wq:>9} {ctx:>9}")

# 2. Parse P5_RAFT blocks
raft_groups = collections.defaultdict(list)
for m in re.finditer(r"=== P5_RAFT (.*?) ===\n(.*?)(?=\n=== |\Z)", text, re.S):
    hdr, body = m.group(1), m.group(2)
    kv = dict(re.findall(r"(\w+)=([^\s]+)", hdr))
    for ln in body.splitlines():
        if ln.startswith("RAFT_WAL "):
            rec = {}
            for k, v in re.findall(r"(\w+)=([\d.]+)", ln):
                rec[k] = float(v)
            if rec.get("steal_pct", 0.0) >= 1.0:
                continue
            key = (kv.get("tag", ""), kv.get("backend", ""), int(kv.get("cores", 0)),
                   int(kv.get("groups", 0)), int(kv.get("rec_b", 0)), int(kv.get("ac", 0)))
            raft_groups[key].append(rec)

print("\n### 2. PHASE 4.5 & PHASE 5 MULTI-RAFT ASYNC WAL ENGINE (mean±std)")
print(f"{'Tag':<28} {'Backend':<9} {'Core':>4} {'Grp':>4} {'RecB':>5} {'AC':>2} {'N':>2} | {'QPS(k/s)':>13} {'QPS/Core':>12} {'P50(us)':>12} {'P99(us)':>14} | {'CPU/op':>11} {'Ctx/op':>9}")
print("-" * 145)
for key in sorted(raft_groups.keys()):
    tag, be, nc, ng, rb, ac = key
    rs = raft_groups[key]
    qps = fmt_ms([r.get("qps", 0) for r in rs], div=1000.0, dec=1)
    qpc = fmt_ms([r.get("qps_per_core", 0) for r in rs], div=1000.0, dec=1)
    p50 = fmt_ms([r.get("p50_us", 0) for r in rs], dec=1)
    p99 = fmt_ms([r.get("p99_us", 0) for r in rs], dec=1)
    cpu = fmt_ms([r.get("cpu_us_op", 0) for r in rs], dec=2)
    ctx = fmt_ms([r.get("ctxt_per_op", 0) for r in rs], dec=2)
    print(f"{tag:<28} {be:<9} {nc:>4} {ng:>4} {rb:>5} {ac:>2} {len(rs):>2} | {qps:>13} {qpc:>12} {p50:>12} {p99:>14} | {cpu:>11} {ctx:>9}")

# 3. Parse P5_FIO blocks
fio_groups = collections.defaultdict(list)
for m in re.finditer(r"=== P5_FIO (.*?) ===\n(.*?)(?=\n=== |\Z)", text, re.S):
    hdr, body = m.group(1), m.group(2)
    kv = dict(re.findall(r"(\w+)=([^\s]+)", hdr))
    terse = [l for l in body.splitlines() if l.startswith("3;")]
    if terse:
        cols = terse[0].split(";")
        w_bw = float(cols[47]) / 1024.0
        w_iops = float(cols[48]) / 1000.0
        w_clat = float(cols[80])
        key = (kv.get("type", ""), int(kv.get("nj", 0)), int(kv.get("qd", 0)), int(kv.get("ac", 0)))
        fio_groups[key].append((w_iops, w_bw, w_clat))

print("\n### 3. PHASE 5.1 ZERO-CHANGE STANDARD FIO (1-job & 4-job, mean±std)")
print(f"{'Type':<14} {'Jobs':>4} {'QD':>3} {'AC':>2} {'N':>2} | {'IOPS(k)':>13} {'BW(MB/s)':>13} {'ClatAvg(us)':>13}")
print("-" * 80)
for key in sorted(fio_groups.keys()):
    ftype, nj, qd, ac = key
    rs = fio_groups[key]
    iops = fmt_ms([x[0] for x in rs], dec=1)
    bw = fmt_ms([x[1] for x in rs], dec=1)
    clat = fmt_ms([x[2] for x in rs], dec=1)
    print(f"{ftype:<14} {nj:>4} {qd:>3} {ac:>2} {len(rs):>2} | {iops:>13} {bw:>13} {clat:>13}")
