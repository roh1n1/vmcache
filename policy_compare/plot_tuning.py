#!/usr/bin/env python3
"""Plot the batch-tuning results: one panel per policy, throughput (left) and SSD KB per transaction (right) vs batch.
Usage: python3 policy_compare/plot_tuning.py <tuning_dir>   (reads tuning_table.csv and best_batch.csv, writes tuning_plot.png)"""
import csv, os, sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

d = sys.argv[1]
rows = list(csv.DictReader(open(os.path.join(d, "tuning_table.csv"))))
best = {r["policy"]: int(r["batch"]) for r in csv.DictReader(open(os.path.join(d, "best_batch.csv")))}
pols = list(dict.fromkeys(r["policy"] for r in rows))
fig, axes = plt.subplots(2, 5, figsize=(18, 7), sharey=True)
ymax = max(float(r["tx_per_s"]) for r in rows) * 1.15
for ax, p in zip(axes.flat, pols):
    rs = [r for r in rows if r["policy"] == p]
    b = [int(r["batch"]) for r in rs]; tx = [float(r["tx_per_s"]) for r in rs]; kb = [float(r["ssd_kb_per_tx"]) for r in rs]
    ax.plot(b, tx, "o-", color="tab:blue")
    ax.plot(best[p], tx[b.index(best[p])], "*", color="gold", markeredgecolor="k", markersize=18, zorder=5)
    ax.set_xscale("log", base=2); ax.set_xticks(b); ax.set_xticklabels(b)
    ax.set_ylim(0, ymax); ax.set_title(f"{p} (best {best[p]})"); ax.grid(alpha=.3)
    a2 = ax.twinx(); a2.plot(b, kb, "s--", color="tab:red", alpha=.7); a2.set_ylim(50, 90)
    if ax in axes[:, -1]: a2.set_ylabel("SSD KB per tx (red)")
    else: a2.set_yticklabels([])
for ax in axes[:, 0]: ax.set_ylabel("tx/s (blue)")
for ax in axes[1]: ax.set_xlabel("promotion batch")
fig.suptitle("Promotion batch tuning, 12 GB DRAM + 12 GB remote, last third of 300 s runs (star = chosen)")
fig.tight_layout()
out = os.path.join(d, "tuning_plot.png"); fig.savefig(out, dpi=130); print(out)
