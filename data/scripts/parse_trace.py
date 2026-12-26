import re

import os, sys
path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.environ.get("DATA_DIR", "data/results"), "trace_results.txt")
with open(path, "r", encoding="utf-8", errors="ignore") as f:
    text = f.read()

# Split TRACE CASE blocks and WORKERS_TEST blocks
trace_part, *workers_part = text.split("CONTROL: iowq_max_workers sweep")

cases = trace_part.split("TRACE CASE: ")
print("=== BPFTRACE KERNEL BREAKDOWN (12 CASES) ===\n")

for c in cases[1:]:
    lines = c.splitlines()
    title = lines[0].strip()
    d = {"title": title}
    # Parse RESULT, CPU, TOTAL, WRITE, FSYNC
    for l in lines:
        if l.startswith(("RESULT ", "CPU ", "TOTAL_", "WRITE_", "FSYNC_")):
            for tok in l.split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    d[k] = v

    # Parse bpftrace scalar maps
    def get_val(name):
        m = re.search(rf"^@{re.escape(name)}:\s*(\d+)\s*$", c, re.M)
        return int(m.group(1)) if m else 0

    def get_map(name):
        return re.findall(rf"^@{re.escape(name)}\[([^\]]+)\]:\s*(\d+)\s*$", c, re.M)

    submits = dict((k, int(v)) for k, v in get_map("submit_ops"))
    punts = dict((k, int(v)) for k, v in get_map("punt_ops"))
    sched_sum = dict((k, int(v)) for k, v in get_map("iowq_sched_sum_ns"))
    sched_cnt = dict((k, int(v)) for k, v in get_map("iowq_sched_cnt"))
    write_comm = dict((k, int(v)) for k, v in get_map("io_write_comm"))
    rq_ops = dict((k, int(v)) for k, v in get_map("rq_ops"))
    sched_sw = dict((k, int(v)) for k, v in get_map("sched_sw"))

    bio_cnt = get_val("bio_cnt")
    bio_avg = (get_val("bio_sum_ns") / bio_cnt / 1000.0) if bio_cnt else 0.0
    cqe_cnt = get_val("cqe_return_cnt")
    cqe_avg = (get_val("cqe_return_sum_ns") / cqe_cnt / 1000.0) if cqe_cnt else 0.0
    fww_cnt = get_val("fww_cnt")
    fww_avg = (get_val("fww_sum_ns") / fww_cnt / 1000.0) if fww_cnt else 0.0
    ext4_sync_cnt = get_val("ext4_sync_cnt")
    ext4_sync_avg = (get_val("ext4_sync_sum_ns") / ext4_sync_cnt / 1000.0) if ext4_sync_cnt else 0.0
    ext4_fc_cnt = get_val("ext4_fc_cnt")
    ext4_fc_avg = (get_val("ext4_fc_sum_ns") / ext4_fc_cnt / 1000.0) if ext4_fc_cnt else 0.0
    jbd2_cnt = get_val("jbd2_wait_cnt")
    jbd2_avg = (get_val("jbd2_wait_sum_ns") / jbd2_cnt / 1000.0) if jbd2_cnt else 0.0
    xfs_cnt = get_val("xfs_sync_cnt")
    xfs_avg = (get_val("xfs_sync_sum_ns") / xfs_cnt / 1000.0) if xfs_cnt else 0.0
    io_fsync_cnt = get_val("io_fsync_cnt")
    io_fsync_avg = (get_val("io_fsync_sum_ns") / io_fsync_cnt / 1000.0) if io_fsync_cnt else 0.0
    rwsem_cnt = get_val("rwsem_cnt")
    rwsem_avg = (get_val("rwsem_sum_ns") / rwsem_cnt / 1000.0) if rwsem_cnt else 0.0
    rwsem_tot_ms = get_val("rwsem_sum_ns") / 1e6
    uniq_wq = get_val("unique_iowq_tids")

    # Compute punt rates
    w_sub = submits.get("WRITE", 0)
    f_sub = submits.get("FSYNC", 0)
    w_punt = sum(v for k, v in punts.items() if k.startswith("WRITE,"))
    f_punt = sum(v for k, v in punts.items() if k.startswith("FSYNC,"))
    w_punt_pct = (100.0 * w_punt / w_sub) if w_sub else 0.0
    f_punt_pct = (100.0 * f_punt / f_sub) if f_sub else 0.0

    # Opcode 23 = WRITE (IORING_OP_WRITE=23), Opcode 3 = FSYNC (IORING_OP_FSYNC=3)
    sched_avgs = {}
    for op, cnt in sched_cnt.items():
        sched_avgs[op] = sched_sum.get(op, 0) / cnt / 1000.0 if cnt else 0.0

    # Parse histograms for key metrics to get approximate p99 bucket
    def hist_p99(map_name):
        m = re.search(rf"^@{re.escape(map_name)}(?:\[[^\]]*\])?:\s*\n((?:\[[^\n]+\n)+)", c, re.M)
        if not m:
            return "-"
        buckets = []
        tot = 0
        for line in m.group(1).splitlines():
            bm = re.match(r"(\[[^\]]+\))\s+(\d+)|(\[\d+\])\s+(\d+)", line.strip())
            if bm:
                rng = bm.group(1) or bm.group(3)
                cnt = int(bm.group(2) or bm.group(4))
                buckets.append((rng, cnt))
                tot += cnt
        if tot == 0:
            return "-"
        acc = 0
        for rng, cnt in buckets:
            acc += cnt
            if acc >= tot * 0.99:
                return rng
        return buckets[-1][0]

    def hist_p99_keyed(map_name, key):
        m = re.search(rf"^@{re.escape(map_name)}\[{re.escape(key)}\]:\s*\n((?:\[[^\n]+\n)+)", c, re.M)
        if not m:
            return "-"
        buckets = []
        tot = 0
        for line in m.group(1).splitlines():
            bm = re.match(r"(\[[^\]]+\))\s+(\d+)|(\[\d+\])\s+(\d+)", line.strip())
            if bm:
                rng = bm.group(1) or bm.group(3)
                cnt = int(bm.group(2) or bm.group(4))
                buckets.append((rng, cnt))
                tot += cnt
        if tot == 0:
            return "-"
        acc = 0
        for rng, cnt in buckets:
            acc += cnt
            if acc >= tot * 0.99:
                return rng
        return buckets[-1][0]

    print(f"--- {title} ---")
    print(f"  Bench: thr={float(d.get('throughput_ops',0))/1000:.2f}k/s, T_avg={d.get('TOTAL_avg_us')}us, T_p99={d.get('TOTAL_p99_us')}us, W_avg={d.get('WRITE_avg_us')}us, F_avg={d.get('FSYNC_avg_us')}us")
    print(f"  CPU:   tot={d.get('total_us_op')}us/op, main={d.get('main_us_op')}us, iowq={d.get('iowq_us_op')}us ({d.get('iowq_cpu_pct')}%), ctxt/op={d.get('ctxt_per_op')}, uniq_iowq_tids={uniq_wq}")
    print(f"  Punts: WRITE={w_punt}/{w_sub} ({w_punt_pct:.1f}%), FSYNC={f_punt}/{f_sub} ({f_punt_pct:.1f}%), detail={punts}")
    print(f"  io-wq sched delay (queue->exec): avg={ {k: round(v,1) for k,v in sched_avgs.items()} } us, p99(op3/FSYNC)={hist_p99_keyed('iowq_sched_lat_us','3')}, p99(op23/WRITE)={hist_p99_keyed('iowq_sched_lat_us','23')}")
    print(f"  FS exec avg: io_fsync={io_fsync_avg:.1f}us (p99={hist_p99('io_fsync_lat_us')}), fww={fww_avg:.1f}us, ext4_sync={ext4_sync_avg:.1f}us, ext4_fc={ext4_fc_avg:.1f}us (p99={hist_p99('ext4_fc_lat_us')}), jbd2_wait={jbd2_avg:.1f}us (n={jbd2_cnt}), xfs_sync={xfs_avg:.1f}us")
    print(f"  CQE return (fsync_ret->cqe): avg={cqe_avg:.1f}us (p99={hist_p99('cqe_return_lat_us')})")
    print(f"  rwsem_down_write_slowpath: cnt={rwsem_cnt} ({rwsem_cnt/max(f_sub,1):.2f}/commit), avg={rwsem_avg:.1f}us, p99={hist_p99('rwsem_lat_us')}, total_wait={rwsem_tot_ms:.1f}ms")
    print(f"  Block BIO: cnt={bio_cnt} ({bio_cnt/max(f_sub,1):.2f}/commit), avg={bio_avg:.1f}us (p99={hist_p99('bio_lat_us')}), rwbs={rq_ops}")
    # Also FC_INFO
    fcm = re.search(r"--- FC_INFO ---\n(.*?)\n--- BPFTRACE ---", c, re.S)
    if fcm:
        fc_lines = [x.strip() for x in fcm.group(1).splitlines() if x.strip()][:5]
        print(f"  FC_INFO: {' | '.join(fc_lines)}")
    print()

