#!/bin/bash
# Merge several policy_compare result folders into one and plot it.
# Use it when the policies were run in separate sweeps (e.g. clock first, the
# other nine later) and you want all of them in one set of charts.
#
# Usage (from anywhere):
#   ./policy_compare/merge_results.sh <merged_name> <folder> [<folder> ...]
# Folders are names under policy_compare/results/ (or full paths). Example:
#   ./policy_compare/merge_results.sh merged_10policies_300s 20261205_030529 20261205_235000
#
# What it does: copies every folder's logs/ into <merged_name>/logs/, joins their
# runs.csv, writes config.txt (first line says what was merged, the rest is
# the config of the last folder), then runs plot_policy_compare.py on it.
# The source folders are not changed.
#
# Limits: the same policy and run number in two folders would overwrite one
# log, so the script refuses that. Settings (PHYSGB, DATASIZE, RUNFOR, ...) are
# not compared; only merge sweeps that used the same ones.

set -u
cd "$(dirname "$0")/.." || exit 1   # repo root
RES=policy_compare/results

if [ $# -lt 2 ]; then
   sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//' >&2
   exit 1
fi

name=$1; shift
dest=$RES/$name
if [ -e "$dest" ]; then
   echo "$dest already exists; pick another name or remove it first." >&2
   exit 1
fi

srcs=()
for f in "$@"; do
   d=$f
   [ -d "$d" ] || d=$RES/$f
   if [ ! -d "$d/logs" ] || [ ! -f "$d/runs.csv" ]; then
      echo "$f: not a results folder (needs logs/ and runs.csv)." >&2
      exit 1
   fi
   srcs+=("${d%/}")
done

# Refuse overlapping policy+run names before copying anything.
dups=$(for d in "${srcs[@]}"; do ls "$d/logs"; done | sort | uniq -d)
if [ -n "$dups" ]; then
   echo "These logs exist in more than one folder, merging would overwrite them:" >&2
   echo "$dups" >&2
   exit 1
fi

mkdir -p "$dest/logs" || exit 1
for d in "${srcs[@]}"; do
   cp "$d"/logs/* "$dest/logs/"
   cat "$d/runs.csv" >> "$dest/runs.csv"
done
{
   echo "merged: ${srcs[*]##*/}"
   cat "${srcs[-1]}/config.txt"
} > "$dest/config.txt"

echo "Merged ${#srcs[@]} folders into $dest"
python3 policy_compare/plot_policy_compare.py "$dest"
