#!/usr/bin/env python3
"""Pick the best promotion batch size for each policy from a tuning run.

Usage:  python3 policy_compare/pick_best_batch.py <tuning.csv> [out_dir]
tuning.csv has one line per trial: policy,batch,results_folder  (written by tune_batch.sh).
Writes tuning_table.csv (every trial) and best_batch.csv (one line per policy) next to tuning.csv
(or in out_dir) and prints both.

Rule (agreed with Yeasir's "tune each policy to perform best"):
  1. Metric = throughput (tx/s) over the LAST THIRD of the run, so the early climb does not count.
  2. Every batch within 5% of the best throughput is a candidate (noise on identical runs is about 2%).
  3. Among the candidates take the lowest SSD reads per transaction (also last third).
  4. If candidates are still within 2% on reads, take the smaller batch (it moves fewer pages).
  5. If the winner is the largest batch tried, say so: the optimum may be higher (trying the next power of 2 is optional).
Python 3, standard library only.
"""
import csv
import os
import sys


def last_third(path):
    """-> (tx per second, SSD KB per transaction) over the last third of a vmcache-n log."""
    rows, header = [], None
    for line in open(path, errors="replace"):
        line = line.strip()
        if line.startswith("ts,tx,"):
            header = line.split(",")
        elif header and line[:1].isdigit() and line.count(",") == len(header) - 1:
            p = line.split(",")
            rows.append((float(p[1]), float(p[2])))   # tx, rmb
    if len(rows) < 30:
        return None
    tail = rows[len(rows) * 2 // 3:]
    tx = sum(t for t, _ in tail)
    if tx <= 0:
        return None
    return tx / len(tail), sum(r for _, r in tail) * 1024.0 / tx


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    src = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.dirname(os.path.abspath(src))
    trials = {}   # policy -> {batch: (tx, kb)}
    for pol, batch, folder in csv.reader(open(src)):
        log = os.path.join(folder, "logs", f"{pol}_run1.log")
        m = last_third(log) if os.path.exists(log) else None
        if m is None:
            print(f"warning: no usable result for {pol} batch {batch} ({log})")
            continue
        trials.setdefault(pol, {})[int(batch)] = m
    with open(os.path.join(out, "tuning_table.csv"), "w") as f:
        f.write("policy,batch,tx_per_s,ssd_kb_per_tx\n")
        for pol, d in trials.items():
            for b in sorted(d):
                f.write(f"{pol},{b},{d[b][0]:.1f},{d[b][1]:.2f}\n")
    best = {}
    for pol, d in trials.items():
        top = max(tx for tx, _ in d.values())
        cands = {b: v for b, v in d.items() if v[0] >= 0.95 * top}
        min_kb = min(kb for _, kb in cands.values())
        close = sorted(b for b, (_, kb) in cands.items() if kb <= 1.02 * min_kb)
        best[pol] = close[0]
    with open(os.path.join(out, "best_batch.csv"), "w") as f:
        f.write("policy,batch,tx_per_s,ssd_kb_per_tx\n")
        for pol, b in best.items():
            f.write(f"{pol},{b},{trials[pol][b][0]:.1f},{trials[pol][b][1]:.2f}\n")
    print(f"{'policy':11} {'best':>5}  curve (batch: tx/s | KB/tx)")
    for pol, b in best.items():
        d = trials[pol]
        curve = "  ".join(f"{k}:{d[k][0]:.0f}|{d[k][1]:.0f}" for k in sorted(d))
        edge = "   <- largest batch tried (optional: try the next power of 2)" if b == max(d) and len(d) > 1 else ""
        print(f"{pol:11} {b:>5}  {curve}{edge}")
    print(f"\nwrote {out}/tuning_table.csv and {out}/best_batch.csv")


if __name__ == "__main__":
    main()
