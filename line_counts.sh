if [ $# -lt 2 ]; then
  echo "Usage: $0 <src_dir> <tgt_dir>" >&2
  exit 1
fi
src="$1"
tgt="$2"
for f in README.md scripts/build.sh scripts/deploy_and_run.sh src/malloc_track_internal.h src/malloc_track_runtime.c src/malloc_track.c src/malloc_track_tracking.c; do
  echo "=== $f line counts ==="
  wc -l "$src/$f" "$tgt/$f"
  echo
done