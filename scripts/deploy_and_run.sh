#!/bin/bash
#
# deploy_and_run.sh -- Build, deploy, activate, collect, and optionally resolve
# malloc_track data on a remote Linux systemd target.
#
# Usage:
#   ./scripts/deploy_and_run.sh <host> --service myapp.service [options]
#   ./scripts/deploy_and_run.sh <host> --collect-only -o results/latest
#   ./scripts/deploy_and_run.sh <host> --service myapp.service --cleanup-only

set -euo pipefail

TARGET_HOST=""
RUN_TIME=20
SERVICE="${HEAP_REAPER_SERVICE:-}"
BINARY=""
OUTPUT_DIR=""
COLLECT_ONLY=0
CLEANUP_ONLY=0
NO_CLEANUP=0
TARGET_ADDR=""
SSH_USER="${HEAP_REAPER_SSH_USER:-root}"
REMOTE_DIR="${HEAP_REAPER_REMOTE_DIR:-/tmp}"
DROPIN_NAME="${HEAP_REAPER_DROPIN_NAME:-heap-reaper.conf}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN_DIR="$PROJECT_ROOT/bin"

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
step()  { echo -e "\n${BOLD}-- Step $1: $2 --${NC}"; }

usage() {
    cat <<'EOF'
Usage: ./scripts/deploy_and_run.sh <host> [options]

Options:
  -t, --time MINUTES       Run duration in minutes (default: 20)
  -b, --binary PATH        Unstripped binary for address resolution
  -s, --service NAME       Systemd service to restart with LD_PRELOAD
  -u, --user USER          SSH user (default: root)
    -r, --remote-dir DIR     Remote directory for tracker files and output logs (default: /tmp)
  -o, --output DIR         Local output directory (default: ./results_<timestamp>)
      --collect-only       Collect files without redeploying
      --cleanup-only       Remove heap-reaper systemd drop-in and tracker files
      --no-cleanup         Leave tracker active after collection
      --target ADDR        Set MALLOC_TRACK_TARGET for deep-trace mode
  -h, --help               Show this help

Examples:
  ./scripts/deploy_and_run.sh 192.168.1.20 --service myapp.service
  ./scripts/deploy_and_run.sh 192.168.1.20 --service myapp.service -t 60 -b binaries/myapp.debug
  ./scripts/deploy_and_run.sh 192.168.1.20 --collect-only -o results/latest
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -t|--time)      RUN_TIME="$2"; shift 2 ;;
        -b|--binary)    BINARY="$2"; shift 2 ;;
        -s|--service)   SERVICE="$2"; shift 2 ;;
        -u|--user)      SSH_USER="$2"; shift 2 ;;
        -r|--remote-dir) REMOTE_DIR="$2"; shift 2 ;;
        -o|--output)    OUTPUT_DIR="$2"; shift 2 ;;
        --collect-only) COLLECT_ONLY=1; shift ;;
        --cleanup-only) CLEANUP_ONLY=1; shift ;;
        --no-cleanup)   NO_CLEANUP=1; shift ;;
        --target)       TARGET_ADDR="$2"; shift 2 ;;
        -h|--help)      usage; exit 0 ;;
        -*)
            error "Unknown option: $1"
            usage
            exit 1
            ;;
        *)
            if [ -z "$TARGET_HOST" ]; then
                TARGET_HOST="$1"
            else
                error "Unexpected argument: $1"
                usage
                exit 1
            fi
            shift
            ;;
    esac
done

if [ -z "$TARGET_HOST" ]; then
    error "Target host is required."
    usage
    exit 1
fi

if [ -z "$OUTPUT_DIR" ]; then
    OUTPUT_DIR="./results_$(date +%Y%m%d_%H%M%S)"
fi

require_service() {
    if [ -z "$SERVICE" ]; then
        error "A systemd service name is required for this operation. Pass --service <name>."
        exit 1
    fi
}

target_ssh() {
    ssh -o ConnectTimeout=5 -o StrictHostKeyChecking=no "${SSH_USER}@${TARGET_HOST}" "$@"
}

target_scp_to() {
    scp -o ConnectTimeout=5 -o StrictHostKeyChecking=no "$1" "${SSH_USER}@${TARGET_HOST}:$2"
}

target_scp_from() {
    scp -o ConnectTimeout=5 -o StrictHostKeyChecking=no "${SSH_USER}@${TARGET_HOST}:$1" "$2" 2>/dev/null || true
}

check_connectivity() {
    info "Testing SSH connection to ${SSH_USER}@${TARGET_HOST}..."
    if ! target_ssh "echo ok" >/dev/null 2>&1; then
        error "Cannot SSH to ${SSH_USER}@${TARGET_HOST}"
        exit 1
    fi
    ok "SSH connection OK"
}

