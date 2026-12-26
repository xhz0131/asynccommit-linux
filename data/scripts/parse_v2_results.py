#!/usr/bin/env python3
"""
parse_v2_results.py - Complete statistical analyzer for AsyncCommit v2 evaluation suite:
  1. 5-Trial 80us C=256 fix (replaces Table 3 1t row)
  2. 5-Trial Strong-Baseline Matrix (ext4_fc & XFS x Vanilla/AsyncCommit x 9 modes + pthreads GC)
  3. 1/2/4-Core Multi-Ring Scaling (overwrite_multi & append_multi, ext4_fc & XFS)
  4. Raw FUA Gap Waterfall & M3 P99.99 / 10ms Time-Series Spikes
  5. Volatile Write-Cache (WCE=1, write back) ext4 & XFS Async REQ_PREFLUSH results
  6. Full-Kernel Thread CPU Ledger (ledger_ac0.txt vs ledger_ac15.txt)
  7. Real Open-Source Databases (RocksDB 8.9.1 & SQLite 3.45.1 WAL on ext4_fc & XFS)
"""
from collections import defaultdict
import csv
import math
import os
import re
import statistics


def kv_parse(line: str) -> dict:
    return dict(re.findall(r"([A-Za-z0-9_]+)=([^\s]+)", line))


def mean_std(vals):
    if not vals:
        return 0.0, 0.0
    m = statistics.mean(vals)
    s = statistics.stdev(vals) if len(vals) > 1 else 0.0
    return m, s


def parse_perf_log(path: str):
    groups = defaultdict(list)
    db_groups = defaultdict(list)
    cur_section = None
    cur_meta = {}
    cur_rec = {}
    cur_db_fs = "ext4_fc"

    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.strip()
            if "V2_REAL_DATABASES_EXT4" in line:
                cur_db_fs = "ext4_fc"
                continue
            if "V2_REAL_DATABASES_XFS" in line:
                cur_db_fs = "xfs"
                continue

            if line.startswith("=== ") and line.endswith(" ==="):
                if cur_section and cur_rec:
                    groups[cur_section].append(cur_rec)
                    cur_rec = {}
                hdr = line[4:-4].strip()
                parts = hdr.split()
                tag = parts[0]
                meta = kv_parse(hdr)
                if tag in ("V2_5T_FIX80US", "V2_MATRIX", "V2_PT_GC", "V2_SCALE", "V2_WCE1"):
                    key = (
                        tag,
                        meta.get("fs", ""),
                        meta.get("jobs", "1"),
                        meta.get("ac", "0"),
                        meta.get("mode", "pt_gc"),
                        meta.get("conc", ""),
                    )
                    cur_section = key
                    cur_meta = meta
                    cur_rec = {}
                elif tag == "DB=RocksDB" or hdr.startswith("DB="):
                    cur_section = None
                    cur_meta = kv_parse(hdr)
                    cur_meta["fs"] = cur_db_fs
                else:
                    cur_section = None
                    cur_rec = {}
                continue

            if line.startswith("RESULT ") and cur_section is not None:
                kv = kv_parse(line)
                cur_rec["thr"] = float(kv.get("throughput_ops", 0)) / 1000.0
                cur_rec["threads"] = int(kv.get("threads", 0))
            elif line.startswith("CPU ") and cur_section is not None:
                kv = kv_parse(line)
                cur_rec["cpu"] = float(kv.get("total_us_op", 0))
                cur_rec["wq_pct"] = float(kv.get("iowq_cpu_pct", 0))
                cur_rec["other_us"] = float(kv.get("other_sys_us_op", 0))
                cur_rec["ctxt"] = float(kv.get("ctxt_per_op", 0))
            elif line.startswith("TOTAL_avg_us=") and cur_section is not None:
                kv = kv_parse(line)
                cur_rec["p50"] = float(kv.get("TOTAL_p50_us", 0))
                cur_rec["p99"] = float(kv.get("TOTAL_p99_us", 0))
                cur_rec["p999"] = float(kv.get("TOTAL_p999_us", 0))
                cur_rec["p9999"] = float(kv.get("TOTAL_p9999_us", 0))
            elif line.startswith("AC_STATS ") and cur_section is not None:
                kv = kv_parse(line)
                cur_rec["async_flush"] = int(kv.get("async_flush", 0))
                cur_rec["flush_coalesced"] = int(kv.get("flush_coalesced", 0))
                cur_rec["dsync_async"] = int(kv.get("dsync_async", 0))
            elif line.startswith("ROCKSDB_RESULT "):
                kv = kv_parse(line)
                k = ("RocksDB", cur_meta.get("fs", ""), cur_meta.get("scope", ""), cur_meta.get("wl", ""), kv.get("backend", ""), cur_meta.get("ac", "0"))
                db_groups[k].append({
                    "ops": float(kv.get("put_ops", 0)) / 1000.0,
                    "tot": float(kv.get("total_ops", 0)) / 1000.0,
                    "p50": float(kv.get("p50_us", 0)),
                    "p99": float(kv.get("p99_us", 0)),
                    "p999": float(kv.get("p999_us", 0)),
                    "cpu": float(kv.get("cpu_us_op", 0)),
                })
            elif line.startswith("SQLITE_RESULT "):
                kv = kv_parse(line)
                k = ("SQLite3", cur_meta.get("fs", ""), f"t{kv.get('tenants', '')}", kv.get("vfs", ""), cur_meta.get("ac", "0"))
                db_groups[k].append({
                    "ops": float(kv.get("tps", 0)) / 1000.0,
                    "p50": float(kv.get("p50_us", 0)),
                    "p99": float(kv.get("p99_us", 0)),
                    "p999": float(kv.get("p999_us", 0)),
                    "cpu": float(kv.get("cpu_us_txn", 0)),
                })

    if cur_section and cur_rec:
        groups[cur_section].append(cur_rec)
    return groups, db_groups


