#!/bin/bash
# Build and run the policy correctness tests (policy_tests.cpp). Takes about a minute, no benchmark.
# Usage (from anywhere):   ./policy_compare/validate/run_policy_tests.sh
set -u
cd "$(dirname "$0")/../.." || exit 1   # repo root
BIN=${TMPDIR:-/tmp}/policy_tests
BLK=${TMPDIR:-/tmp}/policy_tests_bm
g++ -O1 -std=c++20 -DNDEBUG -fnon-call-exceptions policy_compare/validate/policy_tests.cpp -o "$BIN" -laio -lnuma || exit 1
rm -f "$BLK"; truncate -s 64M "$BLK"
# the test includes vmcache-n.cpp, whose global buffer manager opens BLOCK at start-up: keep it tiny
BLOCK="$BLK" VIRTGB=1 PHYSGB=1 REMOTEGB=0 "$BIN"
rc=$?
rm -f "$BIN" "$BLK"
exit $rc
