import os
#!/usr/bin/env python3
"""Parse m23_eval_results.txt into structured summary tables."""
import re, sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.environ.get("DATA_DIR", "data/results"), "m23_eval_results_v8.txt")
with open(path, "r", encoding="utf-8", errors="replace") as f:
    text = f.read()

# 1. Parse M23_RUN blocks
run_blocks = re.split(r"=== M23_RUN ", text)[1:]
runs = []
for b in run_blocks:
    lines = b.splitlines()
    hdr = lines[0]
    m_hdr = re.search(r"ac_mode=(\d+) label=(\S+) mode=(\S+) conc=(\d+) extra=(.*?) ===", hdr)
    if not m_hdr:
        continue
    rec = {
        "ac": int(m_hdr.group(1)),
        "label": m_hdr.group(2),
        "mode": m_hdr.group(3),
        "conc": int(m_hdr.group(4)),
        "extra": m_hdr.group(5).strip(),
    }
    for ln in lines[1:12]:
        if ln.startswith("RESULT "):
            for k, v in re.findall(r"(\w+)=([\d.]+)", ln):
                rec[k] = float(v)
        elif ln.startswith("CPU "):
            for k, v in re.findall(r"(\w+)=([\d.]+)", ln):
                rec[k] = float(v)
        elif ln.startswith("TOTAL_avg_us="):
            for k, v in re.findall(r"(\w+)=([\d.]+)", ln):
                rec[k] = float(v)
        elif ln.startswith("WRITE_avg_us="):
            for k, v in re.findall(r"(\w+)=([\d.]+)", ln):
                rec[k] = float(v)
        elif ln.startswith("FSYNC_avg_us="):
            for k, v in re.findall(r"(\w+)=([\d.]+)", ln):
                rec[k] = float(v)
        elif ln.startswith("fast_done="):
            for k, v in re.findall(r"(\w+)=(\d+)", ln):
                rec[k] = int(v)
    runs.append(rec)

print("### 1. 4-STEP ABLATION (10us null_blk)")
print(f"{'Label':<22} {'Mode':<16} {'C':>3} {'AC':>2} | {'Thr(k/s)':>8} {'TotP50':>7} {'TotP99':>8} {'WrAvg':>7} {'FsAvg':>7} | {'CPU/op':>6} {'WQ%':>5} {'Ctx/op':>6} {'Thr#':>4} | {'FC_ep':>6} {'FC_co':>7} {'FB':>5}")
print("-" * 135)
for r in runs:
    if r["label"].startswith("ablation_") or r["label"].startswith("smoke_"):
        print(
            f"{r['label']:<22} {r['mode']:<16} {r['conc']:>3} {r['ac']:>2} | "
            f"{r.get('throughput_ops',0)/1000:>8.1f} {r.get('TOTAL_p50_us',0):>7.1f} {r.get('TOTAL_p99_us',0):>8.1f} "
            f"{r.get('WRITE_avg_us',0):>7.1f} {r.get('FSYNC_avg_us',0):>7.1f} | "
            f"{r.get('total_us_op',0):>6.2f} {r.get('iowq_cpu_pct',0):>5.1f} {r.get('ctxt_per_op',0):>6.2f} {int(r.get('threads',0)):>4} | "
            f"{r.get('fc_epochs',0):>6} {r.get('fc_coalesced',0):>7} {r.get('fallbacks',0):>5}"
        )

print("\n### 2. LATENCY SWEEP (30us & 80us null_blk)")
print(f"{'Label':<12} {'Mode':<16} {'C':>3} {'AC':>2} | {'Thr(k/s)':>8} {'TotP50':>8} {'TotP99':>8} {'WrAvg':>8} {'FsAvg':>8} | {'CPU/op':>6} {'WQ%':>5} {'Ctx/op':>6} {'Thr#':>4}")
print("-" * 115)
for r in runs:
    if r["label"].startswith("lat_"):
        print(
            f"{r['label']:<12} {r['mode']:<16} {r['conc']:>3} {r['ac']:>2} | "
            f"{r.get('throughput_ops',0)/1000:>8.1f} {r.get('TOTAL_p50_us',0):>8.1f} {r.get('TOTAL_p99_us',0):>8.1f} "
            f"{r.get('WRITE_avg_us',0):>8.1f} {r.get('FSYNC_avg_us',0):>8.1f} | "
            f"{r.get('total_us_op',0):>6.2f} {r.get('iowq_cpu_pct',0):>5.1f} {r.get('ctxt_per_op',0):>6.2f} {int(r.get('threads',0)):>4}"
        )

# 3. Parse FIO_RUN blocks
print("\n### 3. STANDARD FIO DROP-IN (10us null_blk)")
fio_blocks = re.split(r"=== FIO_RUN ", text)[1:]
print(f"{'Type':<14} {'QD':>3} {'AC':>2} | {'IOPS(k)':>8} {'BW(MB/s)':>8} {'ClatAvg':>8} {'ClatP99':>8} | {'AC_STATS'}")
print("-" * 115)
for fb in fio_blocks:
    lines = fb.splitlines()
    m = re.search(r"type=(\S+) ac_mode=(\d+) iodepth=(\d+)", lines[0])
    if not m:
        continue
    ftype, ac, qd = m.group(1), int(m.group(2)), int(m.group(3))
    terse = [l for l in lines if l.startswith("3;")]
    stats = [l for l in lines if l.startswith("fast_done=")]
    if terse:
        cols = terse[0].split(";")
        # fio terse v3 write fields:
        # col 47=write_bw(KB/s), 48=write_iops, 80=write_clat_mean(us), 81+=percentiles
        w_bw = float(cols[47]) / 1024.0
        w_iops = float(cols[48]) / 1000.0
        w_clat_avg = float(cols[80])
        p99 = 0.0
        for c in cols[82:102]:
            if c.startswith("99.000000%="):
                p99 = float(c.split("=")[1])
        st = stats[0].strip() if stats else ""
        print(f"{ftype:<14} {qd:>3} {ac:>2} | {w_iops:>8.1f} {w_bw:>8.1f} {w_clat_avg:>8.1f} {p99:>8.1f} | {st}")

# 4. Parse M23_TRACE blocks
print("\n### 4. eBPF TRACE_V3.BT DOUBLE-PUNT BREAKDOWN (10us, C=256)")
trace_blocks = re.split(r"M23_TRACE ", text)[1:]
for tb in trace_blocks:
    lines = tb.splitlines()
    print("\n>>> " + lines[0])
    for ln in lines[1:]:
        if ln.startswith(("RESULT ", "CPU ", "TOTAL_avg", "WRITE_avg", "FSYNC_avg", "@", "fast_done", "async_flush", "flush_coalesced", "fc_leader", "fc_coalesced", "fc_epochs", "fallbacks")):
            print("  " + ln)
        if ln.startswith("=== ") or ln.startswith("--- FINAL"):
            break
