#!/bin/bash
#
# resolve_leaks.sh -- Resolve heap-reaper addresses to source lines.
#
# Usage:
#   ./scripts/resolve_leaks.sh --binary ./myapp.debug
#   ./scripts/resolve_leaks.sh --binary ./myapp.debug --base 0x0048d000
#   ./scripts/resolve_leaks.sh --binary ./myapp.debug --module myapp

set -euo pipefail

BINARY=""
BASE_OVERRIDE=""
MODULE_HINT=""
ADDR2LINE=""
TOOLCHAIN_PATH_HINT=""
PROMPT_FOR_SELECTION=1
MODULE_WAS_EXPLICIT=0

if [ -n "${HEAP_REAPER_NO_PROMPT:-}" ]; then
    PROMPT_FOR_SELECTION=0
fi

usage() {
    cat <<'EOF'
Usage: ./scripts/resolve_leaks.sh [options]

Options:
  -b, --binary PATH   Unstripped binary for the main executable.
      --base HEX      Optional PIE base override.
  -m, --module NAME   Module name to match in malloc_track_maps.txt.
    --toolchain-path P  Toolchain bin directory or addr2line path.
      --addr2line CMD Override addr2line command.
    --no-prompt     Skip interactive resolver confirmation.
  -h, --help          Show this help.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -b|--binary)
            BINARY="$2"
            shift 2
            ;;
        --base)
            BASE_OVERRIDE="$2"
            shift 2
            ;;
        -m|--module)
            MODULE_HINT="$2"
            MODULE_WAS_EXPLICIT=1
            shift 2
            ;;
        --toolchain-path)
            TOOLCHAIN_PATH_HINT="$2"
            shift 2
            ;;
        --addr2line)
            ADDR2LINE="$2"
            shift 2
            ;;
        --no-prompt)
            PROMPT_FOR_SELECTION=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: Unknown option: $1" >&2
            usage
            exit 1
            ;;
    esac
done

