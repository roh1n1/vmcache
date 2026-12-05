# Sourced (not run) by bench_sweep_*.sh and repro_fig*.sh before they use BLOCK.
#
# vmcache-n / vmcache-leis open BLOCK read-write and write pages from byte 0, so
# whatever is there is destroyed: on a system disk that means the partition
# table, /boot and the filesystems. Two rules, both fail-closed:
#   1. BLOCK must be set explicitly (there is no default device).
#   2. A block device that is mounted, or has a mounted partition / logical
#      volume, is refused. Override only if you are certain:
#      ALLOW_MOUNTED_BLOCK=1
# A regular file (e.g. BLOCK=/tmp/bm, created with `truncate -s 20G /tmp/bm`) is
# always fine and is the safe choice on a shared machine.

if [ -z "${BLOCK:-}" ]; then
   echo "BLOCK is not set. It is the file or device the buffer pool writes to and it is OVERWRITTEN." >&2
   echo "Set it explicitly, e.g.  BLOCK=/tmp/bm $0   (a regular file) or a spare, unmounted device." >&2
   exit 1
fi

if [ -b "$BLOCK" ] && [ "${ALLOW_MOUNTED_BLOCK:-0}" != "1" ]; then
   if lsblk -nro MOUNTPOINT "$BLOCK" 2>/dev/null | grep -q .; then
      echo "Refusing BLOCK=$BLOCK: it, or a partition on it, is mounted:" >&2
      lsblk -o NAME,SIZE,MOUNTPOINT "$BLOCK" >&2
      echo "The benchmark would overwrite it. Use a regular file or a spare device (ALLOW_MOUNTED_BLOCK=1 overrides)." >&2
      exit 1
   fi
fi
