if [ $# -lt 2 ]; then
  echo "Usage: $0 <src_dir> <tgt_dir>" >&2
  exit 1
fi
src="$1"
tgt="$2"
for file in "$src/src/malloc_track_tracking.c" "$tgt/src/malloc_track_tracking.c"; do
  echo "=== $file : bt_write_hex block ==="
  sed -n '60,90p' "$file"
  echo
 done
for file in "$src/src/malloc_track_runtime.c" "$tgt/src/malloc_track_runtime.c"; do
  echo "=== $file : top 150 ==="
  sed -n '1,150p' "$file"
  echo
 done