def print_table(title, groups, tag_filter):
    print(f"\n{'='*100}\n {title}\n{'='*100}")
    print(f"{'FS':8s} {'Jobs':4s} {'Mode':22s} {'C':4s} {'AC':3s} {'N':2s} | {'Thr(k/s)':>14s} | {'P99(us)':>9s} {'P9999(us)':>9s} | {'CPU/op':>7s} {'WQ%':>5s} {'Ctx':>5s}")
    print("-" * 100)
    for k in sorted(groups.keys()):
        if k[0] != tag_filter:
            continue
        recs = [r for r in groups[k] if "thr" in r]
        if not recs:
            continue
        tm, ts = mean_std([r["thr"] for r in recs])
        p99, _ = mean_std([r.get("p99", 0) for r in recs])
        p9999, _ = mean_std([r.get("p9999", 0) for r in recs])
        cpu, _ = mean_std([r.get("cpu", 0) for r in recs])
        wq, _ = mean_std([r.get("wq_pct", 0) for r in recs])
        ctx, _ = mean_std([r.get("ctxt", 0) for r in recs])
        _, fs, jobs, ac, mode, conc = k
        print(f"{fs:8s} {jobs:4s} {mode:22s} {conc:4s} {ac:3s} {len(recs):2d} | {tm:7.1f}±{ts:5.1f} | {p99:9.1f} {p9999:9.1f} | {cpu:7.2f} {wq:5.1f} {ctx:5.2f}")


def parse_ledger(path: str, label: str):
    if not os.path.exists(path):
        return
    txt = open(path, "r", encoding="utf-8", errors="replace").read()
    cpu_map = {}
    for m in re.finditer(r"@cpu_ledger_ns\[([^\]]+)\]:\s*(\d+)", txt):
        cpu_map[m.group(1)] = int(m.group(2))
    tot = sum(cpu_map.values())
    print(f"\n--- Full Kernel Thread CPU Ledger: {label} (total_cpu_ms={tot/1e6:.1f}) ---")
    for k in sorted(cpu_map.keys()):
        pct = 100.0 * cpu_map[k] / tot if tot else 0.0
        print(f"  {k:20s}: {cpu_map[k]/1e6:8.2f} ms ({pct:5.2f}%)")
    for m in re.finditer(r"@stage_ns\[([^\]]+)\]:\s*(\d+)", txt):
        st = m.group(1)
        ns = int(m.group(2))
        cm = re.search(rf"@stage_cnt\[{re.escape(st)}\]:\s*(\d+)", txt)
        cnt = int(cm.group(1)) if cm else 0
        avg_us = (ns / cnt) / 1000.0 if cnt else 0.0
        print(f"  Stage {st:26s}: cnt={cnt:8d}, avg={avg_us:6.2f} us")


