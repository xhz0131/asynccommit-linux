#!/usr/bin/env python3
"""Parse Phase 1 benchmark & trace_v3 outputs into clean tables and CSV."""
import csv
import pathlib
import re
import sys


def parse_bench(path: str):
    text = pathlib.Path(path).read_text(encoding="utf-8", errors="ignore")
    blocks = text.split("=== RUN: ")
    rows = []
    for b in blocks[1:]:
        lines = [l.strip() for l in b.splitlines() if l.strip()]
        header = lines[0]
        m = re.match(
            r"(\S+)\s+trial=(\d+)\s+engine=(\S+)\s+mode=(\S+)\s+conc=(\d+)\s+extra=(.*?)\s*===",
            header,
        )
        if not m:
            continue
        d = {
            "label": m.group(1),
            "trial": int(m.group(2)),
            "engine": m.group(3),
            "mode": m.group(4),
            "conc": int(m.group(5)),
            "extra": m.group(6).strip(),
        }
        inelig_reasons = []
        in_fc = False
        for l in lines[1:]:
            if l.startswith("--- FC_INFO ---"):
                in_fc = True
                continue
            if l.startswith(("RESULT ", "CPU ", "TOTAL_", "WRITE_", "FSYNC_", "READ_")):
                for tok in l.split():
                    if "=" in tok:
                        k, v = tok.split("=", 1)
                        d[k] = v
            elif in_fc:
                if l.endswith(" commits"):
                    d["fc_commits"] = l.split()[0]
                elif l.endswith(" ineligible"):
                    d["fc_inelig"] = l.split()[0]
                elif l.endswith(" avg_commit_time"):
                    d["fc_avg_us"] = l.split()[0]
                elif ":" in l and not l.startswith("fc "):
                    parts = l.split(":")
                    if len(parts) == 2 and parts[1].strip().isdigit() and int(parts[1].strip()) > 0:
                        inelig_reasons.append(f"{parts[0].strip()}={parts[1].strip()}")
        if inelig_reasons:
            d["fc_reasons"] = ";".join(inelig_reasons)
        rows.append(d)

    print(f"Parsed {len(rows)} Phase 1 runs from {path}\n")
    hdr = (
        f"{'Label':26s} {'Eng':8s} {'Mode':19s} {'C':>4s} {'Thr(k/s)':>9s} "
        f"{'T_p50':>8s} {'T_p99':>8s} {'R_p99':>7s} {'CPU/op':>7s} "
        f"{'WQ%':>5s} {'Steal%':>6s} {'Ctx/op':>6s} {'Thr#':>4s} {'FC_c':>7s} {'FC_in':>5s}"
    )
    print(hdr)
    print("-" * len(hdr))
    for r in rows:
        thr = float(r.get("throughput_ops", 0)) / 1000.0
        steal = float(r.get("steal_pct", 0))
        flag = "!" if steal >= 1.0 else " "
        print(
            f"{r['label']:26s} {r['engine']:8s} {r['mode']:19s} {int(r['conc']):4d} {thr:9.2f} "
            f"{r.get('TOTAL_p50_us','-'):>8s} {r.get('TOTAL_p99_us','-'):>8s} {r.get('READ_p99_us','-'):>7s} "
            f"{r.get('total_us_op','-'):>7s} {r.get('iowq_cpu_pct','-'):>5s} {r.get('steal_pct','-'):>5s}{flag} "
            f"{r.get('ctxt_per_op','-'):>6s} {r.get('threads','-'):>4s} "
            f"{r.get('fc_commits','-'):>7s} {r.get('fc_inelig','-'):>5s}"
        )

    csv_path = pathlib.Path(path).with_suffix(".csv")
    if rows:
        keys = sorted({k for r in rows for k in r.keys()})
        with open(csv_path, "w", newline="", encoding="utf-8") as f:
            w = csv.DictWriter(f, fieldnames=keys)
            w.writeheader()
            w.writerows(rows)
        print(f"\nSaved structured CSV -> {csv_path}")


