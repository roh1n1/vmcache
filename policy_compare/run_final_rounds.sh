#!/bin/bash
# Final runs in ROUNDS, because the database file grows while it runs (about 0.5 GB per hour, about 1.5 GB per
# 3-hour run) and the shared disk has only a few GB spare. Each round runs a few policies with run_final.sh,
# then DELETES the database and rebuilds it (about 1.5 hours), so every round starts from a clean 185 GB file.
#
#   tmux new -s rounds
#   ./policy_compare/run_final_rounds.sh policy_compare/tuning/<timestamp>/best_batch.csv
#
# Usage: run_final_rounds.sh <best_batch.csv>
# Settings (environment):
#   POLICIES    policies in the order to run [all in the csv]
#   GROUP_SIZE  policies per round [2]
#   FIRST_SIZE  policies in round 1 using the EXISTING database (no delete/rebuild before it) [0 = rebuild first]
#   RUNFOR      seconds per policy [10800]        MIN_FREE_GB [188]: needed to rebuild after deleting the old file
#   KEEP_DB     1 = keep the database after the last round [1]
#   BLOCK       backing file [/ssd_root/pillai37/bm]
# It waits for any running vmcache-n to finish before starting. The database is deleted ONLY between rounds
# (and at the end if KEEP_DB=0). Output: policy_compare/final/<timestamp>/ per round, plus rounds.log.

set -u
cd "$(dirname "$0")/.." || exit 1   # repo root
if [ $# -lt 1 ] || [ ! -f "$1" ]; then sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 1; fi
BEST=$1
BLOCK=${BLOCK:-/ssd_root/pillai37/bm}
GROUP_SIZE=${GROUP_SIZE:-2}
FIRST_SIZE=${FIRST_SIZE:-0}
KEEP_DB=${KEEP_DB:-1}
export MIN_FREE_GB=${MIN_FREE_GB:-188}
LOG=policy_compare/final/rounds_$(date +%Y%m%d_%H%M%S).log
mkdir -p policy_compare/final
say() { echo "$(date +'%m-%d %H:%M') $*" | tee -a "$LOG"; }

if [ -n "${POLICIES:-}" ]; then list=$POLICIES; else list=$(tail -n +2 "$BEST" | cut -d, -f1 | tr '\n' ' '); fi
# an order-preserving filter: run_final.sh walks the csv in csv order, so the order of POLICIES only picks the groups
set -- $list
round=0
while [ $# -gt 0 ]; do
   round=$((round + 1))
   n=$GROUP_SIZE
   if [ "$round" = 1 ] && [ "$FIRST_SIZE" -gt 0 ]; then n=$FIRST_SIZE; fi
   group=""
   for _ in $(seq "$n"); do [ $# -gt 0 ] && { group="$group $1"; shift; }; done
   group=${group# }
   while pgrep -x vmcache-n > /dev/null; do sleep 60; done   # wait for a run in progress
   if [ "$round" = 1 ] && [ "$FIRST_SIZE" -gt 0 ]; then
      say "round $round: $group (existing database)"
   else
      say "round $round: deleting the old database, then rebuilding it; policies: $group"
      rm -f "$BLOCK" "$BLOCK.meta"
   fi
   if [ $# -eq 0 ]; then keep=$KEEP_DB; else keep=1; fi
   env KEEP_DB=$keep POLICIES="$group" ./policy_compare/run_final.sh "$BEST" >> "$LOG" 2>&1
   rc=$?
   say "round $round finished (exit $rc)"
   if [ "$rc" != 0 ]; then say "round failed: stopping, database left in place"; exit 1; fi
done
say "all rounds done"
