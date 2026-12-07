#!/usr/bin/env python3
"""Plot the output of run_policy_compare.sh: one PNG per stat, plus summary.csv.

Usage (from anywhere):
    python3 policy_compare/plot_policy_compare.py [results_dir] [--max-run N] [--tag NAME] [--only-run]
results_dir defaults to the newest policy_compare/results/<timestamp>/.
All ten policies are always drawn; one with no usable run (not run, crashed or
timed out) shows "no data". --only-run draws just the policies that were run.
--max-run N uses only runs 1..N (e.g. 1 for "round 1" of an interleaved sweep);
--tag NAME replaces the default round name. Output goes to plots_<round>_<RUNFOR>s/ and
summary_<round>_<RUNFOR>s.csv, e.g. plots_round2_150s/ for a sweep of 2 runs of 150 s each.

Reads <results_dir>/logs/<policy>_run<k>.log (vmcache-n output) and writes
<results_dir>/plots_<round>_<RUNFOR>s/*.png and <results_dir>/summary_<round>_<RUNFOR>s.csv. Needs matplotlib.

Charts (chart design: the dataviz skill's rules, light surface):
  01 throughput            bars, mean of the runs, dots = individual runs
  02 SSD read MB/s         bars
  03 SSD write MB/s        bars
  04 page swaps/s          bars; promotions/s, since each promotion swaps with a demotion
  05 throughput over time  small multiples, one panel per policy
  06 reads per transaction bars (KB of SSD reads per tx, the paper's "effectiveness")
  07 writes per transaction bars (KB of SSD writes per tx, the paper's "write awareness")
  08 reads per tx over time small multiples, 5-second sliding window (shows the warm-up)
  09 reads per tx, late     bars, last third of each run (less warm-up than chart 06)
Clock is the baseline and is drawn gray; the other policies are blue.
"""
import csv
import glob
import math
import os
import re
import sys
from collections import OrderedDict

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.patches import PathPatch  # noqa: E402
from matplotlib.path import Path  # noqa: E402

# ---- design tokens (light surface; palette.md of the dataviz skill) ----------
SURFACE, INK, INK2 = "#ffffff", "#191919", "#666666"
GRID, AXIS = "#e7e7e7", "#c2c2c2"
BLUE, ORANGE, GRAY = "#257de0", "#f47230", "#b3b3b3"
BASELINE_POLICY = "clock"
# Left-to-right order in every chart: the order the policies were implemented in; unknown names go last.
CANONICAL_ORDER = ["clock", "random", "lru", "leanevict", "lru2", "arc", "cflru", "lruwsr", "hyperbolic", "watt"]

DPI = 200
CSS_W, CSS_H = 1000, 520           # figure size in "css px"; every px spec below is in these units
PXPT = 0.72                         # points per css px (figure is 10 in wide = 1000 css px at 100 dpi)
plt.rcParams.update({
    "font.family": "sans-serif",
    "font.sans-serif": ["Inter", "Helvetica", "Arial", "DejaVu Sans"],
    "text.color": INK, "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2,
})


def pt(css_px):
    return css_px * PXPT


# ---- parsing -----------------------------------------------------------------
ROW = re.compile(r"^\d+,\d+,")
AVG = re.compile(r"^Avg ([^:]+):\s*([-+0-9.eE]+)")


def parse_log(path):
    """-> (rows, avg). rows: list of (ts, tx, rmb, wmb, remote_occ); avg: dict of 'Avg ...' lines."""
    rows, avg = [], {}
    with open(path, errors="replace") as f:
        for line in f:
            if ROW.match(line):
                c = line.strip().split(",")
                if len(c) >= 19:
                    rows.append((int(c[0]), float(c[1]), float(c[2]), float(c[3]), float(c[10])))
            else:
                m = AVG.match(line)
                if m:
                    avg[m.group(1)] = float(m.group(2))
    return rows, avg


