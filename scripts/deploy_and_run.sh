#!/bin/bash
#
# deploy_and_run.sh — One-command memory leak check for Eagle panels.
#
# This script automates the entire malloc_track workflow:
#   1. Build malloc_track.so (if not already present)
#   2. Deploy to the target panel via SCP
#   3. Activate LD_PRELOAD by editing the systemd service
#   4. Wait for snapshots to accumulate
#   5. Collect all output files from the panel
#   6. Deactivate LD_PRELOAD and restart the service
#   7. Run address resolution (if unstripped binary + toolchain available)
#
# Usage:
#   ./deploy_and_run.sh <panel_ip> [options]
#
# Examples:
#   ./deploy_and_run.sh 192.168.1.100                    # Basic: 20 min run
#   ./deploy_and_run.sh 192.168.1.100 -t 60              # Extended: 60 min run
#   ./deploy_and_run.sh 192.168.1.100 -b Eagle_Main_unstripped  # Auto-resolve
#   ./deploy_and_run.sh 192.168.1.100 --collect-only      # Skip deploy, just collect
#   ./deploy_and_run.sh 192.168.1.100 --cleanup-only      # Remove malloc_track from panel
#
# Options:
#   -t, --time MINUTES       Run duration in minutes (default: 20)
#   -b, --binary PATH        Unstripped binary for address resolution
#   -s, --service NAME       Systemd service name (default: 01eagleMain.service)
#   -o, --output DIR         Local output directory (default: ./results_<timestamp>)
#   --collect-only            Only collect files (already deployed and ran)
#   --cleanup-only            Remove malloc_track from panel and restore service
#   --no-cleanup              Leave malloc_track active after collection
#   --target ADDR             Set MALLOC_TRACK_TARGET for deep-trace mode
#   -h, --help                Show this help
#
# Prerequisites:
#   - SSH key-based auth to panel (or sshpass installed)
#   - ARM cross-compiler in PATH (for building; skip with pre-built .so)
#

set -e

# ─── Defaults ───
PANEL_IP=""
RUN_TIME=20
SERVICE="01eagleMain.service"
SERVICE_PATH="/lib/systemd/system/${SERVICE}"
BINARY=""
OUTPUT_DIR=""
COLLECT_ONLY=0
CLEANUP_ONLY=0
NO_CLEANUP=0
TARGET_ADDR=""
SSH_USER="root"
REMOTE_DIR="/tmp"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN_DIR="$PROJECT_ROOT/bin"

# ─── Colors (only if terminal supports it) ───
if [ -t 1 ]; then
    RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'
    BLUE='\033[0;34m'; BOLD='\033[1m'; NC='\033[0m'
else
    RED=''; GREEN=''; YELLOW=''; BLUE=''; BOLD=''; NC=''
fi

info()  { echo -e "${BLUE}[INFO]${NC} $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $*"; }
error() { echo -e "${RED}[ERROR]${NC} $*"; }
ok()    { echo -e "${GREEN}[OK]${NC} $*"; }
step()  { echo -e "\n${BOLD}── Step $1: $2 ──${NC}"; }

usage() {
    head -38 "$0" | tail -35
    exit 0
}

# ─── Parse Arguments ───
while [ $# -gt 0 ]; do
    case "$1" in
        -t|--time)      RUN_TIME="$2"; shift 2 ;;
        -b|--binary)    BINARY="$2"; shift 2 ;;
        -s|--service)   SERVICE="$2"; SERVICE_PATH="/lib/systemd/system/${SERVICE}"; shift 2 ;;
        -o|--output)    OUTPUT_DIR="$2"; shift 2 ;;
        --collect-only) COLLECT_ONLY=1; shift ;;
        --cleanup-only) CLEANUP_ONLY=1; shift ;;
        --no-cleanup)   NO_CLEANUP=1; shift ;;
        --target)       TARGET_ADDR="$2"; shift 2 ;;
        -h|--help)      usage ;;
        -*)             error "Unknown option: $1"; usage ;;
        *)
            if [ -z "$PANEL_IP" ]; then
                PANEL_IP="$1"
            else
                error "Unexpected argument: $1"
                usage
            fi
            shift ;;
    esac
done

if [ -z "$PANEL_IP" ]; then
    error "Panel IP address is required."
    echo "Usage: $0 <panel_ip> [options]"
    echo "       $0 --help for full usage"
    exit 1
fi

if [ -z "$OUTPUT_DIR" ]; then
    OUTPUT_DIR="./results_$(date +%Y%m%d_%H%M%S)"
fi

# ─── Helper: run command on panel via SSH ───
panel_ssh() {
    ssh -o ConnectTimeout=5 -o StrictHostKeyChecking=no "${SSH_USER}@${PANEL_IP}" "$@"
}

panel_scp_to() {
    scp -o ConnectTimeout=5 -o StrictHostKeyChecking=no "$1" "${SSH_USER}@${PANEL_IP}:$2"
}

panel_scp_from() {
    scp -o ConnectTimeout=5 -o StrictHostKeyChecking=no "${SSH_USER}@${PANEL_IP}:$1" "$2" 2>/dev/null || true
}

