# CLAUDE.md

## What this is

Implementation of **vmcache^n**, an *n*-tier (DRAM → remote NUMA → SSD)
virtual-memory-assisted buffer pool, from the DaMoN'26 paper *Virtual-Memory
Assisted Buffer Management In Tiered Memory*
([10.1145/3789237.3809129](https://doi.org/10.1145/3789237.3809129)).

## Which file is which

| Source | Binary | Design | Paper label |
| --- | --- | --- | --- |
| `vmcache-n.cpp` | `vmcache-n` | 3-tier: DRAM → remote NUMA → SSD | `vmcache^n` |
| `vmcache-leis.cpp` | `vmcache-leis` | 2-tier: DRAM → SSD, no NUMA code | `vmcache` |
| `vmcache-n-memtrk.cpp` | `vmcache-n-memtrk` | `vmcache-n` + rdtsc timing | — |

`vmcache-leis.cpp` is identical to upstream `viktorleis/vmcache` HEAD; keep it
that way, it is the paper's baseline.

`vmcache-n` with `REMOTEGB=0` degrades to two tiers but is **not** the same as
`vmcache-leis` — it still carries the tier-bit checks. The baseline curve comes
from `vmcache-leis`.

## Build

`make` builds `vmcache-n` and `vmcache-leis`.
`make vmcache-n-debug` / `make vmcache-n-memtrk` are opt-in.

## Running benchmarks

Each sweeper drives exactly one binary — the name says which:

| Script | Binary | Workload | Output dir |
| --- | --- | --- | --- |
| `bench_sweep_n.sh` | `vmcache-n` | TPC-C / random read | `bench_results/` |
| `bench_sweep_n_ycsb.sh` | `vmcache-n` | YCSB | `bench_results_ycsb/` (absent) |
| `bench_sweep_leis.sh` | `vmcache-leis` | TPC-C / random read | `bench_results/` |

Sweep arrays take `*_LIST` environment overrides:
`REMOTEGB_LIST="8 16 32" ./bench_sweep_n.sh`

Headline figure: `./repro_fig1.sh` (TPC-C) and `./repro_fig2.sh` (random read).
Each runs 5 tiered arms + 1 baseline arm (~1.5 h) and prints the plot command.

## Plotting

`plots/plot_paper.py` (main), `plots/plot_time_breakdown.py` (memtrk data).

**Run from the repo root** — both resolve `bench_results/` and `bench_plots/`
from the CWD, not from `__file__`.

`bench_results/___summary.txt` records which command produced which figure. It
is the only such record; keep it updated.

## Live labs (onboarding)

Interactive walkthroughs of the buffer manager — the fastest way to get someone
new oriented before they read the C++.

| Lab | Link | Source |
| --- | --- | --- |
| `vmcache-leis` — 2-tier | [live lab](https://claude.ai/code/artifact/099ad77d-fa73-4138-b11f-62f998864039) | `_scratch/vmcache_leis_lab.html` |
| `vmcache-n` — 3-tier | [live lab](https://claude.ai/code/artifact/dbc7bc76-e558-4faa-a0c7-fc0d8cd55e2b) | `_scratch/vmcache_n_lab.html` |

Both step a transaction through the B-tree descent (metadata → root → inner →
leaf) and show, per page: check state → make room → fetch → use it.

Identical controls in both, so you learn the interface once:

- **Step ▸** runs one transaction operation; **Run** plays the whole thing;
  **Auto** draws transactions against the real TPC-C mix.
- **❚❚ Pause** (or `Space`) stops mid-flight — mid-descent, mid-eviction, even
  mid page-animation — and resumes exactly there.
- **◀ ▶** (or `←` `→`) step through every recorded state; the **scrubber** slides
  through them; **clicking a numbered plan chip jumps straight to that step**.
  The readout shows `23/51 · op 4` — position in the recording, and which
  transaction step it belongs to.
- **Speed** is Slow / Normal / Fast. Shrink the pools to force eviction.

The 2-tier lab has three bands (virtual address space, DRAM frames, device). The
3-tier lab adds a remote-memory band and exposes `DRAM_READ_RATIO`,
`NUMA_READ_RATIO`, `PROMOTE_BATCH` and `NUMA_MIGRATE_METHOD` as live controls —
switching the migration method between per-page (0, 1) and batched (2, 3) shows
the syscall count collapse for the same number of pages moved, which is the
`move_pages2` argument in one number. Set REMOTE to 0 to collapse it to 2-tier.

Two caveats: artifacts are **private until shared** from the page's share menu,
and the lab sources currently live in the gitignored `_scratch/`, so they do not
travel with a clone. Move them to a tracked `labs/` directory if they are meant
to be part of the handoff.

## Page replacement policies (`page_replacement/`)

`vmcache-n` only. A policy decides *which* resident pages to evict; the
mechanism in `BufferPool::evict` (`vmcache-n.cpp`) locks them, writes dirty
pages back, and demotes or evicts. One policy instance per tier, chosen with
`REPLACEMENT=<name>` (default `clock`). Interface and how to add a policy:
`page_replacement/policy.hpp`. `vmcache-leis.cpp` and `vmcache-n-memtrk.cpp`
do not use it.

Names: `clock random lru leanevict lru2 arc cflru lruwsr hyperbolic watt`.
Compare them on TPC-C in 3-tier (runs each policy `RUNS` times, then plots
throughput, SSD reads/writes, migrations, throughput over time, reads/writes
per transaction): `./policy_compare/run_policy_compare.sh`. Results land in
`policy_compare/results/<timestamp>/` (logs, `summary_round1_300s.csv`,
`plots_round1_300s/`); settings are environment overrides, listed at the top of
the script. It uses a regular `BLOCK` file (default `/tmp/bm`) and refuses block
devices.

`BLOCK` is **overwritten** by the binaries (pages are written from byte 0). The
sweep and repro scripts have no default for it: `check_block.sh` (sourced by
each) refuses an unset `BLOCK` and any block device that is mounted or has a
mounted partition (`ALLOW_MOUNTED_BLOCK=1` overrides). They used to default to
`/dev/nvme0n1`, which on `dbserver2` is the system disk (`/boot`, `/boot/efi`,
and the LVM volume holding `/`). Use a regular file (`truncate -s 20G /tmp/bm`)
or a spare device.

### Paper-scale policy runs (185 GB TPC-C, 32 GB DRAM + 32 GB remote)

- `DATASIZE=1024` is about 185 GB (about 0.18 GB per warehouse). `BLOCK` lives in
  `/ssd_root/pillai37` on a shared disk with about 190 GB free: 190 GB filled it
  once, so stay at 185 GB and delete the file when done.
- **Build once, reuse.** `vmcache-n` (TPC-C only, off by default): `SAVE_DB=1`
  flushes dirty pages and writes `BLOCK.meta` at the end of a run; `LOAD_DB=1`
  skips the load and restores from it. The sweep script wraps them as `REUSE_DB=1`
  (add `HAVE_DB=1` if `BLOCK` already holds a saved database). Runs change the
  database, so each policy starts from slightly drifted data. A crashed run leaves
  no `BLOCK.meta`, so the next run rebuilds.
- **`WARMUP=1`** (`WARMUP_PCT`, default 90; `WARMUP_THREADS`, default 64) fills both
  tiers before the measured run. Without it a reused database starts with empty
  pools and a 5-minute run evicts nothing, so the policies cannot be told apart.
  `WARMUP_PCT=95` makes evictions to SSD start right away.
- **`PROMOTE_BATCH` (default 64) changes who looks fast.** Each policy decides how
  many pages it offers as hot: CLOCK offers about 7, the others fill the batch.
  Compare policies only at the same `PROMOTE_BATCH`; the scan window is
  `PROMOTE_BATCH` x `PROMOTE_BATCH_SCAN_MULTIPLIER`. Both 64 and 7 were run.
- Full sweep, about 1 hour 40 minutes for ten policies at 5 minutes each:
  `REUSE_DB=1 WARMUP=1 WARMUP_PCT=95 PHYSGB=32 REMOTEGB=32 VIRTGB=256
  DATASIZE=1024 THREADS=8 RUNFOR=300 RUNS=1 BLOCK=/ssd_root/pillai37/bm
  ./policy_compare/run_policy_compare.sh`
- `merge_results.sh` combines separate sweeps into one folder;
  `make_comparison_pdf.py` puts two sweeps' charts side by side in a PDF.
  Charts `10_tx_per_ssd_read` and `11_tx_per_swap` are in each `plots_*` folder.

### Validation (`policy_compare/validate/`)

Four tools, from cheapest to slowest. All small TPC-C (12 warehouses, about 2.2 GB) except the first.
- `report.py --sweep <results folder>`: offline checks of a finished sweep (exit codes, line counts,
  pools never over capacity, counters add up). Seconds, no runs.
- `run_policy_tests.sh`: each policy is fed a fixed access sequence and its victims are compared with
  the answer worked out by hand (LRU, LRU-WSR, CFLRU, ARC, LRU-2, CLOCK exactly; all ten policies on
  basic properties). About 1 minute.
- `run_validation.sh`: the program's SSD-read counter vs `/proc/PID/io`, more cache means fewer reads,
  run-to-run noise (about 2% on identical runs), database growth (about 1 KB per transaction). About
  16 minutes.
- `run_page_check.sh` (`VERIFY=1` in `vmcache-n`, needs `RUNFOR=1`): checksums every page, reads all of
  them again in random order with every third page dirtied unchanged, and compares. Shows that
  eviction, demotion, promotion and write-back never change a page. About 13 minutes per 2-tier
  configuration, about 35 for 3-tier with LRU (page loads are slow: see Gotchas).

Not covered: exact victim order of `random`, `leanevict`, `hyperbolic` and `watt` (only basic
properties), page checks for the other policies and at 185 GB, and TPC-C's own consistency rules.

## Gotchas

- **`Marked` is CLOCK's private reference bit.** Only `ClockPolicy` sets it
  and only it requires it (`canEvictInState`). The latching code in
  `vmcache-n.cpp` still accepts `Marked` as a lockable state, so keep that.

- **The baseline label comes from an absent key.** `plot_paper.py:140` labels a
  run `vmcache` when it has no `REMOTEGB` field, `vmcache^n(N)` when it does.
  `bench_sweep_leis.sh` emits no such field. The filter at `plot_paper.py:125`
  is `k not in r or ...`, so runs missing a key pass every filter — the only
  reason the baseline survives `--nm 3 --eb 256`. Tighten that predicate and the
  baseline silently disappears from the figure.
- **`EVICT_BATCH` sets two things**: the DRAM→REMOTE demotion batch and
  `MOVE_PAGES2_MAX_BATCH_SIZE`.
- **`DATASIZE` is overloaded**: TPC-C warehouses when `RNDREAD=0`, record count
  when `RNDREAD=1` or under YCSB.
- **`BATCH` vs `EVICT_BATCH`**: `vmcache-leis` reads `BATCH`, `vmcache-n` reads
  `EVICT_BATCH`. Each ignores the other's.
- **A missing series in a plot is a crashed run, not a plotting bug.**
  `bench_sweep_n.sh:226` runs the binary with `|| true` so one bad config cannot
  abort a multi-hour sweep. Check the `.log`.
- **`move_pages2` is syscall 462** (`vmcache-n.cpp:38`), used by
  `NUMA_MIGRATE_METHOD=3`; needs a patched kernel, returns `-ENOSYS` otherwise.
  The `#define ... 451` at `vmcache-n.cpp:863` is dead — the first `#ifndef`
  wins. Both panels of the headline figure use method 3.
- **Tier lives in the page-state word**, bits [55:54]
  (`vmcache-n.cpp:182-206`). Anything touching the version counter must
  preserve them.
- **`_scratch/` is gitignored** and holds retired files plus a 14.5 GB `vm`
  backing file. Never `git add -f` anything there.
- **`.git` is ~5.5 GB** from one orphaned blob. A network clone is ~16 MB; only
  local copies suffer. `git gc --prune=now` reclaims it.
- **Only one `vmcache-n` can run at a time.** Each process reserves about 32k
  async I/O slots and `fs.aio-max-nr` is 65536, so a second one fails with
  `io_setup error: -11`. Also never rebuild `./vmcache-n` while a sweep runs.
- **Page loads are capped at about 1,000 pages per second** in the normal fault
  path (suspected cause: per-page `mbind` with `MPOL_MF_MOVE` takes a global
  kernel lock, `lru_add_drain_all`). This sets the 4 to 5 MB/s SSD read ceiling
  and the low tx/s; `WARMUP` avoids it by setting the memory policy per thread.
- **`SAVE_DB` flushes on one thread on purpose:** with 32 GB pools the process
  has about 65k memory mappings (`vm.max_map_count` is 65530), and creating a
  thread then fails with `EAGAIN`.
- **SSD writes are zero in these runs** (clean pages are dropped without a write
  and TPC-C changes few pages), so the write charts are flat.

## Known gaps

- `vmcache-n-memtrk` has **no sweeper script**, so the time-breakdown figures
  (sweeps `20260213_130458`, `20260213_184542`) have no reproducible recipe.
- `bench_sweep_n_ycsb.sh` has no committed results and its arrays are not
  `*_LIST`-overridable.
- No `requirements.txt`; plotting needs matplotlib.

## Conventions

- Being prepared for handoff: prefer changes that make the repo
  self-explanatory over changes needing verbal context.
- `bench_results/` and `bench_plots/` are tracked **on purpose**.
- `upstream` push URL is `no_push`. Push to `origin` only.
- `promoteBatch` is the *minimum* batch size we try to promote.