def parse_trace(path: str):
    text = pathlib.Path(path).read_text(encoding="utf-8", errors="ignore")
    cases = text.split("TRACE CASE: ")
    print(f"\n=== TRACE_V3 KERNEL BREAKDOWN ({len(cases) - 1} CASES) ===\n")
    for c in cases[1:]:
        title = c.splitlines()[0].strip()
        d = {}
        for l in c.splitlines():
            if l.startswith(("RESULT ", "CPU ", "TOTAL_", "WRITE_", "FSYNC_")):
                for tok in l.split():
                    if "=" in tok:
                        k, v = tok.split("=", 1)
                        d[k] = v

        def get_val(name):
            m = re.search(rf"^@{re.escape(name)}:\s*(\d+)\s*$", c, re.M)
            return int(m.group(1)) if m else 0

        def get_map(name):
            return dict((k, int(v)) for k, v in re.findall(rf"^@{re.escape(name)}\[([^\]]+)\]:\s*(\d+)\s*$", c, re.M))

        submits = get_map("submit_ops")
        punts = get_map("punt_ops")
        sched_sum = get_map("iowq_sched_sum_ns")
        sched_cnt = get_map("iowq_sched_cnt")
        ext4_err = get_map("ext4_wr_err")
        ext4_ok = get_map("ext4_wr_ok")
        rq_ops = get_map("rq_ops")

        bio_cnt = get_val("bio_cnt")
        bio_avg = (get_val("bio_sum_ns") / bio_cnt / 1000.0) if bio_cnt else 0.0
        io_fsync_cnt = get_val("io_fsync_cnt")
        io_fsync_avg = (get_val("io_fsync_sum_ns") / io_fsync_cnt / 1000.0) if io_fsync_cnt else 0.0
        fww_cnt = get_val("fww_cnt")
        fww_avg = (get_val("fww_sum_ns") / fww_cnt / 1000.0) if fww_cnt else 0.0
        fc_cnt = get_val("ext4_fc_cnt")
        fc_avg = (get_val("ext4_fc_sum_ns") / fc_cnt / 1000.0) if fc_cnt else 0.0
        jbd2_cnt = get_val("jbd2_wait_cnt")
        jbd2_avg = (get_val("jbd2_wait_sum_ns") / jbd2_cnt / 1000.0) if jbd2_cnt else 0.0
        rwsem_cnt = get_val("rwsem_cnt")
        rwsem_avg = (get_val("rwsem_sum_ns") / rwsem_cnt / 1000.0) if rwsem_cnt else 0.0
        uniq_wq = get_val("unique_iowq_tids")

        w_sub = submits.get("WRITE", 0)
        f_sub = submits.get("FSYNC", 0)
        w_punt = sum(v for k, v in punts.items() if k.startswith("WRITE,"))
        f_punt = sum(v for k, v in punts.items() if k.startswith("FSYNC,"))

        sched_avgs = {op: round(sched_sum.get(op, 0) / cnt / 1000.0, 1) for op, cnt in sched_cnt.items() if cnt}

        print(f"--- {title} ---")
        print(
            f"  Bench: thr={float(d.get('throughput_ops', 0))/1000:.2f}k/s "
            f"T_avg={d.get('TOTAL_avg_us')}us T_p99={d.get('TOTAL_p99_us')}us "
            f"CPU={d.get('total_us_op')}us/op (WQ={d.get('iowq_cpu_pct')}%, steal={d.get('steal_pct')}%) "
            f"ctxt/op={d.get('ctxt_per_op')} uniq_iowq={uniq_wq}"
        )
        print(
            f"  Punts: WRITE={w_punt}/{w_sub} ({(100.0*w_punt/w_sub) if w_sub else 0:.1f}%), "
            f"FSYNC={f_punt}/{f_sub} ({(100.0*f_punt/f_sub) if f_sub else 0:.1f}%)"
        )
        print(f"  ext4_file_write_iter: err(is_wq,ret)={ext4_err}, ok(is_wq)={ext4_ok}")
        print(f"  io-wq sched delay avg(us): {sched_avgs}")
        print(
            f"  FS exec avg(us): io_fsync={io_fsync_avg:.1f} fww={fww_avg:.1f} "
            f"ext4_fc={fc_avg:.1f} jbd2_wait={jbd2_avg:.1f}(n={jbd2_cnt}) "
            f"rwsem_slow={rwsem_avg:.1f}(n={rwsem_cnt})"
        )
        print(f"  Block BIO (ptr-tracked): cnt={bio_cnt} avg={bio_avg:.1f}us rwbs={rq_ops}")
        fcm = re.search(r"--- FC_INFO ---\n(.*?)\n--- BPFTRACE ---", c, re.S)
        if fcm:
            fc_lines = [x.strip() for x in fcm.group(1).splitlines() if x.strip()]
            nonzero = [x for x in fc_lines if not x.endswith(": 0")]
            print(f"  FC_INFO (non-zero): {' | '.join(nonzero[:10])}")
        print()


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: python3 parse_phase1.py <phase1_bench.txt> [phase1_trace.txt]")
        sys.exit(1)
    parse_bench(sys.argv[1])
    if len(sys.argv) >= 3 and pathlib.Path(sys.argv[2]).exists():
        parse_trace(sys.argv[2])
