#!/bin/bash
# Compare the page-replacement policies (page_replacement/) on TPC-C in a 3-tier
# setup (DRAM -> remote NUMA -> SSD) and plot the results.
#
# Drives exactly one binary, vmcache-n (build it first: `make`). Runs are
# interleaved (round 1: every policy, round 2: every policy, ...) so a slow
# stretch on the shared machine does not hit one policy only.
#
# Usage (from anywhere):
#   ./policy_compare/run_policy_compare.sh
#   POLICIES="clock watt" RUNS=1 RUNFOR=10 ./policy_compare/run_policy_compare.sh
#
# Output: policy_compare/results/<timestamp>/
#   config.txt   what was run (git commit, every setting)
#   runs.csv     policy,run,exit_code   (exit_code != 0 = crashed or timed out,
#                that policy's series is missing from the plots; read its log)
#   logs/        one vmcache-n log per run
#   summary.csv  mean/min/max per policy and stat (the table behind the plots)
#   plots/       one PNG per stat (made by plot_policy_compare.py)
#
# Settings (environment, defaults in brackets). The defaults make the data a bit
# larger than DRAM + remote memory, so the policies have to go to SSD; with a
# smaller DATASIZE everything fits in memory and the SSD graphs are all zero.
#   POLICIES     policies to run [all ten]
#   RUNS         repetitions per policy [3]
#   PHYSGB       DRAM size in GB [1]
#   REMOTEGB     remote-tier size in GB [1]
#   VIRTGB       virtual address space in GB, must exceed the data [16]
#   DATASIZE     TPC-C warehouses, ~0.18 GB each [12]
#   THREADS      worker threads [4]
#   RUNFOR       seconds per run, after loading [30]
#   RUN_TIMEOUT  seconds after which one run is killed (exit code 124 in runs.csv),
#                so a hanging policy cannot stall the sweep [RUNFOR + 900]
#   NUMA_MIGRATE_METHOD  0..3, see CLAUDE.md [2]
#   BLOCK        backing file for the "SSD" [/tmp/bm], a regular file, created
#                sparse if missing. A block device is refused unless
#                ALLOW_BLOCK_DEVICE=1: vmcache-n overwrites it.

set -u
cd "$(dirname "$0")/.." || exit 1   # repo root: the binary and results paths are relative to it

POLICIES=${POLICIES:-"clock random lru leanevict lru2 arc cflru lruwsr hyperbolic watt"}
RUNS=${RUNS:-3}
PHYSGB=${PHYSGB:-1}
REMOTEGB=${REMOTEGB:-1}
VIRTGB=${VIRTGB:-16}
DATASIZE=${DATASIZE:-12}
THREADS=${THREADS:-4}
RUNFOR=${RUNFOR:-30}
NUMA_MIGRATE_METHOD=${NUMA_MIGRATE_METHOD:-2}
BLOCK=${BLOCK:-/tmp/bm}

if [ ! -x ./vmcache-n ]; then
   echo "./vmcache-n not found: run 'make' in the repo root first" >&2
   exit 1
fi
if [ -b "$BLOCK" ] && [ "${ALLOW_BLOCK_DEVICE:-0}" != "1" ]; then
   echo "BLOCK=$BLOCK is a block device and vmcache-n would overwrite it." >&2
   echo "Use a regular file (the default /tmp/bm) or set ALLOW_BLOCK_DEVICE=1 if you are sure." >&2
   exit 1
fi
if [ ! -e "$BLOCK" ]; then
   truncate -s "$((VIRTGB + 2))G" "$BLOCK" || exit 1   # sparse: uses disk only as it is written
elif [ -f "$BLOCK" ] && [ "$(stat -c %s "$BLOCK")" -lt "$((VIRTGB * 1024 * 1024 * 1024))" ]; then
   truncate -s "$((VIRTGB + 2))G" "$BLOCK" || exit 1
fi

OUT=policy_compare/results/$(date +%Y%m%d_%H%M%S)
mkdir -p "$OUT/logs"
{
   echo "date:     $(date -Is)"
   echo "host:     $(hostname)"
   echo "commit:   $(git rev-parse --short HEAD 2>/dev/null) $(git diff --quiet 2>/dev/null || echo '(+ uncommitted changes)')"
   echo "workload: TPC-C (RNDREAD=0)"
   for v in POLICIES RUNS PHYSGB REMOTEGB VIRTGB DATASIZE THREADS RUNFOR NUMA_MIGRATE_METHOD BLOCK; do
      echo "$v=${!v}"
   done
} > "$OUT/config.txt"
: > "$OUT/runs.csv"

echo "Writing to $OUT"
command -v quota >/dev/null && quota -s 2>/dev/null | tail -1 | sed 's/^/disk quota (space, quota, limit): /'

nPolicies=$(echo $POLICIES | wc -w)
total=$((RUNS * nPolicies))
n=0
for run in $(seq 1 "$RUNS"); do
   for pol in $POLICIES; do
      n=$((n + 1))
      log="$OUT/logs/${pol}_run${run}.log"
      echo "[$n/$total] $pol (run $run of $RUNS)"
      # `|| true`-style on purpose: one crashing policy must not abort the whole
      # sweep; its exit code goes to runs.csv and its missing series shows in the plots.
      REPLACEMENT=$pol PHYSGB=$PHYSGB REMOTEGB=$REMOTEGB VIRTGB=$VIRTGB DATASIZE=$DATASIZE \
         THREADS=$THREADS RUNFOR=$RUNFOR RNDREAD=0 NUMA_MIGRATE_METHOD=$NUMA_MIGRATE_METHOD BLOCK=$BLOCK \
         timeout "${RUN_TIMEOUT:-$((RUNFOR + 900))}" ./vmcache-n > "$log" 2>&1
      rc=$?
      echo "$pol,$run,$rc" >> "$OUT/runs.csv"
      [ "$rc" -ne 0 ] && echo "   WARNING: exit code $rc, see $log"
   done
done

echo "Plotting..."
python3 policy_compare/plot_policy_compare.py "$OUT" || echo "Plotting failed (needs python3 with matplotlib). Re-run: python3 policy_compare/plot_policy_compare.py $OUT"
echo "Done: $OUT/plots and $OUT/summary.csv"
