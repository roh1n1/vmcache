#!/usr/bin/env python3
"""Put the charts of two policy_compare sweeps side by side in one PDF (one chart per page).

Usage (from anywhere):
  python3 policy_compare/make_comparison_pdf.py <left results folder> <right results folder> <out.pdf> \
      [--left-label TEXT] [--right-label TEXT]
Folders are names under policy_compare/results/ or full paths. Each must already have
plots_round1_300s/ (made by plot_policy_compare.py).

It takes the charts listed in CHARTS below. Charts 03 (SSD writes), 07 (writes per
transaction) and 11 (transactions per swap) are left out on purpose: the write charts
are all zero, and 11 duplicates 04 (page swaps).
"""
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.image as mpimg
import matplotlib.pyplot as plt
from matplotlib.backends.backend_pdf import PdfPages

CHARTS = ["01_throughput", "02_ssd_read", "04_migrations", "05_throughput_over_time",
          "06_reads_per_tx", "08_reads_per_tx_over_time", "09_reads_per_tx_late", "10_tx_per_ssd_read"]


def resolve(d):
    base = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
    return d if os.path.isdir(d) else os.path.join(base, d)


def main():
    args = sys.argv[1:]
    labels = {"--left-label": "left", "--right-label": "right"}
    for flag in list(labels):
        if flag in args:
            i = args.index(flag)
            labels[flag] = args[i + 1]
            del args[i:i + 2]
    if len(args) != 3:
        sys.exit(__doc__)
    left, right, out = resolve(args[0]), resolve(args[1]), args[2]
    with PdfPages(out) as pdf:
        for name in CHARTS:
            fig = plt.figure(figsize=(17, 5.0))
            for i, (folder, label) in enumerate(((left, labels["--left-label"]), (right, labels["--right-label"]))):
                path = os.path.join(folder, "plots_round1_300s", name + ".png")
                ax = fig.add_axes([0.005 + i * 0.5, 0.0, 0.49, 0.90])
                ax.imshow(mpimg.imread(path))
                ax.axis("off")
                fig.text(0.25 + i * 0.5, 0.94, label, ha="center", va="center", fontsize=16, fontweight="bold")
            pdf.savefig(fig)
            plt.close(fig)
    print("wrote", out, f"({len(CHARTS)} pages)")


if __name__ == "__main__":
    main()
