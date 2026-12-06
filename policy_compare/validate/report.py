#!/usr/bin/env python3
"""Check that vmcache-n runs behave the way we expect. Prints PASS / FAIL / INFO per check.

Two modes:
  report.py --sweep <results folder>   offline checks on a policy_compare sweep (no new runs)
  report.py <validation folder>        checks on the small runs made by run_validation.sh
Python 3, standard library only.
"""
import glob
import math
import os
import re
import statistics
import sys

RESULTS = []   # (status, check, detail)


def add(status, check, detail=""):
    RESULTS.append((status, check, detail))


def parse_out(path):
    """-> (per-second rows as dicts, dict of the 'Avg ...' / 'Total TX' summary lines)"""
    rows, summary, header = [], {}, None
    if not os.path.exists(path):
        return rows, summary
    for line in open(path, errors="replace"):
        line = line.strip()
        if line.startswith("ts,tx,"):
            header = line.split(",")
        elif header and re.match(r"^\d+,", line):
            parts = line.split(",")
            if len(parts) == len(header):
                rows.append(dict(zip(header, parts)))
        elif ":" in line and (line.startswith("Avg ") or line.startswith("Total TX")):
            k, v = line.split(":", 1)
            try:
                summary[k.strip()] = float(v.split()[0])
            except ValueError:
                pass
    return rows, summary


def col(rows, name):
    return [float(r[name]) for r in rows]


def read_config(folder):
    cfg = {}
    p = os.path.join(folder, "config.txt")
    if os.path.exists(p):
        for line in open(p):
            if "=" in line:
                k, v = line.strip().split("=", 1)
                cfg[k] = v
    return cfg


# ---- offline checks on a policy_compare sweep ------------------------------------
def check_sweep(folder):
    cfg = read_config(folder)
    runfor = int(cfg.get("RUNFOR", 0) or 0)
    rc = {}
    p = os.path.join(folder, "runs.csv")
    if os.path.exists(p):
        for line in open(p):
            parts = line.strip().split(",")
            if len(parts) == 3:
                rc[(parts[0], parts[1])] = parts[2]
    logs = sorted(glob.glob(os.path.join(folder, "logs", "*_run*.log")))
    if not logs:
        add("FAIL", "sweep has logs", folder)
        return
    for lp in logs:
        name = os.path.basename(lp)[:-4]
        pol, run = re.match(r"(.*)_run(\d+)$", name).groups()
        rows, summ = parse_out(lp)
        text = open(lp, errors="replace").read()
        tag = f"[{name}]"
        add("PASS" if rc.get((pol, run)) == "0" else "FAIL", f"{tag} exit code 0", f"runs.csv says {rc.get((pol, run))}")
        if runfor:
            add("PASS" if len(rows) == runfor else "FAIL", f"{tag} {runfor} stat lines", f"found {len(rows)}")
        if not rows:
            continue
        ds = {r["datasize"] for r in rows}
        add("PASS" if len(ds) == 1 else "FAIL", f"{tag} one data size", ",".join(sorted(ds)))
        dram, rem = col(rows, "dram_occupancy"), col(rows, "remote_occupancy")
        add("PASS" if max(dram) <= 101 and max(rem) <= 101 else "FAIL", f"{tag} pools never over capacity",
            f"max DRAM {max(dram):.1f}%, max remote {max(rem):.1f}%")
        tx = col(rows, "tx")
        if "Total TX" in summ:
            diff = abs(sum(tx) - summ["Total TX"]) / max(summ["Total TX"], 1)
            add("PASS" if diff < 0.02 else "FAIL", f"{tag} per-second tx adds up to Total TX",
                f"sum {sum(tx):.0f} vs {summ['Total TX']:.0f}")
        if "Avg TX/s" in summ and tx:
            absdiff = abs(statistics.mean(tx) - summ["Avg TX/s"])   # the program prints it rounded down to a whole number
            add("PASS" if absdiff < 1.0 or absdiff / max(summ["Avg TX/s"], 1) < 0.03 else "FAIL",
                f"{tag} Avg TX/s matches the per-second rows",
                f"{statistics.mean(tx):.1f} vs {summ['Avg TX/s']:.0f}")
        full = statistics.mean(rem) > 90
        prom, dem, ev = col(rows, "promotions"), col(rows, "demotions"), col(rows, "evictions")
        if full:
            if statistics.mean(prom) > 0:
                diff = abs(statistics.mean(prom) - statistics.mean(dem)) / statistics.mean(prom)
                add("PASS" if diff < 0.10 else "FAIL", f"{tag} promotions ~ demotions when both tiers are full",
                    f"{statistics.mean(prom):.0f}/s vs {statistics.mean(dem):.0f}/s")
            tail = ev[1:]   # the first second still carries the load phase
            add("PASS" if sum(tail) > 0 else "FAIL", f"{tag} evictions to SSD happen when both tiers are full",
                f"avg {statistics.mean(tail) if tail else 0:.0f}/s")
        if cfg.get("WARMUP") == "1":
            add("PASS" if "WARMUP: done" in text else "FAIL", f"{tag} warm-up finished")
        if cfg.get("REUSE_DB") == "1":
            add("PASS" if "SAVE_DB: wrote" in text else "FAIL", f"{tag} database saved")
        bad = re.findall(r"(terminate called|Aborted|VIRTGB is too low|io_setup error|pwrite failed)", text)
        add("PASS" if not bad else "FAIL", f"{tag} no error messages", ",".join(sorted(set(bad))))


# ---- checks on the small runs of run_validation.sh --------------------------------
def kb_per_tx(summ):
    if summ.get("Avg TX/s", 0) <= 0:
        return None
    return summ.get("Avg Read MB/s", 0) * 1024.0 / summ["Avg TX/s"]