# ─── Verify SSH connectivity ───
check_connectivity() {
    info "Testing SSH connection to ${PANEL_IP}..."
    if ! panel_ssh "echo ok" >/dev/null 2>&1; then
        error "Cannot SSH to ${SSH_USER}@${PANEL_IP}"
        echo "  Make sure:"
        echo "    1. Panel is reachable: ping ${PANEL_IP}"
        echo "    2. SSH key is set up: ssh-copy-id ${SSH_USER}@${PANEL_IP}"
        exit 1
    fi
    ok "SSH connection OK"
}

# ─── Cleanup-only mode ───
do_cleanup() {
    step "C" "Removing malloc_track from panel"
    info "Removing LD_PRELOAD from ${SERVICE}..."
    panel_ssh "sed -i '/LD_PRELOAD.*malloc_track/d' ${SERVICE_PATH} 2>/dev/null; \
               sed -i '/MALLOC_TRACK/d' ${SERVICE_PATH} 2>/dev/null; \
               systemctl daemon-reload; \
               systemctl restart ${SERVICE}" 2>/dev/null || true
    info "Removing malloc_track files from /tmp/..."
    panel_ssh "rm -f ${REMOTE_DIR}/malloc_track.so \
                     ${REMOTE_DIR}/malloc_track_log.txt \
                     ${REMOTE_DIR}/malloc_track_dump.txt \
                     ${REMOTE_DIR}/malloc_track_btrace.txt \
                     ${REMOTE_DIR}/malloc_track_maps.txt \
                     ${REMOTE_DIR}/malloc_track_summary.txt \
                     ${REMOTE_DIR}/malloc_track_target_bt.txt" 2>/dev/null || true
    ok "Panel cleaned up"
}

# ─── MAIN WORKFLOW ───
echo -e "${BOLD}"
echo "╔══════════════════════════════════════════════════════════╗"
echo "║     malloc_track — Eagle Memory Leak Detector v11       ║"
echo "╚══════════════════════════════════════════════════════════╝"
echo -e "${NC}"
echo "  Panel:    ${PANEL_IP}"
echo "  Duration: ${RUN_TIME} minutes"
echo "  Output:   ${OUTPUT_DIR}"
[ -n "$BINARY" ] && echo "  Binary:   ${BINARY}"
[ -n "$TARGET_ADDR" ] && echo "  Target:   ${TARGET_ADDR} (deep-trace mode)"
echo ""

check_connectivity

if [ "$CLEANUP_ONLY" = "1" ]; then
    do_cleanup
    ok "Done."
    exit 0
fi

# ─── Step 1: Build (if needed) ───
if [ "$COLLECT_ONLY" = "0" ]; then
    step 1 "Building malloc_track.so"
    if [ ! -f "${BIN_DIR}/malloc_track.so" ]; then
        if [ -f "${SCRIPT_DIR}/build.sh" ]; then
            info "Running build.sh..."
            (cd "${SCRIPT_DIR}" && bash build.sh)
        else
            error "malloc_track.so not found and no build.sh available"
            exit 1
        fi
    else
        info "Using existing malloc_track.so ($(ls -lh "${BIN_DIR}/malloc_track.so" | awk '{print $5}'))"
    fi

    # ─── Step 2: Deploy ───
    step 2 "Deploying to panel"
    info "Copying malloc_track.so to ${PANEL_IP}:${REMOTE_DIR}/"
    panel_scp_to "${BIN_DIR}/malloc_track.so" "${REMOTE_DIR}/malloc_track.so"
    ok "Deployed"

    # ─── Step 3: Activate ───
    step 3 "Activating LD_PRELOAD"

    # First remove any previous malloc_track lines
    panel_ssh "sed -i '/LD_PRELOAD.*malloc_track/d' ${SERVICE_PATH} 2>/dev/null; \
               sed -i '/MALLOC_TRACK/d' ${SERVICE_PATH} 2>/dev/null" || true

    # Build the environment line(s)
    ENV_LINE="Environment=\"LD_PRELOAD=${REMOTE_DIR}/malloc_track.so\""
    if [ -n "$TARGET_ADDR" ]; then
        ENV_LINE="${ENV_LINE}\nEnvironment=\"MALLOC_TRACK_TARGET=${TARGET_ADDR}\""
    fi

    info "Injecting into ${SERVICE}..."
    panel_ssh "sed -i '/^\[Service\]/a ${ENV_LINE}' ${SERVICE_PATH}"
    panel_ssh "systemctl daemon-reload && systemctl restart ${SERVICE}"
    ok "Eagle_Main restarted with malloc_track active"

    # ─── Step 4: Wait ───
    step 4 "Waiting ${RUN_TIME} minutes for data collection"
    echo ""
    TOTAL_SEC=$((RUN_TIME * 60))
    ELAPSED=0
    INTERVAL=30
    while [ $ELAPSED -lt $TOTAL_SEC ]; do
        REMAINING=$(( (TOTAL_SEC - ELAPSED) / 60 ))
        REMAIN_SEC=$(( (TOTAL_SEC - ELAPSED) % 60 ))
        printf "\r  Waiting... %dm %ds remaining. " "$REMAINING" "$REMAIN_SEC"
        # Check if snapshots are being produced
        if [ $((ELAPSED % 120)) -eq 0 ] && [ $ELAPSED -gt 0 ]; then
            SNAP=$(panel_ssh "grep -c 'SNAPSHOT' ${REMOTE_DIR}/malloc_track_log.txt 2>/dev/null" 2>/dev/null || echo "0")
            printf "(snapshots: %s) " "$SNAP"
        fi
        sleep $INTERVAL
        ELAPSED=$((ELAPSED + INTERVAL))
    done
    echo ""
    ok "Collection period complete"
