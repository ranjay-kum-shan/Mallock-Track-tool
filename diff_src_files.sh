if [ $# -lt 2 ]; then
  echo "Usage: $0 <src_dir> <tgt_dir>" >&2
  exit 1
fi
src="$1"
tgt="$2"
for f in src/malloc_track_internal.h src/malloc_track_runtime.c src/malloc_track.c src/malloc_track_tracking.c; do
  echo "=== $f ==="
  diff -u "$src/$f" "$tgt/$f" | sed -n '1,220p'
  echo
done