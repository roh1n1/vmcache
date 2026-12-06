#!/bin/bash
# Page-content check: do pages come back unchanged after being evicted, demoted and promoted?
# Builds a small TPC-C database once, then for each configuration restores a clean copy and runs vmcache-n
# with VERIFY=1 (see the VERIFY comment in vmcache-n.cpp): checksum every page, read them all again in
# random order (every third page dirtied without change, so it is written back and re-read), compare.
#
# Usage (from anywhere):   ./policy_compare/validate/run_page_check.sh
# Time: about 13 minutes per 2-tier configuration, about 35 minutes for a 3-tier one with LRU (12 warehouses).
# Needs ./vmcache-n (run `make`) and no other vmcache-n running. Exit code 1 if any page changed.
#
# Settings (environment):
#   CONFIGS   "policy:PHYSGB:REMOTEGB ..."  [clock:1:0 lru:1:1 watt:1:0]; REMOTEGB=0 is 2-tier, >0 is 3-tier.
#             The database is about 2.2 GB, so 1+0 evicts a lot and 1+1 mostly moves pages between tiers.
#   DATASIZE  warehouses [12]; THREADS [8]; BLOCK  backing file [/tmp/page_check_bm]

set -u
cd "$(dirname "$0")/../.." || exit 1   # repo root

DATASIZE=${DATASIZE:-12}
THREADS=${THREADS:-8}
BLOCK=${BLOCK:-/tmp/page_check_bm}
CONFIGS=${CONFIGS:-"clock:1:0 lru:1:1 watt:1:0"}
OUT=policy_compare/validate/results/pagecheck_$(date +%Y%m%d_%H%M%S)

if [ ! -x ./vmcache-n ]; then echo "./vmcache-n not found: run 'make' first" >&2; exit 1; fi
if pgrep -x vmcache-n > /dev/null; then echo "another vmcache-n is running; only one can run at a time" >&2; exit 1; fi
if [ -b "$BLOCK" ]; then echo "BLOCK=$BLOCK is a block device; use a regular file" >&2; exit 1; fi
mkdir -p "$OUT"
rm -f "$BLOCK" "$BLOCK.meta" "$BLOCK.pristine" "$BLOCK.meta.pristine"
truncate -s 10G "$BLOCK" || exit 1

echo "building the $DATASIZE-warehouse database"
env BLOCK="$BLOCK" VIRTGB=8 THREADS=4 RUNFOR=5 RNDREAD=0 DATASIZE="$DATASIZE" PHYSGB=1 REMOTEGB=1 \
    NUMA_MIGRATE_METHOD=2 SAVE_DB=1 ./vmcache-n > "$OUT/build.out" 2> "$OUT/build.err"
if [ $? -ne 0 ] || [ ! -f "$BLOCK.meta" ]; then echo "database build failed, see $OUT/build.err" >&2; exit 1; fi
cp --sparse=always "$BLOCK" "$BLOCK.pristine" && cp "$BLOCK.meta" "$BLOCK.meta.pristine" || exit 1

fails=0
for c in $CONFIGS; do
   IFS=: read -r pol phys rem <<< "$c"
   name="${pol}_${phys}_${rem}"
   echo "checking $pol with $phys GB DRAM + $rem GB remote ($(date +%H:%M))"
   cp --sparse=always "$BLOCK.pristine" "$BLOCK" && cp "$BLOCK.meta.pristine" "$BLOCK.meta" || exit 1
   env BLOCK="$BLOCK" VIRTGB=8 THREADS="$THREADS" RUNFOR=1 RNDREAD=0 DATASIZE="$DATASIZE" NUMA_MIGRATE_METHOD=2 \
       LOAD_DB=1 SAVE_DB=1 VERIFY=1 PHYSGB="$phys" REMOTEGB="$rem" REPLACEMENT="$pol" \
       ./vmcache-n > "$OUT/$name.out" 2> "$OUT/$name.err"
   rc=$?
   grep -E "^VERIFY (pass [0-9]+:.*changed|:)|^VERIFY: " "$OUT/$name.err" | sed 's/^/   /'
   if [ "$rc" -eq 0 ] && grep -q "VERIFY: OK" "$OUT/$name.err"; then
      echo "   PASS $name"
   else
      echo "   FAIL $name (exit code $rc, see $OUT/$name.err)"
      fails=$((fails + 1))
   fi
done

rm -f "$BLOCK" "$BLOCK.meta" "$BLOCK.pristine" "$BLOCK.meta.pristine"
echo
[ "$fails" -eq 0 ] && echo "all configurations passed: no page changed" || echo "$fails configuration(s) FAILED"
echo "logs in $OUT"
exit $((fails > 0))
