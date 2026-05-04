if [ $# -lt 2 ]; then
  echo "Usage: $0 <src_dir> <tgt_dir>" >&2
  exit 1
fi
src="$1"
tgt="$2"
show() {
  local label="$1"; local file="$2"
  echo "--- $label : $file ---"
  grep -nE 'write_hex_fd|0x%|%0[0-9]*lx|%0[0-9]*llx|PRIx|MALLOC_TRACK_OUTPUT_DIR|DUMP_FILE|LATEST_FILE|MAPS_FILE|SUMMARY_FILE|TARGET_BT_FILE|PTR_MAP_SIZE|PTR_MAP_BITS|MAX_CALLERS|g_output_dir|g_dump_file|g_maps_file|g_summary_file|g_bt_file|g_target_bt_file' "$file" | sed -n '1,200p'
  echo
}
show source "$src/src/malloc_track_internal.h"
show target "$tgt/src/malloc_track_internal.h"
show source "$src/src/malloc_track_runtime.c"
show target "$tgt/src/malloc_track_runtime.c"
show source "$src/src/malloc_track.c"
show target "$tgt/src/malloc_track.c"
show source "$src/src/malloc_track_tracking.c"
show target "$tgt/src/malloc_track_tracking.c"