def meta_alloc(path):
    try:
        return int(open(path).read().split()[1])
    except (OSError, IndexError, ValueError):
        return None


def check_validation(folder):
    # 1. do the program's read numbers match what the operating system saw?
    p = os.path.join(folder, "iocheck.out")
    if os.path.exists(p):
        rows, summ = parse_out(p)
        io = float(open(os.path.join(folder, "iocheck.iobytes")).read().strip() or 0) / (1024 * 1024)
        reported = sum(col(rows, "rmb")) if rows else 0.0
        diff = abs(io - reported)
        ok = diff <= max(0.15 * max(io, reported), 20.0)
        add("PASS" if ok else "FAIL", "SSD reads: program's counter vs the OS (/proc/PID/io)",
            f"program {reported:.0f} MB, OS {io:.0f} MB (OS includes startup file reads)")
    else:
        add("FAIL", "SSD reads counter cross-check ran", "iocheck.out missing")

    # 2. more cache => fewer reads per transaction, and ~none when everything fits
    sizes = {}
    for f in sorted(glob.glob(os.path.join(folder, "size_*.out"))):
        m = re.match(r"size_(\w+)_(\w+)\.out$", os.path.basename(f))
        tag, pol = m.groups()
        rows, summ = parse_out(f)
        sizes.setdefault(pol, {})[tag] = (kb_per_tx(summ), summ.get("Avg TX/s"))
    order = ["small", "medium", "large"]
    for pol, d in sorted(sizes.items()):
        vals = [d.get(t, (None, None))[0] for t in order]
        detail = ", ".join(f"{t} {v:.1f} KB/tx" if v is not None else f"{t} missing" for t, v in zip(order, vals))
        if None in vals:
            add("FAIL", f"[{pol}] cache-size sweep complete", detail)
            continue
        mono = vals[0] >= vals[1] * 0.95 and vals[1] >= vals[2] * 0.95
        add("PASS" if mono else "FAIL", f"[{pol}] bigger cache => fewer SSD reads per transaction", detail)
        add("PASS" if vals[2] <= max(1.0, 0.05 * vals[0]) else "FAIL",
            f"[{pol}] almost no SSD reads when the whole database fits in memory",
            f"{vals[2]:.2f} KB/tx vs {vals[0]:.1f} at the smallest cache")
    # at the same cache size, TPC-C picks warehouses evenly, so policies should be close (information only)
    for t in order:
        vs = [d[t][0] for d in sizes.values() if t in d and d[t][0] is not None]
        if len(vs) > 1:
            spread = (max(vs) - min(vs)) / max(min(vs), 1e-9) * 100
            add("INFO", f"policies at '{t}' cache: SSD KB/tx spread", f"{spread:.1f}% across {len(vs)} policies")

    # 3. run-to-run noise
    runs = []
    for f in sorted(glob.glob(os.path.join(folder, "noise_*.out"))):
        rows, summ = parse_out(f)
        runs.append((summ.get("Avg TX/s"), kb_per_tx(summ)))
    runs = [r for r in runs if r[0] and r[1]]
    if len(runs) >= 3:
        for label, idx in (("throughput (tx/s)", 0), ("SSD KB per transaction", 1)):
            v = [r[idx] for r in runs]
            cv = statistics.stdev(v) / statistics.mean(v) * 100
            add("PASS" if cv < 15 else "FAIL", f"repeat runs: {label} spread",
                f"CV {cv:.1f}% over {len(v)} runs ({', '.join(f'{x:.1f}' for x in v)}); gaps below about {2 * cv:.0f}% are noise")
    else:
        add("FAIL", "noise runs complete", f"{len(runs)} usable")

    # 4. the saved database stays the same size from run to run, every run exits cleanly
    pristine = meta_alloc(os.path.join(folder, "pristine.meta"))
    growth = []   # (run, % growth, pages per 1000 transactions)
    for f in sorted(glob.glob(os.path.join(folder, "*.meta"))):
        name = os.path.basename(f)[:-5]
        a = meta_alloc(f)
        if name == "pristine" or not a or not pristine:
            continue
        _, summ = parse_out(os.path.join(folder, name + ".out"))
        tx = summ.get("Total TX", 0)
        if tx >= 1000:
            growth.append((name, (a - pristine) / pristine * 100, (a - pristine) / tx * 1000))
    if growth:
        worst = max(g for _, g, _ in growth)   # runs with a big cache do more transactions, so they grow more
        add("INFO", "largest growth of the database in one run", f"{worst:.2f}% (see the next line: growth follows transaction count)")
        per = [p for _, _, p in growth]
        ratio = max(per) / max(min(per), 1e-9)
        add("PASS" if ratio < 1.5 else "FAIL", "database growth is proportional to transactions",
            f"{statistics.median(per):.0f} pages per 1000 tx (about {statistics.median(per) * 4 / 1000:.1f} MB), "
            f"highest/lowest run {ratio:.2f}x")
    else:
        add("FAIL", "database growth could be measured", "no pristine.meta or run metas")
    bad = [os.path.basename(f) for f in glob.glob(os.path.join(folder, "*.rc")) if open(f).read().strip() != "0"]
    add("PASS" if not bad else "FAIL", "every small run exited with code 0", ",".join(bad))


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    if args[0] == "--sweep":
        check_sweep(args[1])
    else:
        check_validation(args[0])
    width = max(len(c) for _, c, _ in RESULTS)
    for status, check, detail in RESULTS:
        print(f"{status:5} {check:<{width}}  {detail}")
    fails = sum(1 for s, _, _ in RESULTS if s == "FAIL")
    print(f"\n{sum(1 for s, _, _ in RESULTS if s == 'PASS')} passed, {fails} failed")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
