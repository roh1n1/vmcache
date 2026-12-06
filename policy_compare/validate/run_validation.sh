#!/bin/bash
# Small TPC-C checks of vmcache-n: does what happens match what we expect?
# Takes about 15 minutes. Needs ./vmcache-n (run `make`) and no other vmcache-n running.
#
# Usage (from anywhere):   ./policy_compare/validate/run_validation.sh
# Output: policy_compare/validate/results/<timestamp>/ (logs) and a PASS/FAIL report on screen.
# Offline checks of an existing sweep need no runs:
#   python3 policy_compare/validate/report.py --sweep policy_compare/results/<folder>
#
# What it runs (12-warehouse TPC-C, about 2.2 GB, 4 threads, RUNFOR seconds each):
#   1. io check     reads counted by the program vs reads the OS saw for that process
#   2. cache sizes  three cache sizes x three policies: more cache must mean fewer SSD reads
#                   per transaction, and about none when the whole database fits
#   3. noise        one policy 3 times: how much do identical runs differ?
#   4. every run starts from the same clean copy of one saved database (SAVE_DB/LOAD_DB); the
#      database may grow during a run (TPC-C adds rows) but only in proportion to transactions
#
# Settings (environment): RUNFOR [30]  POLICIES_SIZE ["clock lru watt"]  BLOCK [/tmp/validate_bm]

set -u
cd "$(dirname "$0")/../.." || exit 1   # repo root

RUNFOR=${RUNFOR:-30}
POLICIES_SIZE=${POLICIES_SIZE:-"clock lru watt"}
BLOCK=${BLOCK:-/tmp/validate_bm}
OUT=policy_compare/validate/results/$(date +%Y%m%d_%H%M%S)

if [ ! -x ./vmcache-n ]; then echo "./vmcache-n not found: run 'make' first" >&2; exit 1; fi
if pgrep -x vmcache-n > /dev/null; then echo "another vmcache-n is running; only one can run at a time" >&2; exit 1; fi
if [ -b "$BLOCK" ]; then echo "BLOCK=$BLOCK is a block device; use a regular file" >&2; exit 1; fi
mkdir -p "$OUT"
rm -f "$BLOCK" "$BLOCK.meta"
truncate -s 10G "$BLOCK" || exit 1
{ echo "date: $(date -Is)"; echo "commit: $(git rev-parse --short HEAD)"; echo "RUNFOR=$RUNFOR"; echo "BLOCK=$BLOCK"; } > "$OUT/config.txt"

# run_case <name> <VAR=value>...   runs vmcache-n on the saved database, records its output,
# exit code, the OS's count of bytes read by the process, and the database's size afterwards.
run_case() {
   local name=$1; shift
   # every run starts from the same clean copy: TPC-C adds about 1 KB per transaction and never
   # frees it, so without this later runs would face a bigger database than earlier ones
   cp --sparse=always "$BLOCK.pristine" "$BLOCK" && cp "$BLOCK.meta.pristine" "$BLOCK.meta" || exit 1
   env "$@" BLOCK="$BLOCK" VIRTGB=8 THREADS=4 RUNFOR="$RUNFOR" RNDREAD=0 DATASIZE=12 \
       NUMA_MIGRATE_METHOD=2 LOAD_DB=1 SAVE_DB=1 ./vmcache-n > "$OUT/$name.out" 2> "$OUT/$name.err" &
   local pid=$! last=0 v
   ( sleep 900; kill -9 "$pid" 2>/dev/null ) &
   local dog=$!
   while kill -0 "$pid" 2>/dev/null; do
      v=$(awk '/^read_bytes/{print $2}' "/proc/$pid/io" 2>/dev/null)
      [ -n "$v" ] && last=$v
      sleep 0.3
   done
   wait "$pid"; echo $? > "$OUT/$name.rc"
   kill "$dog" 2>/dev/null
   echo "$last" > "$OUT/$name.iobytes"
   cp "$BLOCK.meta" "$OUT/$name.meta" 2>/dev/null
   echo "  $name: exit $(cat "$OUT/$name.rc")"
}

echo "building the 12-warehouse database"
env BLOCK="$BLOCK" VIRTGB=8 THREADS=4 RUNFOR=5 RNDREAD=0 DATASIZE=12 NUMA_MIGRATE_METHOD=2 \
    PHYSGB=1 REMOTEGB=1 SAVE_DB=1 ./vmcache-n > "$OUT/build.out" 2> "$OUT/build.err"
echo $? > "$OUT/build.rc"
if [ "$(cat "$OUT/build.rc")" != "0" ] || [ ! -f "$BLOCK.meta" ]; then
   echo "database build failed, see $OUT/build.err" >&2; exit 1
fi
cp "$BLOCK.meta" "$OUT/pristine.meta"
cp --sparse=always "$BLOCK" "$BLOCK.pristine" && cp "$BLOCK.meta" "$BLOCK.meta.pristine" || exit 1

echo "1. io check (no warm-up, so every read in the run is a measured read)"
run_case iocheck PHYSGB=1 REMOTEGB=1 REPLACEMENT=clock

echo "2. cache sizes (small = 1+0 GB, medium = 1+1 GB, large = 2+2 GB; database is about 2.2 GB)"
for pol in $POLICIES_SIZE; do
   run_case "size_small_$pol"  PHYSGB=1 REMOTEGB=0 REPLACEMENT=$pol WARMUP=1 WARMUP_PCT=95
   run_case "size_medium_$pol" PHYSGB=1 REMOTEGB=1 REPLACEMENT=$pol WARMUP=1 WARMUP_PCT=95
   run_case "size_large_$pol"  PHYSGB=2 REMOTEGB=2 REPLACEMENT=$pol WARMUP=1 WARMUP_PCT=95
done

echo "3. noise (clock, medium cache, 3 identical runs)"
for i in 1 2 3; do
   run_case "noise_$i" PHYSGB=1 REMOTEGB=1 REPLACEMENT=clock WARMUP=1 WARMUP_PCT=95
done

echo
python3 policy_compare/validate/report.py "$OUT" | tee "$OUT/report.txt"
echo "report saved in $OUT/report.txt"
