#!/bin/bash
# Phase 1: find the best promotion batch size for each policy (powers of 2), 12 GB DRAM + 12 GB remote.
# Cheap trials: warm-up on (memory is filled to 95% first), 300 s each, about 8 minutes per trial.
# 10 policies x 5 batch sizes = 50 trials, about 7 hours, plus about 1.5 hours to build the database once.
#
# Run it in tmux so it survives a disconnect:
#   tmux new -s tune          (later: tmux attach -t tune)
#   ./policy_compare/tune_batch.sh
# Output: policy_compare/tuning/<timestamp>/ with tuning.csv, tuning_table.csv, best_batch.csv, one log per trial.
# Then run phase 2 with  ./policy_compare/run_final.sh policy_compare/tuning/<timestamp>/best_batch.csv
#
# Settings (environment):
#   BATCHES    batch sizes [1 2 4 8 16]: larger batches move too many pages. If a policy's best is 16 you can
#              try 32 for it with  BATCHES="32" POLICIES=<policy>  and re-run pick_best_batch.py
#   POLICIES   [all ten]      RUNFOR [300]      PHYSGB [12]      REMOTEGB [12]      DATASIZE [1024]
#   BLOCK      backing file [/ssd_root/pillai37/bm]   HAVE_DB=1  if BLOCK already holds a saved database
#   KEEP_DB    1 = keep the ~185 GB database at the end so phase 2 can reuse it [1]. Set 0 to delete it.
#              While it exists it uses ~185 GB of the shared disk: delete it when you are done.

set -u
cd "$(dirname "$0")/.." || exit 1   # repo root

BATCHES=${BATCHES:-"1 2 4 8 16"}
POLICIES=${POLICIES:-"clock random lru leanevict lru2 arc cflru lruwsr hyperbolic watt"}
PHYSGB=${PHYSGB:-12}
REMOTEGB=${REMOTEGB:-12}
DATASIZE=${DATASIZE:-1024}
RUNFOR=${RUNFOR:-300}
BLOCK=${BLOCK:-/ssd_root/pillai37/bm}
KEEP_DB=${KEEP_DB:-1}
OUT=policy_compare/tuning/$(date +%Y%m%d_%H%M%S)

if [ ! -x ./vmcache-n ]; then echo "./vmcache-n not found: run 'make' first" >&2; exit 1; fi
if pgrep -x vmcache-n > /dev/null; then echo "another vmcache-n is running; only one can run at a time" >&2; exit 1; fi
if [ -b "$BLOCK" ]; then echo "BLOCK=$BLOCK is a block device; use a regular file" >&2; exit 1; fi
dir=$(dirname "$BLOCK")
avail_gb() { df -BG --output=avail "$dir" | tail -1 | tr -dc '0-9'; }
MIN_FREE_GB=${MIN_FREE_GB:-195}   # the database is about 185 GB; 195 leaves a margin on the shared disk
if [ ! -f "$BLOCK.meta" ] && [ "$(avail_gb)" -lt "$MIN_FREE_GB" ]; then
   echo "only $(avail_gb) GB free in $dir; building the database needs about 185 GB (MIN_FREE_GB=$MIN_FREE_GB; lower it only if you accept a smaller margin)" >&2; exit 1
fi
mkdir -p "$OUT"
cleanup() {
   if [ "$KEEP_DB" != "1" ]; then rm -f "$BLOCK" "$BLOCK.meta"; echo "database deleted"; else echo "database kept at $BLOCK (about 185 GB): delete it when you are done"; fi
}
trap cleanup EXIT
{ echo "date: $(date -Is)"; echo "commit: $(git rev-parse --short HEAD)"; echo "BATCHES=$BATCHES"; echo "POLICIES=$POLICIES"; echo "PHYSGB=$PHYSGB REMOTEGB=$REMOTEGB RUNFOR=$RUNFOR DATASIZE=$DATASIZE BLOCK=$BLOCK"; } > "$OUT/config.txt"

# one trial: policy, batch -> prints the results folder
trial() {
   local pol=$1 b=$2 have=0
   [ -f "$BLOCK.meta" ] && have=1   # a crashed run leaves no .meta: then this trial rebuilds (and is logged as such)
   [ "$have" = "0" ] && echo "   (no saved database: this trial rebuilds it)" >&2   # stderr: stdout carries the folder name
   env REUSE_DB=1 HAVE_DB=$have WARMUP=1 WARMUP_PCT=95 PROMOTE_BATCH="$b" POLICIES="$pol" RUNS=1 RUNFOR="$RUNFOR" \
       RUN_TIMEOUT=14400 PHYSGB="$PHYSGB" REMOTEGB="$REMOTEGB" VIRTGB=256 DATASIZE="$DATASIZE" THREADS=8 BLOCK="$BLOCK" \
       ./policy_compare/run_policy_compare.sh > "$OUT/${pol}_b${b}.log" 2>&1
   awk '/^Writing to/{print $3; exit}' "$OUT/${pol}_b${b}.log"
}

if [ ! -f "$BLOCK.meta" ]; then
   echo "building the database (about 1.5 hours, measured for 1 second only)"
   env REUSE_DB=1 HAVE_DB=0 POLICIES=clock RUNS=1 RUNFOR=1 RUN_TIMEOUT=14400 PHYSGB="$PHYSGB" REMOTEGB="$REMOTEGB" \
       VIRTGB=256 DATASIZE="$DATASIZE" THREADS=8 BLOCK="$BLOCK" ./policy_compare/run_policy_compare.sh > "$OUT/build.log" 2>&1
   if [ ! -f "$BLOCK.meta" ]; then echo "database build failed, see $OUT/build.log" >&2; exit 1; fi
fi

for pol in $POLICIES; do
   for b in $BATCHES; do
      if [ "$(avail_gb)" -lt 2 ]; then echo "less than 2 GB free in $dir: stopping" >&2; exit 1; fi
      echo "$(date +%H:%M) $pol batch $b"
      folder=$(trial "$pol" "$b")
      echo "$pol,$b,$folder" >> "$OUT/tuning.csv"
   done
   python3 policy_compare/pick_best_batch.py "$OUT/tuning.csv" > "$OUT/best_so_far.txt" 2>&1   # a running summary
done
python3 policy_compare/pick_best_batch.py "$OUT/tuning.csv"
echo "next: ./policy_compare/run_final.sh $OUT/best_batch.csv"
