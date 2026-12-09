#!/usr/bin/env python3
"""Main figures for the final 2 hour runs, Tx/s on the y axis (one run per policy, cold start).
Usage (from the repo root): python3 policy_compare/plot_final_txs.py <merged results folder>
  e.g. python3 policy_compare/plot_final_txs.py policy_compare/results/final_9policies
Reads <folder>/logs/<policy>_run1.log, writes <folder>/plots_main/:
  tx_per_s_final.png            bars: mean tx/s over the whole run, ranked
  tx_per_s_over_time_final.png  one panel per policy, 60 s moving average; dashed line = first eviction
"""
import csv, glob, os, sys
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

BLUE, INK, MUTED, GRID, AXIS = "#257de0", "#191919", "#666666", "#e7e7e7", "#c2c2c2"
SMOOTH = 60  # seconds

folder = sys.argv[1]
out = os.path.join(folder, "plots_main"); os.makedirs(out, exist_ok=True)
runs = {}
for path in sorted(glob.glob(os.path.join(folder, "logs", "*_run1.log"))):
    pol = os.path.basename(path).split("_run1")[0]
    rows = [l.rstrip("\n").split(",") for l in open(path) if l[:1].isdigit()]
    ts = np.array([int(r[0]) for r in rows]); tx = np.array([float(r[1]) for r in rows])
    ev = np.array([float(r[13]) for r in rows])
    first = ts[np.argmax(ev > 0)] if (ev > 0).any() else None
    runs[pol] = (ts, tx, first)
for pol, (ts, tx, first) in runs.items():
    print(f"{pol:11s} mean {tx.mean():6.1f} tx/s  n={len(ts)}  first eviction {first}")

def style(ax):
    for s in ("top", "right"): ax.spines[s].set_visible(False)
    for s in ("left", "bottom"): ax.spines[s].set_color(AXIS)
    ax.tick_params(colors=MUTED, labelsize=9); ax.grid(axis="y", color=GRID, lw=0.8); ax.set_axisbelow(True)

# 1. ranked bars
order = sorted(runs, key=lambda p: -runs[p][1].mean())
fig, ax = plt.subplots(figsize=(10, 4.8), dpi=200)
vals = [runs[p][1].mean() for p in order]
bars = ax.bar(order, vals, color=BLUE, width=0.62)
for b, v in zip(bars, vals):
    ax.text(b.get_x() + b.get_width() / 2, v + 2, f"{v:.0f}", ha="center", va="bottom", fontsize=10, color=INK)
ax.set_ylabel("transactions per second", color=MUTED); ax.set_ylim(0, max(vals) * 1.15); style(ax)
fig.text(0.125, 0.945, "Throughput by policy, 2 hour runs from an empty cache", fontsize=13, fontweight="bold", color=INK)
fig.text(0.125, 0.895, "TPC-C, 185 GB, 12 GB DRAM + 12 GB remote, 8 threads, each policy at its tuned batch. Mean over the whole run, one run per policy.",
         fontsize=8.5, color=MUTED)
fig.subplots_adjust(top=0.84); fig.savefig(os.path.join(out, "tx_per_s_final.png")); plt.close(fig)

# 2. over time, small multiples
n = len(order); cols = 5 if n > 9 else 3; rows_n = (n + cols - 1) // cols
fig, axes = plt.subplots(rows_n, cols, figsize=(4 * cols, 2.6 * rows_n + 0.9), dpi=200, sharex=True, sharey=True)
for ax, pol in zip(axes.flat, order):
    ts, tx, first = runs[pol]
    k = SMOOTH; sm = np.convolve(tx, np.ones(k) / k, mode="valid"); x = ts[k - 1:]
    ax.plot(x, sm, color=BLUE, lw=1.4)
    if first is not None: ax.axvline(first, color=MUTED, ls="--", lw=1)
    ax.set_title(pol, loc="left", fontsize=10, color=INK, fontweight="bold"); style(ax)
for ax in axes.flat[n:]: ax.axis("off")
for ax in axes[-1]: ax.set_xlabel("seconds", color=MUTED)
for ax in axes[:, 0]: ax.set_ylabel("tx/s", color=MUTED)
fig.suptitle("Throughput over time, 2 hour runs from an empty cache", x=0.01, ha="left", fontsize=13, fontweight="bold", color=INK)
fig.text(0.01, 0.935, f"{SMOOTH} s moving average. Dashed line = first eviction to SSD (both memory tiers full).", fontsize=8.5, color=MUTED)
fig.tight_layout(rect=(0, 0, 1, 0.925)); fig.savefig(os.path.join(out, "tx_per_s_over_time_final.png")); plt.close(fig)
print("wrote", out)
