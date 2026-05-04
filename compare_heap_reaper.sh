if [ $# -lt 2 ]; then
  echo "Usage: $0 <src_dir> <tgt_dir>" >&2
  exit 1
fi
src="$1"
tgt="$2"
files=(
README.md
scripts/build.sh
scripts/deploy_and_run.sh
src/malloc_track_internal.h
src/malloc_track_runtime.c
src/malloc_track.c
src/malloc_track_tracking.c
.gitattributes
)
for f in "${files[@]}"; do
  echo "=== $f ==="
  if [ ! -e "$tgt/$f" ]; then
    echo 'STATUS: missing in target'
    echo
    continue
  fi
  if cmp -s "$src/$f" "$tgt/$f"; then
    echo 'STATUS: same'
  else
    echo 'STATUS: different'
    diff -u "$src/$f" "$tgt/$f" | sed -n '1,160p'
  fi
  echo
done