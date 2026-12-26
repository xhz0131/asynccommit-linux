import re, sys

import os, sys
path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.environ.get("DATA_DIR", "data/results"), "sweep_results.txt")
with open(path, "r", encoding="utf-8", errors="ignore") as f:
    text = f.read()

blocks = text.split("=== RUN: ")
rows = []
for b in blocks[1:]:
    lines = [l.strip() for l in b.splitlines() if l.strip()]
    header = lines[0]
    m_h = re.match(r"(\S+)\s+mode=(\S+)\s+conc=(\d+)\s+extra=(.*?)\s*===", header)
    if not m_h:
        continue
    label, mode, conc, extra = m_h.group(1), m_h.group(2), int(m_h.group(3)), m_h.group(4).strip()
    d = {"label": label, "mode": mode, "conc": conc, "extra": extra}
    for l in lines[1:]:
        if l.startswith(("RESULT ", "CPU ", "TOTAL_", "WRITE_", "FSYNC_")):
            for tok in l.split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    d[k] = v
        elif l.endswith(" commits"):
            d["fc_commits"] = l.split()[0]
        elif l.endswith(" ineligible"):
            d["fc_inelig"] = l.split()[0]
        elif l.endswith(" avg_commit_time"):
            d["fc_avg_us"] = l.split()[0]
    rows.append(d)

print(f"Total parsed runs: {len(rows)}\n")
print(f"{'Label':26s} {'Mode':15s} {'C':>4s} {'Thr(k/s)':>9s} {'T_p50':>8s} {'T_p99':>8s} {'T_p999':>8s} {'W_p99':>8s} {'F_p99':>8s} {'CPU/op':>7s} {'Main':>6s} {'ioWQ':>6s} {'WQ%':>5s} {'Ctx/op':>6s} {'Thr#':>4s} {'FC_c':>7s} {'FC_in':>6s} {'FC_us':>6s}")
print("-" * 168)
for r in rows:
    thr = float(r.get("throughput_ops", 0)) / 1000.0
    print(f"{r['label']:26s} {r['mode']:15s} {int(r['conc']):4d} {thr:9.2f} "
          f"{r.get('TOTAL_p50_us','-'):>8s} {r.get('TOTAL_p99_us','-'):>8s} {r.get('TOTAL_p999_us','-'):>8s} "
          f"{r.get('WRITE_p99_us','-'):>8s} {r.get('FSYNC_p99_us','-'):>8s} "
          f"{r.get('total_us_op','-'):>7s} {r.get('main_us_op','-'):>6s} {r.get('iowq_us_op','-'):>6s} "
          f"{r.get('iowq_cpu_pct','-'):>5s} {r.get('ctxt_per_op','-'):>6s} {r.get('threads','-'):>4s} "
          f"{r.get('fc_commits','-'):>7s} {r.get('fc_inelig','-'):>6s} {r.get('fc_avg_us','-'):>6s}")