DROPIN_DIR=""
DROPIN_PATH=""
if [ -n "$SERVICE" ]; then
    DROPIN_DIR="/etc/systemd/system/${SERVICE}.d"
    DROPIN_PATH="${DROPIN_DIR}/${DROPIN_NAME}"
fi

activate_tracker() {
    local remote_cmd
    require_service
    remote_cmd="mkdir -p '${DROPIN_DIR}' && printf '%s\n' '[Service]' 'Environment=\"LD_PRELOAD=${REMOTE_DIR}/malloc_track.so\"' 'Environment=\"MALLOC_TRACK_OUTPUT_DIR=${REMOTE_DIR}\"'"
    if [ -n "$TARGET_ADDR" ]; then
        remote_cmd="${remote_cmd} 'Environment=\"MALLOC_TRACK_TARGET=${TARGET_ADDR}\"'"
    fi
    remote_cmd="${remote_cmd} > '${DROPIN_PATH}' && systemctl daemon-reload && systemctl restart '${SERVICE}'"
    target_ssh "$remote_cmd"
}

do_cleanup() {
    step "C" "Removing heap-reaper from target"
    if [ -n "$SERVICE" ]; then
        info "Removing systemd drop-in ${DROPIN_PATH}..."
        target_ssh "rm -f '${DROPIN_PATH}' && rmdir --ignore-fail-on-non-empty '${DROPIN_DIR}' 2>/dev/null || true; systemctl daemon-reload; systemctl restart '${SERVICE}'" 2>/dev/null || true
    fi
    info "Removing tracker files from ${REMOTE_DIR}/..."
    target_ssh "rm -f '${REMOTE_DIR}/malloc_track.so' '${REMOTE_DIR}/malloc_track_log.txt' '${REMOTE_DIR}/malloc_track_dump.txt' '${REMOTE_DIR}/malloc_track_btrace.txt' '${REMOTE_DIR}/malloc_track_maps.txt' '${REMOTE_DIR}/malloc_track_summary.txt' '${REMOTE_DIR}/malloc_track_target_bt.txt'" 2>/dev/null || true
    ok "Target cleaned up"
}

echo -e "${BOLD}"
echo "============================================================"
echo "       heap-reaper -- Remote Leak Collection"
echo "============================================================"
echo -e "${NC}"
echo "  Host:     ${TARGET_HOST}"
echo "  User:     ${SSH_USER}"
[ -n "$SERVICE" ] && echo "  Service:  ${SERVICE}"
echo "  Duration: ${RUN_TIME} minutes"
echo "  Remote:   ${REMOTE_DIR}"
echo "  Output:   ${OUTPUT_DIR}"
[ -n "$BINARY" ] && echo "  Binary:   ${BINARY}"
[ -n "$TARGET_ADDR" ] && echo "  Target:   ${TARGET_ADDR} (deep-trace mode)"
echo

check_connectivity

if [ "$CLEANUP_ONLY" = "1" ]; then
    do_cleanup
    ok "Done."
    exit 0
fi

if [ "$COLLECT_ONLY" = "0" ]; then
    require_service

    step 1 "Building malloc_track.so"
    if [ ! -f "${BIN_DIR}/malloc_track.so" ]; then
        if [ -f "${SCRIPT_DIR}/build.sh" ]; then
            info "Running build.sh..."
            (cd "${PROJECT_ROOT}" && bash "${SCRIPT_DIR}/build.sh")
        else
            error "malloc_track.so not found and no build.sh available"
            exit 1
        fi
    else
        info "Using existing malloc_track.so ($(ls -lh "${BIN_DIR}/malloc_track.so" | awk '{print $5}'))"
    fi

    step 2 "Deploying tracker"
    info "Ensuring remote directory exists: ${REMOTE_DIR}"
    target_ssh "mkdir -p '${REMOTE_DIR}'"
    info "Copying malloc_track.so to ${TARGET_HOST}:${REMOTE_DIR}/"
    target_scp_to "${BIN_DIR}/malloc_track.so" "${REMOTE_DIR}/malloc_track.so"
    ok "Deployed"

    step 3 "Activating LD_PRELOAD via systemd drop-in"
    activate_tracker
    ok "${SERVICE} restarted with heap-reaper active"

    step 4 "Waiting ${RUN_TIME} minutes for data collection"
    TOTAL_SEC=$((RUN_TIME * 60))
    ELAPSED=0
    INTERVAL=30
    while [ "$ELAPSED" -lt "$TOTAL_SEC" ]; do
        REMAINING=$(( (TOTAL_SEC - ELAPSED) / 60 ))
        REMAIN_SEC=$(( (TOTAL_SEC - ELAPSED) % 60 ))
        printf "\r  Waiting... %dm %ds remaining. " "$REMAINING" "$REMAIN_SEC"
        if [ $((ELAPSED % 120)) -eq 0 ] && [ "$ELAPSED" -gt 0 ]; then
            SNAP=$(target_ssh "grep -c 'SNAPSHOT' '${REMOTE_DIR}/malloc_track_log.txt' 2>/dev/null" 2>/dev/null || echo "0")
            printf "(snapshots: %s) " "$SNAP"
        fi
        sleep "$INTERVAL"
        ELAPSED=$((ELAPSED + INTERVAL))
    done
    echo
    ok "Collection period complete"
