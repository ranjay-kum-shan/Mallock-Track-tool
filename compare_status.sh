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
  if [ ! -e "$tgt/$f" ]; then
    printf '%s | missing in target\n' "$f"
  elif cmp -s "$src/$f" "$tgt/$f"; then
    printf '%s | same\n' "$f"
  else
    printf '%s | different\n' "$f"
  fi
done