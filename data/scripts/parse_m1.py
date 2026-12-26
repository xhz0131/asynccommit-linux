import re

import os, sys
path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.environ.get("DATA_DIR", "data/results"), "m1_eval_results.txt")
with open(path, "r", encoding="utf-8", errors="ignore") as f:
    text = f.read()

print("=== BENCH_URING: VANILLA (mode=0) vs ASYNCCOMMIT M1 (mode=1) ===")
print(f"{'Label':22s} {'Mode':17s} {'C':>4s} {'M':>2s} {'Thr(k/s)':>9s} {'T_p50':>8s} {'T_p99':>8s} {'F_p50':>8s} {'F_p99':>8s} {'CPU/op':>7s} {'WQ%':>5s} {'Ctx/op':>6s} {'Thr#':>4s} {'Stats'}")
print("-" * 165)

blocks = re.split(r"=== M1_RUN ", text)
for b in blocks[1:]:
    lines = [l.strip() for l in b.splitlines() if l.strip()]
    hm = re.match(r"ac_mode=(\d+)\s+label=(\S+)\s+mode=(\S+)\s+conc=(\d+)\s+extra=(.*?)\s*===", lines[0])
    if not hm:
        continue
    acm, label, mode, conc, extra = hm.group(1), hm.group(2), hm.group(3), int(hm.group(4)), hm.group(5)
    d = {}
    ac_stats = ""
    for i, l in enumerate(lines[1:], 1):
        if l.startswith(("RESULT ", "CPU ", "TOTAL_", "WRITE_", "FSYNC_")):
            for tok in l.split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    d[k] = v
        elif l == "--- AC_STATS ---" and i + 1 < len(lines):
            ac_stats = lines[i + 1]
    thr = float(d.get("throughput_ops", 0)) / 1000.0
    print(f"{label:22s} {mode:17s} {conc:4d} {acm:>2s} {thr:9.2f} "
          f"{d.get('TOTAL_p50_us','-'):>8s} {d.get('TOTAL_p99_us','-'):>8s} "
          f"{d.get('FSYNC_p50_us','-'):>8s} {d.get('FSYNC_p99_us','-'):>8s} "
          f"{d.get('total_us_op','-'):>7s} {d.get('iowq_cpu_pct','-'):>5s} "
          f"{d.get('ctxt_per_op','-'):>6s} {d.get('threads','-'):>4s} {ac_stats}")

print("\n=== FIO DROP-IN BENCHMARK (10us null_blk, O_DIRECT randwrite 4k fdatasync=1) ===")
fio_blocks = re.split(r"=== FIO_RUN ", text)
for fb in fio_blocks[1:]:
    lines = [l.strip() for l in fb.splitlines() if l.strip()]
    hm = re.match(r"ac_mode=(\d+)\s+iodepth=(\d+)", lines[0])
    if not hm: continue
    acm, qd = hm.group(1), hm.group(2)
    terse = [l for l in lines[1:] if l.startswith("3;fio-")]
    stats = ""
    for i, l in enumerate(lines):
        if l == "--- FIO_AC_STATS ---" and i + 1 < len(lines):
            stats = lines[i + 1]
    if terse:
        cols = terse[0].split(";")
        # fio terse v3 write fields start at index 47:
        # 48=w_bw_kb, 49=w_iops, ..., clat percentiles at 62..81, cpu_usr=87, cpu_sys=88, ctx=89
        w_iops = float(cols[48]) if len(cols) > 48 else 0
        p50 = p99 = p999 = "-"
        for c in cols:
            if c.startswith("50.000000%="): p50 = c.split("=")[1]
            elif c.startswith("99.000000%="): p99 = c.split("=")[1]
            elif c.startswith("99.900000%="): p999 = c.split("=")[1]
        print(f"  iodepth={qd:>3s} ac_mode={acm} | write_IOPS={w_iops/1000:7.2f}k/s | clat_p50={p50}us p99={p99}us p999={p999}us | {stats}")

print("\n=== EBPF TRACE_V3 VERIFICATION (10us C=256 O_DIRECT+fdatasync) ===")
tblocks = re.split(r"M1_TRACE ", text)
for tb in tblocks[1:]:
    lines = tb.splitlines()
    hdr = lines[0].strip()
    d = {}
    for l in lines:
        if l.startswith(("RESULT ", "CPU ", "TOTAL_", "WRITE_", "FSYNC_")):
            for tok in l.split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    d[k] = v
    def gm(k):
        m = re.search(rf"^@{re.escape(k)}:\s*(\d+)\s*$", tb, re.M)
        return int(m.group(1)) if m else 0
    ws = gm("submit_ops[WRITE]"); fs = gm("submit_ops[FSYNC]")
    wp = gm("punt_ops[WRITE, 0]") + gm("punt_ops[WRITE, 1]")
    fp = gm("punt_ops[FSYNC, 0]") + gm("punt_ops[FSYNC, 1]")
    wq_f = gm("iowq_sched_sum_ns[3]") / max(gm("iowq_sched_cnt[3]"), 1) / 1000.0
    wq_w = gm("iowq_sched_sum_ns[23]") / max(gm("iowq_sched_cnt[23]"), 1) / 1000.0
    u_wq = gm("unique_iowq_tids")
    print(f"  {hdr}")
    print(f"    Thr={float(d.get('throughput_ops',0))/1000:.2f}k/s T_p99={d.get('TOTAL_p99_us')}us F_p50={d.get('FSYNC_p50_us')}us F_p99={d.get('FSYNC_p99_us')}us CPU={d.get('total_us_op')}us (WQ={d.get('iowq_cpu_pct')}%) ctxt/op={d.get('ctxt_per_op')}")
    print(f"    WRITE punt={wp}/{ws} ({100*wp/max(ws,1):.2f}%), FSYNC punt={fp}/{fs} ({100*fp/max(fs,1):.2f}%), uniq_iowq={u_wq}, sched_avg(W={wq_w:.1f}us, F={wq_f:.1f}us)")
