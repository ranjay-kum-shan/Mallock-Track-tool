if [ $# -lt 2 ]; then
  echo "Usage: $0 <src_dir> <tgt_dir>" >&2
  exit 1
fi
src="$1"
tgt="$2"
patterns='MALLOC_TRACK_OUTPUT_DIR|PTR_MAP_BITS|MAX_CALLERS|PRIx64|PRIxPTR|%016|%08|CRLF|LF|eol|autocrlf|text=auto|binary'
files=(README.md scripts/build.sh scripts/deploy_and_run.sh src/malloc_track_internal.h src/malloc_track_runtime.c src/malloc_track.c src/malloc_track_tracking.c .gitattributes)
for f in "${files[@]}"; do
  echo "=== $f : source ==="
  [ -e "$src/$f" ] && grep -nE "$patterns" "$src/$f" | sed -n '1,120p' || true
  echo "=== $f : target ==="
  [ -e "$tgt/$f" ] && grep -nE "$patterns" "$tgt/$f" | sed -n '1,120p' || true
  echo
 done