fi

step 5 "Collecting output files"
mkdir -p "${OUTPUT_DIR}"

FILES_TO_COLLECT=(
    malloc_track_log.txt
    malloc_track_dump.txt
    malloc_track_btrace.txt
    malloc_track_maps.txt
    malloc_track_summary.txt
    malloc_track_target_bt.txt
)

COLLECTED=0
for f in "${FILES_TO_COLLECT[@]}"; do
    if target_scp_from "${REMOTE_DIR}/${f}" "${OUTPUT_DIR}/${f}"; then
        if [ -f "${OUTPUT_DIR}/${f}" ] && [ -s "${OUTPUT_DIR}/${f}" ]; then
            info "  + ${f} ($(wc -l < "${OUTPUT_DIR}/${f}") lines)"
            COLLECTED=$((COLLECTED + 1))
        fi
    fi
done

if [ "$COLLECTED" -eq 0 ]; then
    warn "No output files found. The target may not have run long enough."
    warn "Try increasing the run time with: -t 30"
else
    ok "Collected ${COLLECTED} files to ${OUTPUT_DIR}/"
fi

if [ "$NO_CLEANUP" = "0" ] && [ "$COLLECT_ONLY" = "0" ]; then
    step 6 "Cleaning up target"
    do_cleanup
fi

step 7 "Address resolution"
if [ -n "$BINARY" ] && [ -f "$BINARY" ]; then
    if [ -f "${SCRIPT_DIR}/resolve_leaks.sh" ] && [ -f "${OUTPUT_DIR}/malloc_track_dump.txt" ]; then
        info "Running resolve_leaks.sh..."
        (cd "${OUTPUT_DIR}" && \
         cp "$BINARY" . 2>/dev/null || ln -sf "$(readlink -f "$BINARY")" "$(basename "$BINARY")"; \
         bash "${SCRIPT_DIR}/resolve_leaks.sh" --binary "$(basename "$BINARY")" | tee resolve_output.txt)
        ok "Resolved addresses saved to ${OUTPUT_DIR}/resolve_output.txt"
    else
        warn "resolve_leaks.sh not found or no dump file. Skipping auto-resolve."
    fi
else
    info "No unstripped binary specified. Skipping auto-resolve."
    echo "    To resolve manually later:"
    echo "      cd ${OUTPUT_DIR}"
    echo "      ${SCRIPT_DIR}/resolve_leaks.sh --binary /path/to/unstripped-binary"
fi

echo
echo -e "${BOLD}============================================================"
echo "                    RUN COMPLETE"
echo -e "============================================================${NC}"
echo
echo "  Output directory: ${OUTPUT_DIR}/"
echo "  Files:"
ls -la "${OUTPUT_DIR}"/ 2>/dev/null | grep -v "^total" | grep -v "^\." | awk '{print "    " $NF " (" $5 " bytes)"}'
echo

if [ -f "${OUTPUT_DIR}/malloc_track_summary.txt" ]; then
    echo -e "${BOLD}  Quick Verdict:${NC}"
    grep "VERDICT:" "${OUTPUT_DIR}/malloc_track_summary.txt" | head -1 | sed 's/^/    /'
    echo
elif [ -f "${OUTPUT_DIR}/malloc_track_dump.txt" ]; then
    echo -e "${BOLD}  Quick Status:${NC}"
    grep -E "LEAK|suspect|HEALTHY|ATTENTION" "${OUTPUT_DIR}/malloc_track_dump.txt" | head -5 | sed 's/^/    /'
    echo
fi

echo "  Next steps:"
echo "    1. Review: cat ${OUTPUT_DIR}/malloc_track_summary.txt"
echo "    2. Details: cat ${OUTPUT_DIR}/malloc_track_dump.txt"
echo "    3. Resolve: cd ${OUTPUT_DIR} && ${SCRIPT_DIR}/resolve_leaks.sh --binary /path/to/unstripped-binary"
echo
