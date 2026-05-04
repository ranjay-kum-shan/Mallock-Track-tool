#!/bin/bash
#
# generate_report.sh -- Generate an interactive HTML leak analysis report.
#
# Optional environment:
#   HEAP_REAPER_TOOLCHAIN_BIN=/path/to/toolchain/bin

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
DEFAULT_OUTPUT="$PROJECT_ROOT/docs/leak_report.html"
OPEN_BROWSER=0
ARGS=()

if [ -n "${HEAP_REAPER_TOOLCHAIN_BIN:-}" ] && [ -d "${HEAP_REAPER_TOOLCHAIN_BIN}" ]; then
    export PATH="${HEAP_REAPER_TOOLCHAIN_BIN}:$PATH"
fi

for arg in "$@"; do
    if [ "$arg" = "--open" ]; then
        OPEN_BROWSER=1
    else
        ARGS+=("$arg")
    fi
done

echo
echo "============================================================"
echo "       heap-reaper -- HTML Report Generator"
echo "============================================================"
echo

python3 "$SCRIPT_DIR/generate_report.py" \
    --logs "$PROJECT_ROOT/logs" \
    --output "$DEFAULT_OUTPUT" \
    "${ARGS[@]}"

if [ "$OPEN_BROWSER" = "1" ]; then
    REPORT="$DEFAULT_OUTPUT"
    if command -v xdg-open >/dev/null 2>&1; then
        xdg-open "$REPORT" 2>/dev/null &
    elif command -v open >/dev/null 2>&1; then
        open "$REPORT"
    elif command -v explorer.exe >/dev/null 2>&1; then
        WINPATH=$(wslpath -w "$REPORT" 2>/dev/null || echo "$REPORT")
        explorer.exe "$WINPATH" &
    else
        echo "  (Cannot auto-open browser. Open the file manually.)"
    fi
fi