auto_detect_binary() {
    local candidate
    for candidate in ./*_unstripped ./*.debug ./*.elf ./*.out; do
        if [ -f "$candidate" ]; then
            echo "$candidate"
            return 0
        fi
    done
    return 1
}

apply_toolchain_hint() {
    local hint="$1"

    if [ -z "$hint" ]; then
        return 1
    fi

    if [ -d "$hint" ]; then
        PATH="$hint:$PATH"
        export PATH
        ADDR2LINE=""
        return 0
    fi

    if [ -x "$hint" ]; then
        PATH="$(dirname "$hint"):$PATH"
        export PATH
        ADDR2LINE="$hint"
        return 0
    fi

    if command -v "$hint" >/dev/null 2>&1; then
        ADDR2LINE="$hint"
        return 0
    fi

    echo "ERROR: Toolchain path not found: $hint" >&2
    return 1
}

toolchain_prompt_enabled() {
    [ "$PROMPT_FOR_SELECTION" = "1" ] && [ -t 0 ] && [ -t 1 ]
}

prompt_for_binary_hint() {
    local hint

    printf "Enter alternate unstripped binary path: "
    IFS= read -r hint
    if [ -z "$hint" ]; then
        echo "ERROR: No binary override provided." >&2
        return 1
    fi
    if [ ! -f "$hint" ]; then
        echo "ERROR: Binary not found: $hint" >&2
        return 1
    fi

    BINARY="$hint"
    if [ "$MODULE_WAS_EXPLICIT" = "0" ]; then
        MODULE_HINT="$(basename "$BINARY")"
    fi
}

prompt_for_toolchain_hint() {
    local hint

    printf "Enter alternate toolchain bin directory or addr2line path: "
    IFS= read -r hint
    if [ -z "$hint" ]; then
        echo "ERROR: No toolchain override provided." >&2
        return 1
    fi

    TOOLCHAIN_PATH_HINT="$hint"
    apply_toolchain_hint "$TOOLCHAIN_PATH_HINT"
}

find_addr2line() {
    local candidate
    if [ -n "$ADDR2LINE" ]; then
        if [ -x "$ADDR2LINE" ] || command -v "$ADDR2LINE" >/dev/null 2>&1; then
            echo "$ADDR2LINE"
            return 0
        fi
        return 1
    fi
    for candidate in \
        aarch64-linux-gnu-addr2line \
        arm-linux-gnueabihf-addr2line \
        arm-linux-gnueabi-addr2line \
        arm-fslc-linux-gnueabi-addr2line \
        arm-poky-linux-gnueabi-addr2line \
        addr2line; do
        if command -v "$candidate" >/dev/null 2>&1; then
            echo "$candidate"
            return 0
        fi
    done
    return 1
}

resolve_inputs() {
    local answer
    local hint
    local resolved_cmd

    if [ -n "$TOOLCHAIN_PATH_HINT" ]; then
        apply_toolchain_hint "$TOOLCHAIN_PATH_HINT"
    fi

    if [ -z "$BINARY" ]; then
        BINARY="$(auto_detect_binary || true)"
    fi

    while :; do
        if [ -z "$ADDR2LINE" ]; then
            ADDR2LINE="$(find_addr2line || true)"
        elif ! resolved_cmd="$(find_addr2line || true)"; then
            ADDR2LINE=""
        else
            ADDR2LINE="$resolved_cmd"
        fi

        if [ -z "$MODULE_HINT" ] && [ -n "$BINARY" ] && [ -f "$BINARY" ]; then
            MODULE_HINT="$(basename "$BINARY")"
        fi

        if [ -z "$BINARY" ] || [ ! -f "$BINARY" ]; then
            if toolchain_prompt_enabled; then
                echo "No valid binary found for resolution."
                prompt_for_binary_hint || continue
                continue
            fi
            echo "ERROR: No binary found. Pass --binary /path/to/unstripped-binary." >&2
            exit 1
        fi

        if [ -z "$ADDR2LINE" ]; then
            if toolchain_prompt_enabled; then
                echo "No addr2line found in PATH."
                prompt_for_toolchain_hint || continue
                continue
            fi
            echo "ERROR: No addr2line found in PATH." >&2
            exit 1
        fi

        if ! toolchain_prompt_enabled; then
            return 0
        fi

        echo
        echo "Detected resolver settings:"
        echo "  Binary:    $BINARY"
        echo "  Addr2line: $(command -v "$ADDR2LINE" 2>/dev/null || printf '%s' "$ADDR2LINE")"
        echo "  Module:    ${MODULE_HINT:-<auto>}"
        printf "Use these resolver settings? [Y/n]: "
        IFS= read -r answer
        case "$answer" in
            ""|Y|y)
                return 0
                ;;
            N|n)
                printf "Alternate binary path [Enter to keep current]: "
                IFS= read -r hint
                if [ -n "$hint" ]; then
                    if [ -f "$hint" ]; then
                        BINARY="$hint"
                        if [ "$MODULE_WAS_EXPLICIT" = "0" ]; then
                            MODULE_HINT="$(basename "$BINARY")"
                        fi
                    else
                        echo "WARNING: Binary not found: $hint" >&2
                    fi
                fi

                printf "Alternate toolchain bin directory or addr2line path [Enter to keep current]: "
                IFS= read -r hint
                if [ -n "$hint" ]; then
                    if apply_toolchain_hint "$hint"; then
                        ADDR2LINE="$(find_addr2line || true)"
                    else
                        ADDR2LINE=""
                    fi
                fi
                ;;
            *)
                echo "Please answer Y or N." >&2
                ;;
        esac
    done
}

resolve_inputs

if [ -z "$MODULE_HINT" ]; then
    MODULE_HINT="$(basename "$BINARY")"
fi

echo "Using:  $ADDR2LINE"
echo "Binary: $BINARY"
echo "Module: $MODULE_HINT"

IS_PIE=0
PIE_BASE=0
READELF=""
for candidate in readelf llvm-readelf arm-linux-gnueabihf-readelf arm-linux-gnueabi-readelf aarch64-linux-gnu-readelf arm-fslc-linux-gnueabi-readelf; do
    if command -v "$candidate" >/dev/null 2>&1; then
        READELF="$candidate"
        break
    fi
done

if [ -n "$READELF" ]; then
    ELFTYPE="$($READELF -h "$BINARY" 2>/dev/null | awk '/Type:/ { print $2; exit }')"
    if [ "$ELFTYPE" = "DYN" ]; then
        IS_PIE=1
        echo "Detected: PIE binary (Type: DYN)"
    else
        echo "Detected: non-PIE binary (Type: ${ELFTYPE:-unknown})"
    fi
fi

if [ -n "$BASE_OVERRIDE" ]; then
    PIE_BASE="$BASE_OVERRIDE"
    IS_PIE=1
    echo "Using override base: $PIE_BASE"
elif [ -f "malloc_track_maps.txt" ]; then
    MAP_BASE="$(awk -v module="$MODULE_HINT" '
        $2 ~ /x/ {
            path=$NF
            sub(/^.*\//, "", path)
            if (path == module) {
                split($1, range, "-")
                print "0x" range[1]
                exit
            }
        }
    ' malloc_track_maps.txt)"
    if [ -n "$MAP_BASE" ]; then
        PIE_BASE="$MAP_BASE"
        [ "$IS_PIE" = "1" ] && echo "PIE base from maps: $PIE_BASE"
    fi
fi

resolve_addr() {
    local addr="$1"
    local file_addr="$addr"
    local addr_dec
    local base_dec
    local result
    local func
    local loc

    if [ "$IS_PIE" = "1" ] && [ "$PIE_BASE" != "0" ] && [ "$PIE_BASE" != "0x0" ]; then
        addr_dec=$(printf "%d" "$addr" 2>/dev/null || true)
        base_dec=$(printf "%d" "$PIE_BASE" 2>/dev/null || true)
        if [ -n "$addr_dec" ] && [ -n "$base_dec" ] && [ "$addr_dec" -ge "$base_dec" ]; then
            file_addr=$(printf "0x%x" $((addr_dec - base_dec)))
        fi
    fi

    result=$($ADDR2LINE -e "$BINARY" -f -C "$file_addr" 2>/dev/null | head -2)
    func=$(echo "$result" | head -1)
    loc=$(echo "$result" | tail -1)
    echo "$func @ $loc"
}

get_module() {
    local addr="$1"
    local addr_dec
    local range
    local start_hex
    local end_hex
    local start_dec
    local end_dec
    local name

    addr_dec=$(printf "%d" "$addr" 2>/dev/null || true)
    if [ -z "$addr_dec" ] || [ ! -f "malloc_track_maps.txt" ]; then
        echo "unknown"
        return
    fi

    while read -r range _ _ _ _ name; do
        [ -z "$range" ] && continue
        start_hex="0x${range%%-*}"
        end_hex="0x${range##*-}"
        start_dec=$(printf "%d" "$start_hex" 2>/dev/null || true)
        end_dec=$(printf "%d" "$end_hex" 2>/dev/null || true)
        if [ -n "$start_dec" ] && [ -n "$end_dec" ] && [ "$addr_dec" -ge "$start_dec" ] && [ "$addr_dec" -lt "$end_dec" ]; then
            basename "$name"
            return
        fi
    done < malloc_track_maps.txt

    echo "unknown"
}

main_module_matches() {
    local module_name="$1"
    [ "$module_name" = "$MODULE_HINT" ] || [ "$module_name" = "unknown" ] || [ "$module_name" = "???" ]
}

echo
echo "================================================================"
echo "  RESOLVING TOP LEAKERS FROM malloc_track_dump.txt"
echo "================================================================"

if [ -f "malloc_track_dump.txt" ]; then
    awk '/^[[:space:]]*[0-9]+[[:space:]]+0x[0-9a-f]+/ { print $2 }' malloc_track_dump.txt | sort -u | while read -r addr; do
        module=$(get_module "$addr")
        if main_module_matches "$module"; then
            resolved=$(resolve_addr "$addr")
            printf "  %s -> %s\n" "$addr" "$resolved"
        else
            printf "  %s -> [%s] (external module)\n" "$addr" "$module"
        fi
    done
else
    echo "  malloc_track_dump.txt not found"
fi

echo
echo "================================================================"
echo "  RESOLVING BACKTRACE FRAMES FROM malloc_track_btrace.txt"
echo "================================================================"

if [ -f "malloc_track_btrace.txt" ]; then
    echo
    echo "--- Most sampled callers ---"
    awk '/caller=0x[0-9a-f]+/ {
        match($0, /caller=0x[0-9a-f]+/)
        caller=substr($0, RSTART + 7, RLENGTH - 7)
        print caller
    }' malloc_track_btrace.txt | sort | uniq -c | sort -rn | head -10 | while read -r count caller; do
        module=$(get_module "$caller")
        if main_module_matches "$module"; then
            resolved=$(resolve_addr "$caller")
            printf "  %4d samples: %s -> %s\n" "$count" "$caller" "$resolved"
        else
            printf "  %4d samples: %s -> [%s]\n" "$count" "$caller" "$module"
        fi
    done

    echo
    echo "--- Full backtrace for top leaker (first occurrence) ---"
    if [ -f "malloc_track_dump.txt" ]; then
        TOP_LEAKER="$(awk '/^[[:space:]]*[0-9]+[[:space:]]+0x[0-9a-f]+/ { print $2; exit }' malloc_track_dump.txt)"
        if [ -n "$TOP_LEAKER" ]; then
            echo "  Top leaker: $TOP_LEAKER"
            awk -v caller="$TOP_LEAKER" '
                $0 ~ "caller=" caller { show=1; lines=0 }
                show && lines < 20 { print; lines++ }
                show && lines >= 20 { exit }
            ' malloc_track_btrace.txt | awk '/^[[:space:]]*\[[0-9]+\][[:space:]]+0x[0-9a-f]+/ { print $2 }' | while read -r frame_addr; do
                module=$(get_module "$frame_addr")
                if main_module_matches "$module"; then
                    resolved=$(resolve_addr "$frame_addr")
                    printf "    %s -> %s\n" "$frame_addr" "$resolved"
                else
                    printf "    %s -> [%s]\n" "$frame_addr" "$module"
                fi
            done
        fi
    fi
else
    echo "  malloc_track_btrace.txt not found"
fi

echo
echo "================================================================"
echo "  RESOLVING TARGETED BACKTRACES (if available)"
echo "================================================================"

if [ -f "malloc_track_target_bt.txt" ]; then
    echo "  Found targeted backtrace file."
    echo
    echo "--- Unique call chains (by frame[4]) ---"
    awk '/^[[:space:]]*\[4\][[:space:]]+0x[0-9a-f]+/ { print $2 }' malloc_track_target_bt.txt | sort | uniq -c | sort -rn | head -10 | while read -r count frame_addr; do
        resolved=$(resolve_addr "$frame_addr")
        printf "  %4d occurrences: %s -> %s\n" "$count" "$frame_addr" "$resolved"
    done
    echo
    echo "--- First targeted backtrace (full resolution) ---"
    awk 'BEGIN { count=0 } /^[[:space:]]*\[[0-9]+\][[:space:]]+0x[0-9a-f]+/ { print $2; count++; if (count >= 12) exit }' malloc_track_target_bt.txt | while read -r frame_addr; do
        module=$(get_module "$frame_addr")
        if main_module_matches "$module"; then
            resolved=$(resolve_addr "$frame_addr")
            printf "    %s -> %s\n" "$frame_addr" "$resolved"
        else
            printf "    %s -> [%s]\n" "$frame_addr" "$module"
        fi
    done
else
    echo "  No targeted backtrace file found."
    echo "  To generate: MALLOC_TRACK_TARGET=0x<suspect_addr> LD_PRELOAD=/tmp/malloc_track.so <app>"
fi

echo
echo "Done."