def load(results, max_run=None, only_run=False):
    runs = OrderedDict()   # policy -> list of dict(avg=..., rows=...)
    order = []
    runs_csv = os.path.join(results, "runs.csv")
    if os.path.exists(runs_csv):
        for r in csv.reader(open(runs_csv)):
            if r and r[0] not in order:
                order.append(r[0])
    for p in sorted(glob.glob(os.path.join(results, "logs", "*_run*.log"))):
        m = re.match(r"(.+)_run(\d+)\.log$", os.path.basename(p))
        if m and m.group(1) not in order:
            order.append(m.group(1))
    if not only_run:   # a policy that was not run still gets its place, as "no data"
        order += [p for p in CANONICAL_ORDER if p not in order]
    order.sort(key=lambda p: (CANONICAL_ORDER.index(p) if p in CANONICAL_ORDER else len(CANONICAL_ORDER), p))
    for pol in order:
        runs[pol] = []
        for p in sorted(glob.glob(os.path.join(results, "logs", f"{pol}_run*.log"))):
            if max_run is not None and int(re.search(r"_run(\d+)\.log$", p).group(1)) > max_run:
                continue
            rows, avg = parse_log(p)
            if "TX/s" in avg and rows:
                runs[pol].append({"avg": avg, "rows": rows})
            else:
                print(f"warning: {os.path.basename(p)} has no result (crashed or timed out), skipped")
    return runs


# ---- stats -------------------------------------------------------------------
def per_run(runs, fn):
    out = OrderedDict()
    for pol, rs in runs.items():
        vals = []
        for r in rs:
            v = fn(r["avg"])
            if v is not None and not math.isnan(v):
                vals.append(v)
        out[pol] = vals
    return out


def kb_per_tx(a, key):
    tx = a.get("TX/s", 0)
    return a.get(key, 0) * 1024.0 / tx if tx > 0 else None


STATS = [  # file, title, subtitle, axis label, extractor
    ("01_throughput", "Throughput", "transactions per second, higher is better", "tx/s", lambda a: a.get("TX/s")),
    ("02_ssd_read", "SSD reads", "MB/s read from SSD, lower means fewer misses", "MB/s", lambda a: a.get("Read MB/s")),
    ("03_ssd_write", "SSD writes", "MB/s written to SSD, lower means fewer write-backs", "MB/s", lambda a: a.get("Write MB/s")),
    ("06_reads_per_tx", "SSD reads per transaction", "KB read from SSD per transaction, lower is better", "KB/tx", lambda a: kb_per_tx(a, "Read MB/s")),
    ("07_writes_per_tx", "SSD writes per transaction", "KB written to SSD per transaction, lower is better", "KB/tx", lambda a: kb_per_tx(a, "Write MB/s")),
    ("12_remote_reads", "Remote-memory reads", "page reads served from remote memory per second (empty for logs made before these counters existed)", "reads/s", lambda a: a.get("Remote Reads/s")),
    ("13_remote_writes", "Remote-memory writes", "page writes served from remote memory per second (empty for logs made before these counters existed)", "writes/s", lambda a: a.get("Remote Writes/s")),
]


# ---- drawing helpers ---------------------------------------------------------
def fmt_val(v):
    if v == 0:
        return "0"
    if v >= 10000:
        return f"{v / 1000:.0f}K"
    if v >= 1000:
        return f"{v / 1000:.1f}K"
    if v >= 100:
        return f"{v:.0f}"
    if v >= 10:
        return f"{v:.1f}"
    return f"{v:.2f}"


def fmt_tick(v, _pos=None):
    if v >= 10000:
        return f"{v / 1000:g}K"
    return f"{v:,.0f}" if v == int(v) else f"{v:g}"


def nice_max(v):
    if v <= 0:
        return 1.0
    mag = 10 ** math.floor(math.log10(v))
    for m in (1, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10):
        if v <= m * mag:
            return m * mag
    return 10 * mag


def rounded_bar(ax, x0, x1, h, rx, ry, color):
    """Bar from the baseline (square) up to h with 4px-rounded top corners, in data units."""
    k = 0.5523
    ry = min(ry, h)
    P = [(x0, 0), (x0, h - ry),
         (x0, h - ry + k * ry), (x0 + rx - k * rx, h), (x0 + rx, h),
         (x1 - rx, h),
         (x1 - rx + k * rx, h), (x1, h - ry + k * ry), (x1, h - ry),
         (x1, 0), (x0, 0)]
    C = [Path.MOVETO, Path.LINETO,
         Path.CURVE4, Path.CURVE4, Path.CURVE4,
         Path.LINETO,
         Path.CURVE4, Path.CURVE4, Path.CURVE4,
         Path.LINETO, Path.CLOSEPOLY]
    ax.add_patch(PathPatch(Path(P, C), facecolor=color, edgecolor="none", zorder=3))


def new_figure(title, subtitle, config_line):
    fig = plt.figure(figsize=(CSS_W / 100, CSS_H / 100), dpi=DPI, facecolor=SURFACE)
    L, R, T, B = 0.085, 0.985, 0.80, 0.16
    ax = fig.add_axes([L, B, R - L, T - B], facecolor=SURFACE)
    fig.text(0.02, 0.945, title, fontsize=15, fontweight="bold", color=INK, ha="left", va="center")
    fig.text(0.02, 0.895, subtitle, fontsize=10, color=INK2, ha="left", va="center")
    fig.text(0.02, 0.025, config_line, fontsize=8, color=INK2, ha="left", va="center")
    ax_w, ax_h = CSS_W * (R - L), CSS_H * (T - B)
    return fig, ax, ax_w, ax_h


