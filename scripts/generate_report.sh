#!/bin/bash
#
# generate_report.sh -- Generate interactive HTML leak analysis report.
#
# Thin wrapper around generate_report.py that:
#   1. Sets up the ARM toolchain PATH (for addr2line)
#   2. Calls the Python report generator with proper defaults
#   3. Optionally opens the result in a browser
#
# Usage:
#   ./scripts/generate_report.sh                     # defaults
#   ./scripts/generate_report.sh --no-resolve         # skip addr2line
#   ./scripts/generate_report.sh -o my_report.html    # custom output
#   ./scripts/generate_report.sh --open               # auto-open in browser
#

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# Add ARM toolchain to PATH for addr2line
export PATH=/opt/iotgw-debug/3.1/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi/:$PATH

# Check for --open flag (our addition, not passed to Python)
OPEN_BROWSER=0
ARGS=()
for arg in "$@"; do
    if [ "$arg" = "--open" ]; then
        OPEN_BROWSER=1
    else
        ARGS+=("$arg")
    fi
done

echo ""
echo "╔══════════════════════════════════════════════════════════╗"
echo "║     malloc_track — HTML Report Generator                ║"
echo "╚══════════════════════════════════════════════════════════╝"
echo ""

# Run the Python report generator
python3 "$SCRIPT_DIR/generate_report.py" \
    --logs "$PROJECT_ROOT/logs" \
    --binary "$PROJECT_ROOT/eagle_binaries/Eagle_Main_unstripped" \
    --output "$PROJECT_ROOT/docs/leak_report.html" \
    "${ARGS[@]}"

# Open in browser if requested
if [ "$OPEN_BROWSER" = "1" ]; then
    REPORT="$PROJECT_ROOT/docs/leak_report.html"
    if command -v xdg-open >/dev/null 2>&1; then
        xdg-open "$REPORT" 2>/dev/null &
    elif command -v open >/dev/null 2>&1; then
        open "$REPORT"
    elif command -v explorer.exe >/dev/null 2>&1; then
        # WSL: open in Windows browser
        WINPATH=$(wslpath -w "$REPORT" 2>/dev/null || echo "$REPORT")
        explorer.exe "$WINPATH" &
    else
        echo "  (Cannot auto-open browser. Open the file manually.)"
    fi
fi