fi

# ─── Step 5: Collect results ───
step 5 "Collecting output files"
mkdir -p "${OUTPUT_DIR}"

FILES_TO_COLLECT=(
    "malloc_track_log.txt"
    "malloc_track_dump.txt"
    "malloc_track_btrace.txt"
    "malloc_track_maps.txt"
    "malloc_track_summary.txt"
    "malloc_track_target_bt.txt"
)

COLLECTED=0
for f in "${FILES_TO_COLLECT[@]}"; do
    if panel_scp_from "${REMOTE_DIR}/${f}" "${OUTPUT_DIR}/${f}"; then
        if [ -f "${OUTPUT_DIR}/${f}" ] && [ -s "${OUTPUT_DIR}/${f}" ]; then
            info "  ✓ ${f} ($(wc -l < "${OUTPUT_DIR}/${f}") lines)"
            COLLECTED=$((COLLECTED + 1))
        fi
    fi
done

if [ $COLLECTED -eq 0 ]; then
    warn "No output files found. Eagle_Main may not have run long enough."
    warn "Try increasing the run time with: -t 30"
else
    ok "Collected ${COLLECTED} files to ${OUTPUT_DIR}/"
fi

# ─── Step 6: Cleanup panel ───
if [ "$NO_CLEANUP" = "0" ] && [ "$COLLECT_ONLY" = "0" ]; then
    step 6 "Cleaning up panel"
    do_cleanup
fi

# ─── Step 7: Resolve addresses ───
step 7 "Address resolution"

if [ -n "$BINARY" ] && [ -f "$BINARY" ]; then
    if [ -f "${SCRIPT_DIR}/resolve_leaks.sh" ] && [ -f "${OUTPUT_DIR}/malloc_track_dump.txt" ]; then
        info "Running resolve_leaks.sh..."
        (cd "${OUTPUT_DIR}" && \
         cp "${BINARY}" . 2>/dev/null || ln -sf "$(readlink -f "$BINARY")" Eagle_Main_unstripped; \
         bash "${SCRIPT_DIR}/resolve_leaks.sh" "$(basename "$BINARY")" | tee resolve_output.txt)
        ok "Resolved addresses saved to ${OUTPUT_DIR}/resolve_output.txt"
    else
        warn "resolve_leaks.sh not found or no dump file. Skipping auto-resolve."
    fi
else
    info "No unstripped binary specified. Skipping auto-resolve."
    info "To resolve manually later:"
    echo "    cd ${OUTPUT_DIR}"
    echo "    ../resolve_leaks.sh /path/to/Eagle_Main_unstripped"
fi

# ─── Final Report ───
echo ""
echo -e "${BOLD}╔══════════════════════════════════════════════════════════╗"
echo "║                    RUN COMPLETE                          ║"
echo -e "╚══════════════════════════════════════════════════════════╝${NC}"
echo ""
echo "  Output directory: ${OUTPUT_DIR}/"
echo "  Files:"
ls -la "${OUTPUT_DIR}"/ 2>/dev/null | grep -v "^total" | grep -v "^\." | awk '{print "    " $NF " (" $5 " bytes)"}'
echo ""

# Show quick verdict from summary file if available
if [ -f "${OUTPUT_DIR}/malloc_track_summary.txt" ]; then
    echo -e "${BOLD}  Quick Verdict:${NC}"
    grep "VERDICT:" "${OUTPUT_DIR}/malloc_track_summary.txt" | head -1 | sed 's/^/    /'
    echo ""
elif [ -f "${OUTPUT_DIR}/malloc_track_dump.txt" ]; then
    echo -e "${BOLD}  Quick Status:${NC}"
    grep -E "LEAK|suspect|HEALTHY" "${OUTPUT_DIR}/malloc_track_dump.txt" | head -5 | sed 's/^/    /'
    echo ""
fi

echo "  Next steps:"
echo "    1. Review: cat ${OUTPUT_DIR}/malloc_track_summary.txt"
echo "    2. Details: cat ${OUTPUT_DIR}/malloc_track_dump.txt"
echo "    3. Resolve: cd ${OUTPUT_DIR} && ${SCRIPT_DIR}/resolve_leaks.sh ${PROJECT_ROOT}/eagle_binaries/Eagle_Main_unstripped"
echo ""