def style_axes(ax, ylabel):
    for s in ("top", "right", "left"):
        ax.spines[s].set_visible(False)
    ax.spines["bottom"].set_color(AXIS)
    ax.spines["bottom"].set_linewidth(pt(1))
    ax.yaxis.grid(True, color=GRID, linewidth=pt(1), linestyle="-", zorder=0)
    ax.set_axisbelow(True)
    ax.tick_params(axis="both", length=0, labelsize=9)
    ax.tick_params(axis="x", labelsize=10, pad=6)
    ax.set_ylabel(ylabel, fontsize=9, color=INK2)
    ax.yaxis.set_major_formatter(matplotlib.ticker.FuncFormatter(fmt_tick))
    ax.yaxis.set_major_locator(matplotlib.ticker.MaxNLocator(5))


def run_dots(ax, x, vals):
    if len(vals) > 1:   # one run: the dot would sit on the bar tip and add nothing
        ax.plot([x] * len(vals), vals, linestyle="none", marker="o", markersize=pt(8),
                markerfacecolor=INK, markeredgecolor=SURFACE, markeredgewidth=pt(2), zorder=5)


def bar_chart(data, title, subtitle, ylabel, path, config_line):
    pols = list(data.keys())
    n = len(pols)
    fig, ax, ax_w, ax_h = new_figure(title, subtitle, config_line)
    means = {p: (sum(v) / len(v) if v else None) for p, v in data.items()}
    top = max([max(v) for v in data.values() if v] + [0])
    ymax = nice_max(top * 1.12)
    ax.set_xlim(-0.5, n - 0.5)
    ax.set_ylim(0, ymax)
    dx, dy = n / ax_w, ymax / ax_h           # data units per css px
    bw = 24 * dx
    for i, p in enumerate(pols):
        if means[p] is None:
            ax.text(i, ymax * 0.02, "no data", ha="center", va="bottom", fontsize=8, color=INK2, zorder=4)
            continue
        h = means[p]
        if h > 0:
            rounded_bar(ax, i - bw / 2, i + bw / 2, h, 4 * dx, 4 * dy, GRAY if p == BASELINE_POLICY else BLUE)
        run_dots(ax, i, data[p])
        ax.text(i, max(data[p] + [h]) + 8 * dy, fmt_val(h), ha="center", va="bottom", fontsize=9, color=INK, zorder=6)
    ax.set_xticks(range(n))
    ax.set_xticklabels(pols)
    style_axes(ax, ylabel)
    fig.savefig(path, dpi=DPI, facecolor=SURFACE)
    plt.close(fig)