if workers_part:
    print("=== WORKERS_TEST CONTROL (ext4_fc 10us C=256) ===")
    print(f"{'Mode':15s} {'MaxW':>5s} {'Thr#':>5s} {'Thr(k/s)':>9s} {'T_p50':>9s} {'T_p99':>9s} {'T_p999':>9s} {'W_p99':>9s} {'F_p99':>9s} {'CPU/op':>7s} {'ioWQ':>7s} {'WQ%':>5s} {'Ctx/op':>7s}")
    print("-" * 125)
    wblocks = workers_part[0].split("=== WORKERS_TEST ")
    for wb in wblocks[1:]:
        lines = [l.strip() for l in wb.splitlines() if l.strip()]
        hm = re.match(r"mode=(\S+)\s+conc=(\d+)\s+max_workers=(\d+)", lines[0])
        if not hm: continue
        mode, conc, mw = hm.group(1), hm.group(2), hm.group(3)
        d = {}
        for l in lines[1:]:
            if l.startswith(("RESULT ", "CPU ", "TOTAL_", "WRITE_", "FSYNC_")):
                for tok in l.split():
                    if "=" in tok:
                        k, v = tok.split("=", 1)
                        d[k] = v
        thr = float(d.get("throughput_ops", 0)) / 1000.0
        print(f"{mode:15s} {mw:>5s} {d.get('threads','-'):>5s} {thr:9.2f} "
              f"{d.get('TOTAL_p50_us','-'):>9s} {d.get('TOTAL_p99_us','-'):>9s} {d.get('TOTAL_p999_us','-'):>9s} "
              f"{d.get('WRITE_p99_us','-'):>9s} {d.get('FSYNC_p99_us','-'):>9s} "
              f"{d.get('total_us_op','-'):>7s} {d.get('iowq_us_op','-'):>7s} {d.get('iowq_cpu_pct','-'):>5s} {d.get('ctxt_per_op','-'):>7s}")
