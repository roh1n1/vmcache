#!/bin/bash
# Phase 2: the final runs. Each policy runs ONCE at its own best promotion batch (from tune_batch.sh),
# starting with EMPTY memory and measured for the WHOLE run, like the WATT paper (no warm-up step).
# Memory fills at about 1000 pages per second, so a 12 GB + 12 GB cache takes about 2 to 3 hours to fill:
# the default run time is 3 hours per policy, about 30 hours for ten. Run it in tmux:
#   tmux new -s final          (later: tmux attach -t final)
#   ./policy_compare/run_final.sh policy_compare/tuning/<timestamp>/best_batch.csv
# Output: policy_compare/final/<timestamp>/ (one log per policy, final_folders.csv). Merge the per-policy
# result folders for plotting with policy_compare/merge_results.sh (the last line printed shows the command).
#
# Usage: run_final.sh <best_batch.csv>
# Settings (environment):
#   RUNFOR  seconds per policy [10800]    PHYSGB [12]   REMOTEGB [12]   DATASIZE [1024]
#   BLOCK   backing file [/ssd_root/pillai37/bm]   KEEP_DB 1 = keep the database at the end [0]
#   POLICIES  only these policies from the csv [all in the csv]

set -u
cd "$(dirname "$0")/.." || exit 1   # repo root

if [ $# -lt 1 ] || [ ! -f "$1" ]; then sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 1; fi
BEST=$1
RUNFOR=${RUNFOR:-10800}
PHYSGB=${PHYSGB:-12}
REMOTEGB=${REMOTEGB:-12}
DATASIZE=${DATASIZE:-1024}
BLOCK=${BLOCK:-/ssd_root/pillai37/bm}
KEEP_DB=${KEEP_DB:-0}
OUT=policy_compare/final/$(date +%Y%m%d_%H%M%S)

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
   if [ "$KEEP_DB" != "1" ]; then rm -f "$BLOCK" "$BLOCK.meta"; echo "database deleted"; else echo "database kept at $BLOCK"; fi
}
trap cleanup EXIT
{ echo "date: $(date -Is)"; echo "commit: $(git rev-parse --short HEAD)"; echo "best batches: $BEST"; cat "$BEST";
  echo "RUNFOR=$RUNFOR PHYSGB=$PHYSGB REMOTEGB=$REMOTEGB DATASIZE=$DATASIZE BLOCK=$BLOCK WARMUP=0"; } > "$OUT/config.txt"

if [ ! -f "$BLOCK.meta" ]; then
   echo "building the database (about 1.5 hours): built separately so that every measured run starts with empty memory"
   env REUSE_DB=1 HAVE_DB=0 POLICIES=clock RUNS=1 RUNFOR=1 RUN_TIMEOUT=14400 PHYSGB="$PHYSGB" REMOTEGB="$REMOTEGB" \
       VIRTGB=256 DATASIZE="$DATASIZE" THREADS=8 BLOCK="$BLOCK" ./policy_compare/run_policy_compare.sh > "$OUT/build.log" 2>&1
   if [ ! -f "$BLOCK.meta" ]; then echo "database build failed, see $OUT/build.log" >&2; exit 1; fi
fi

while IFS=, read -r pol batch rest; do
   if [ -n "${POLICIES:-}" ] && ! echo " $POLICIES " | grep -q " $pol "; then continue; fi
   if [ "$(avail_gb)" -lt 2 ]; then echo "less than 2 GB free in $dir: stopping" >&2; exit 1; fi
   if [ ! -f "$BLOCK.meta" ]; then echo "no saved database (the last run crashed?): rebuild with tune_batch.sh's build step" >&2; exit 1; fi
   cp -f "$BLOCK.meta" "$BLOCK.meta.keep"   # backup: a crashed run deletes bm.meta; see the failure message below
   echo "$(date +%m-%d\ %H:%M) $pol at batch $batch for $RUNFOR s"
   env REUSE_DB=1 HAVE_DB=1 WARMUP=0 PROMOTE_BATCH="$batch" POLICIES="$pol" RUNS=1 RUNFOR="$RUNFOR" \
       RUN_TIMEOUT=$((RUNFOR + 3600)) PHYSGB="$PHYSGB" REMOTEGB="$REMOTEGB" VIRTGB=256 DATASIZE="$DATASIZE" THREADS=8 BLOCK="$BLOCK" \
       ./policy_compare/run_policy_compare.sh > "$OUT/${pol}.log" 2>&1
   folder=$(awk '/^Writing to/{print $3; exit}' "$OUT/${pol}.log")
   echo "$pol,$batch,$folder" >> "$OUT/final_folders.csv"
   if [ ! -f "$BLOCK.meta" ]; then   # a finished run saves bm.meta; a crashed one does not
      log="$folder/logs/${pol}_run1.log"
      last=$(grep '^[0-9]' "$log" 2>/dev/null | tail -n 1)
      echo "FAILED: $pol crashed (no saved database). Last log line: ts=$(echo "$last" | cut -d, -f1) evictions=$(echo "$last" | cut -d, -f14) ssd_write_mb=$(echo "$last" | cut -d, -f4)" >&2
      echo "If evictions=0 and ssd_write_mb=0 the database file was never written: restore it with" >&2
      echo "  cp $BLOCK.meta.keep $BLOCK.meta     (otherwise rebuild: delete $BLOCK and $BLOCK.meta)" >&2
      exit 1
   fi
done < <(tail -n +2 "$BEST")   # not a pipe: the exit 1 on a crash must end the script, not a subshell

echo "done. merge the per-policy folders for plotting, e.g.:"
echo "  ./policy_compare/merge_results.sh final_$(basename "$OUT") \$(cut -d, -f3 $OUT/final_folders.csv | xargs -n1 basename | tr '\\n' ' ')"