def small_multiples_chart(series, title, subtitle, ylabel, path, config_line, ymax):
    """One panel per policy: its line in blue, every other policy in gray. series: policy -> [(x, y)]."""
    pols = list(series.keys())
    ncol = 5
    nrow = max(1, math.ceil(len(pols) / ncol))
    fig, axes = plt.subplots(nrow, ncol, figsize=(CSS_W * 1.2 / 100, (150 * nrow + 120) / 100), dpi=DPI,
                             sharex=True, sharey=True, facecolor=SURFACE, squeeze=False)
    fig.subplots_adjust(left=0.065, right=0.985, top=1 - 78 / (150 * nrow + 120), bottom=0.12, wspace=0.12, hspace=0.45)
    fig.text(0.02, 1 - 24 / (150 * nrow + 120), title, fontsize=15, fontweight="bold", ha="left", va="center")
    fig.text(0.02, 1 - 50 / (150 * nrow + 120), subtitle, fontsize=10, color=INK2, ha="left", va="center")
    fig.text(0.02, 0.025, config_line, fontsize=8, color=INK2, ha="left", va="center")
    for k, p in enumerate(pols):
        ax = axes[k // ncol][k % ncol]
        for q, sr in series.items():
            if q != p and sr:
                ax.plot([t for t, _ in sr], [v for _, v in sr], color=GRAY, linewidth=pt(1), alpha=0.5, zorder=2)
        if series[p]:
            ax.plot([t for t, _ in series[p]], [v for _, v in series[p]], color=BLUE, linewidth=pt(2),
                    solid_capstyle="round", solid_joinstyle="round", zorder=4)
        else:
            ax.text(0.5, 0.5, "no data", transform=ax.transAxes, ha="center", va="center", fontsize=8, color=INK2)
        ax.set_title(p, fontsize=10, color=INK, loc="left", pad=6)
        ax.set_ylim(0, ymax)
        for sp in ("top", "right", "left"):
            ax.spines[sp].set_visible(False)
        ax.spines["bottom"].set_color(AXIS)
        ax.spines["bottom"].set_linewidth(pt(1))
        ax.yaxis.grid(True, color=GRID, linewidth=pt(1), linestyle="-")
        ax.set_axisbelow(True)
        ax.tick_params(length=0, labelsize=8, labelbottom=True)   # sharex hides them otherwise
        ax.yaxis.set_major_formatter(matplotlib.ticker.FuncFormatter(fmt_tick))
        ax.yaxis.set_major_locator(matplotlib.ticker.MaxNLocator(3))
        if k % ncol == 0:
            ax.set_ylabel(ylabel, fontsize=8, color=INK2)
        if k + ncol >= len(pols):   # nothing below this panel
            ax.set_xlabel("seconds", fontsize=8, color=INK2)
    for k in range(len(pols), nrow * ncol):
        axes[k // ncol][k % ncol].axis("off")
    fig.savefig(path, dpi=DPI, facecolor=SURFACE)
    plt.close(fig)


def over_time_chart(runs, path, config_line):
    """Throughput per second, mean of the runs."""
    series = OrderedDict()
    for p in runs:
        by_ts = {}
        for r in runs[p]:
            for ts, tx, *_ in r["rows"]:
                by_ts.setdefault(ts, []).append(tx)
        series[p] = sorted((ts, sum(v) / len(v)) for ts, v in by_ts.items())
    ymax = nice_max(max([tx for s in series.values() for _, tx in s] + [1]) * 1.05)
    small_multiples_chart(series, "Throughput over time",
                          "tx/s per second of the run, mean of the runs; the other policies in gray for comparison",
                          "tx/s", path, config_line, ymax)


def reads_over_time_chart(runs, path, config_line, window=5):
    """SSD KB read per transaction over a sliding window of `window` seconds, mean of the runs.
    Falls during the run as memory warms up; a policy that misses less ends lower."""
    series = OrderedDict()
    allv = []
    for p in runs:
        by_ts = {}
        for r in runs[p]:
            rows = r["rows"]
            for i, (ts, *_rest) in enumerate(rows):
                w = rows[max(0, i - window + 1):i + 1]
                tx = sum(x[1] for x in w)
                if tx > 0:
                    by_ts.setdefault(ts, []).append(sum(x[2] for x in w) * 1024.0 / tx)
        series[p] = sorted((ts, sum(v) / len(v)) for ts, v in by_ts.items())
        allv += [v for _, v in series[p]]
    allv.sort()
    cap = allv[int(0.97 * (len(allv) - 1))] if allv else 1.0   # a window with almost no transactions would flatten the rest
    ymax = nice_max(cap * 1.1)
    small_multiples_chart(series, "SSD reads per transaction over time",
                          f"KB read from SSD per transaction, {window}-second sliding window, mean of the runs; the other policies in gray",
                          "KB/tx", path, config_line, ymax)


def late_reads_per_tx(runs):
    """policy -> per-run KB read per transaction over the last third of the run (after the warm-up)."""
    out = OrderedDict()
    for p, rs in runs.items():
        vals = []
        for r in rs:
            rows = r["rows"]
            start = (max(x[0] for x in rows) + 1) * 2 // 3
            tx = sum(x[1] for x in rows if x[0] >= start)
            if tx > 0:
                vals.append(sum(x[2] for x in rows if x[0] >= start) * 1024.0 / tx)
        out[p] = vals
    return out


def write_summary(runs, results, tag=None):
    cols = [("throughput_tx_s", lambda a: a.get("TX/s")), ("ssd_read_MB_s", lambda a: a.get("Read MB/s")),
            ("ssd_write_MB_s", lambda a: a.get("Write MB/s")), ("promotions_s", lambda a: a.get("Promotions/s")),
            ("demotions_s", lambda a: a.get("Demotions/s")), ("reads_KB_per_tx", lambda a: kb_per_tx(a, "Read MB/s")),
            ("writes_KB_per_tx", lambda a: kb_per_tx(a, "Write MB/s"))]
    path = os.path.join(results, "summary_" + tag + ".csv" if tag else "summary.csv")
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["policy", "runs"] + [f"{n}_{s}" for n, _ in cols for s in ("mean", "min", "max")])
        for pol, rs in runs.items():
            row = [pol, len(rs)]
            for _, fn in cols:
                v = [x for x in (fn(r["avg"]) for r in rs) if x is not None]
                row += [f"{sum(v) / len(v):.4g}", f"{min(v):.4g}", f"{max(v):.4g}"] if v else ["", "", ""]
            w.writerow(row)
    return path


def main():
    base = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
    args = sys.argv[1:]
    max_run = tag = None
    if "--max-run" in args:
        i = args.index("--max-run"); max_run = int(args[i + 1]); del args[i:i + 2]
    if "--tag" in args:
        i = args.index("--tag"); tag = args[i + 1]; del args[i:i + 2]
    only_run = "--only-run" in args
    if only_run:
        args.remove("--only-run")
    if args:
        results = args[0]
    else:
        dirs = sorted(d for d in glob.glob(os.path.join(base, "*")) if os.path.isdir(d))
        if not dirs:
            sys.exit("no results found; run policy_compare/run_policy_compare.sh first")
        results = dirs[-1]
    runs = load(results, max_run, only_run)
    if not any(runs.values()):
        sys.exit(f"no usable logs in {results}/logs")
    cfg = {}
    cfg_path = os.path.join(results, "config.txt")
    if os.path.exists(cfg_path):
        for line in open(cfg_path):
            if "=" in line:
                k, v = line.strip().split("=", 1)
                cfg[k] = v
    n_runs = max(len(r) for r in runs.values())
    # Output names say which runs and how long they were, so charts of different sweeps are not confused:
    # plots_round2_150s/ = both rounds of a sweep with 150 s runs; --max-run 1 gives plots_round1_150s/.
    name = (tag or f"round{max_run if max_run is not None else n_runs}") + (f"_{cfg['RUNFOR']}s" if cfg.get("RUNFOR") else "")
    plots_dir = "plots_" + name
    os.makedirs(os.path.join(results, plots_dir), exist_ok=True)
    config_line = (f"TPC-C, {cfg.get('DATASIZE', '?')} warehouses, DRAM {cfg.get('PHYSGB', '?')} GB + remote "
                   f"{cfg.get('REMOTEGB', '?')} GB + SSD, {cfg.get('THREADS', '?')} threads, {cfg.get('RUNFOR', '?')} s per run, "
                   f"up to {n_runs} runs per policy (dots = single runs)")

    for fname, title, sub, ylabel, fn in STATS:
        bar_chart(per_run(runs, fn), title, sub, ylabel, os.path.join(results, plots_dir, fname + ".png"), config_line)
    bar_chart(per_run(runs, lambda a: a.get("Promotions/s")),
              "Page swaps between tiers",
              "pages per second swapped between DRAM and remote memory (every page promoted pushes one out)",
              "swaps/s", os.path.join(results, plots_dir, "04_migrations.png"), config_line)
    bar_chart(per_run(runs, lambda a: a.get("TX/s", 0) * 1000.0 / a["Promotions/s"] if a.get("Promotions/s", 0) > 0 else None),
              "Transactions per 1000 page swaps",
              "transactions completed for every 1000 pages swapped between DRAM and remote memory, higher is better",
              "tx per 1000 swaps", os.path.join(results, plots_dir, "11_tx_per_swap.png"), config_line)
    # 4 KB pages: 1 MB = 256 page reads. This is 1000 / (reads_KB_per_tx / 4), the inverse of chart 06.
    bar_chart(per_run(runs, lambda a: a.get("TX/s", 0) * 1000.0 / (a["Read MB/s"] * 256) if a.get("Read MB/s", 0) > 0 else None),
              "Transactions per 1000 SSD page reads",
              "transactions completed for every 1000 pages read from SSD, higher is better",
              "tx per 1000 reads", os.path.join(results, plots_dir, "10_tx_per_ssd_read.png"), config_line)
    over_time_chart(runs, os.path.join(results, plots_dir, "05_throughput_over_time.png"), config_line)
    reads_over_time_chart(runs, os.path.join(results, plots_dir, "08_reads_per_tx_over_time.png"), config_line)
    bar_chart(late_reads_per_tx(runs), "SSD reads per transaction, last third of the run",
              "KB read from SSD per transaction after the warm-up, lower is better",
              "KB/tx", os.path.join(results, plots_dir, "09_reads_per_tx_late.png"), config_line)
    print("wrote", write_summary(runs, results, name))
    print("wrote", len(STATS) + 6, "plots to", os.path.join(results, plots_dir))


if __name__ == "__main__":
    main()
