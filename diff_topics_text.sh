if [ $# -lt 2 ]; then
  echo "Usage: $0 <src_dir> <tgt_dir>" >&2
  exit 1
fi
src="$1"
tgt="$2"
for f in README.md scripts/build.sh scripts/deploy_and_run.sh .gitattributes; do
  echo "=== $f ==="
  diff -u "$src/$f" "$tgt/$f" | grep -nE 'MALLOC_TRACK_OUTPUT_DIR|ptr-map-bits|max-callers|remote-dir|eol=lf|autocrlf|text eol|^@@|^[-+][^-+]' | sed -n '1,200p'
  echo
done