def parse_ts_csv(path: str, label: str):
    if not os.path.exists(path):
        return
    maxes = []
    with open(path, "r", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            mx = float(row["max_lat_us"])
            if mx > 0:
                maxes.append(mx)
    if not maxes:
        return
    spikes_gt_2ms = sum(1 for x in maxes if x > 2000.0)
    spikes_gt_5ms = sum(1 for x in maxes if x > 5000.0)
    print(f"  M3 Time-Series {label}: buckets={len(maxes)}, median_10ms_max={statistics.median(maxes):.1f}us, p99_bucket_max={sorted(maxes)[int(0.99*(len(maxes)-1))]:.1f}us, peak={max(maxes):.1f}us, buckets>2ms={spikes_gt_2ms}, buckets>5ms={spikes_gt_5ms}")


def main():
    groups, db_groups = parse_perf_log("v2_perf_full_results.txt")
    print_table("1. 80us C=256 5-Trial Fix (Replaces Table 3 1t Row!)", groups, "V2_5T_FIX80US")
    print_table("2. Strong-Baseline Matrix (ext4_fc & XFS, 10us, C=64, 5-Trial)", groups, "V2_MATRIX")
    print_table("3. Pthreads User-Space Group Commit (ext4_fc, 10us, 5-Trial)", groups, "V2_PT_GC")
    print_table("4. Multi-Core Ring Scaling (1, 2, 4 Cores; overwrite_multi & append_multi)", groups, "V2_SCALE")
    print_table("5. Volatile Write-Cache (WCE=1, write back, 20us, ext4_fc & XFS)", groups, "V2_WCE1")

    print(f"\n{'='*100}\n 6. FULL KERNEL THREAD CPU LEDGER & M3 P99.99 TIME-SERIES\n{'='*100}")
    parse_ledger("ledger_ac0.txt", "Vanilla Linux 7.3.9 (ac=0)")
    parse_ledger("ledger_ac15.txt", "AsyncCommit v2 (ac=15)")
    print("\n--- M3 Rollover 10ms Sliding-Window Spike Audit (append_multi C=128, 6s) ---")
    parse_ts_csv("ts_m3_ac0.csv", "Vanilla (ac=0)")
    parse_ts_csv("ts_m3_ac3.csv", "M1+M2 only (ac=3)")
    parse_ts_csv("ts_m3_ac7.csv", "M1+M2+M3 (ac=7)")

    print(f"\n{'='*100}\n 7. REAL OPEN-SOURCE STORAGE ENGINES (RocksDB 8.9.1 & SQLite 3.45.1 WAL)\n{'='*100}")
    for k in sorted(db_groups.keys()):
        recs = db_groups[k]
        om, os_ = mean_std([r["ops"] for r in recs])
        p99, _ = mean_std([r["p99"] for r in recs])
        p999, _ = mean_std([r["p999"] for r in recs])
        cpu, _ = mean_std([r["cpu"] for r in recs])
        print(f"  {str(k):72s} | N={len(recs)} | {om:6.2f}±{os_:4.2f} k/s | P99={p99:7.1f}us P999={p999:7.1f}us | CPU={cpu:5.2f}us")

    if os.path.exists("v2_targeted_fill_results.txt"):
        print(f"\n{'='*100}\n 8. TARGETED FILL: Clean group_commit_uring, 80us RocksDB, & Real ESSD (-O fast_commit & XFS)\n{'='*100}")
        tg = defaultdict(list)
        cur = None
        rec = {}
        for raw in open("v2_targeted_fill_results.txt", encoding="utf-8"):
            s = raw.strip()
            if s.startswith("=== ") and s.endswith(" ==="):
                if cur and rec:
                    tg[cur].append(rec)
                    rec = {}
                hdr = s[4:-4].strip()
                p = hdr.split()
                m = kv_parse(hdr)
                if p[0] in ("V2_GC_URING", "V2_ESSD_FC", "RDB80"):
                    cur = (p[0], m.get("fs", ""), m.get("scope", m.get("mode", "")), m.get("backend", ""), m.get("ac", "0"))
                    rec = {}
                else:
                    cur = None
                continue
            if not cur:
                continue
            if s.startswith("RESULT "):
                d = kv_parse(s)
                rec["thr"] = float(d["throughput_ops"]) / 1000.0
                rec["threads"] = int(d["threads"])
            elif s.startswith("CPU "):
                d = kv_parse(s)
                rec["cpu"] = float(d["total_us_op"])
                rec["wq"] = float(d["iowq_cpu_pct"])
            elif s.startswith("TOTAL_avg_us="):
                d = kv_parse(s)
                rec["p99"] = float(d["TOTAL_p99_us"])
                rec["p999"] = float(d["TOTAL_p999_us"])
            elif s.startswith("AC_STATS "):
                d = kv_parse(s)
                rec["fc_ep"] = int(d.get("fc_epochs", 0))
                rec["aflush"] = int(d.get("async_flush", 0))
                rec["fcoal"] = int(d.get("flush_coalesced", 0))
                rec["dsync"] = int(d.get("dsync_async", 0))
            elif s.startswith("ROCKSDB_RESULT "):
                d = kv_parse(s)
                rec["thr"] = float(d["put_ops"]) / 1000.0
                rec["p99"] = float(d["p99_us"])
                rec["p999"] = float(d["p999_us"])
                rec["cpu"] = float(d["cpu_us_op"])
        if cur and rec:
            tg[cur].append(rec)
        for k in sorted(tg.keys()):
            rs = [r for r in tg[k] if "thr" in r]
            if not rs:
                continue
            tm, ts = mean_std([r["thr"] for r in rs])
            p99, _ = mean_std([r.get("p99", 0) for r in rs])
            p999, _ = mean_std([r.get("p999", 0) for r in rs])
            cpu, _ = mean_std([r.get("cpu", 0) for r in rs])
            wq, _ = mean_std([r.get("wq", 0) for r in rs])
            extra = ""
            if k[0] == "V2_ESSD_FC":
                fe = int(statistics.mean(r.get("fc_ep", 0) for r in rs))
                af = int(statistics.mean(r.get("aflush", 0) for r in rs))
                fc = int(statistics.mean(r.get("fcoal", 0) for r in rs))
                extra = f" | fc_ep={fe} aflush={af} fcoal={fc}"
            print(f"  {str(k):62s} N={len(rs)} | {tm:7.2f}±{ts:5.2f} k/s | P99={p99:8.1f} P999={p999:8.1f} | CPU={cpu:5.2f} WQ={wq:4.1f}%{extra}")


if __name__ == "__main__":
    main()
