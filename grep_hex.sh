if [ $# -lt 2 ]; then
  echo "Usage: $0 <src_dir> <tgt_dir>" >&2
  exit 1
fi
src="$1"
tgt="$2"
patterns='snprintf|sprintf|printf|fprintf|WRITE_HEX|write_hex_fd|bt_write_hex|%08lx|%016lx|%08llx|%016llx|0x%lx|0x%llx|0x%08|0x%016'
for f in src/malloc_track_runtime.c src/malloc_track_tracking.c src/malloc_track.c src/malloc_track_internal.h; do
  echo "=== SOURCE $f ==="
  grep -nE "$patterns" "$src/$f" | sed -n '1,220p'
  echo "=== TARGET $f ==="
  grep -nE "$patterns" "$tgt/$f" | sed -n '1,220p'
  echo
done