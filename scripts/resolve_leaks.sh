#!/bin/bash
#
# resolve_leaks.sh — Resolve addresses from malloc_track output to source lines.
#
# Usage:
#   ./resolve_leaks.sh                              # auto-detect binary + PIE
#   ./resolve_leaks.sh Eagle_Main_unstripped         # specify binary
#   ./resolve_leaks.sh Eagle_Main_unstripped 0x0048d000  # specify PIE base
#
# Requirements:
#   - ARM cross-toolchain in PATH (addr2line)
#   - Eagle_Main_unstripped (with debug symbols)
#   - malloc_track output files in current directory:
#       malloc_track_dump.txt, malloc_track_btrace.txt, malloc_track_maps.txt
#

set -e

BINARY="${1:-Eagle_Main_unstripped}"
BASE_OVERRIDE="${2:-}"

# Try to find addr2line
ADDR2LINE=""
for candidate in \
    arm-fslc-linux-gnueabi-addr2line \
    arm-poky-linux-gnueabi-addr2line \
    arm-linux-gnueabi-addr2line \
    arm-linux-gnueabihf-addr2line \
    addr2line; do
    if command -v "$candidate" >/dev/null 2>&1; then
        ADDR2LINE="$candidate"
        break
    fi
done

if [ -z "$ADDR2LINE" ]; then
    echo "ERROR: No addr2line found in PATH."
    echo "Source your cross-compile environment first."
    exit 1
fi

if [ ! -f "$BINARY" ]; then
    echo "ERROR: Binary '$BINARY' not found."
    echo "Usage: $0 <binary> [base_addr]"
    exit 1
fi

echo "Using: $ADDR2LINE"
echo "Binary: $BINARY"

# Detect PIE
IS_PIE=0
PIE_BASE=0
if command -v readelf >/dev/null 2>&1 || command -v arm-fslc-linux-gnueabi-readelf >/dev/null 2>&1; then
    READELF=$(command -v arm-fslc-linux-gnueabi-readelf || command -v readelf)
    ELFTYPE=$($READELF -h "$BINARY" 2>/dev/null | grep "Type:" | awk '{print $2}')
    if [ "$ELFTYPE" = "DYN" ]; then
        IS_PIE=1
        echo "Detected: PIE binary (Type: DYN)"
        # Try to get base from maps file
        if [ -f "malloc_track_maps.txt" ]; then
            PIE_BASE=$(grep "Eagle_Main" malloc_track_maps.txt | head -1 | cut -d'-' -f1)
            PIE_BASE="0x$PIE_BASE"
            echo "PIE base from maps: $PIE_BASE"
        fi
    else
        echo "Detected: non-PIE binary (Type: $ELFTYPE)"
    fi
fi

if [ -n "$BASE_OVERRIDE" ]; then
    PIE_BASE="$BASE_OVERRIDE"
    IS_PIE=1
    echo "Using override base: $PIE_BASE"
fi

# Function to resolve an address
resolve_addr() {
    local addr="$1"
    local file_addr="$addr"
    
    if [ "$IS_PIE" = "1" ] && [ "$PIE_BASE" != "0" ]; then
        local addr_dec=$(printf "%d" "$addr" 2>/dev/null)
        local base_dec=$(printf "%d" "$PIE_BASE" 2>/dev/null)
        if [ -n "$addr_dec" ] && [ -n "$base_dec" ] && [ "$addr_dec" -ge "$base_dec" ]; then
            file_addr=$(printf "0x%x" $((addr_dec - base_dec)))
        fi
    fi

    local result=$($ADDR2LINE -e "$BINARY" -f -C "$file_addr" 2>/dev/null | head -2)
    local func=$(echo "$result" | head -1)
    local loc=$(echo "$result" | tail -1)
    
    if [ "$func" = "??" ] && [ "$IS_PIE" = "0" ]; then
        # Try with raw address as file offset (binary might actually be PIE)
        file_addr="$addr"
        result=$($ADDR2LINE -e "$BINARY" -f -C "$file_addr" 2>/dev/null | head -2)
        func=$(echo "$result" | head -1)
        loc=$(echo "$result" | tail -1)
    fi
    
    echo "$func @ $loc"
}

# Check which module an address belongs to
get_module() {
    local addr="$1"
    local addr_dec=$(printf "%d" "$addr" 2>/dev/null)
    if [ -f "malloc_track_maps.txt" ]; then
        while IFS= read -r line; do
            local range=$(echo "$line" | awk '{print $1}')
            local perms=$(echo "$line" | awk '{print $2}')
            local name=$(echo "$line" | awk '{print $NF}')
            local start_hex="0x$(echo "$range" | cut -d'-' -f1)"
            local end_hex="0x$(echo "$range" | cut -d'-' -f2)"
            local start_dec=$(printf "%d" "$start_hex" 2>/dev/null)
            local end_dec=$(printf "%d" "$end_hex" 2>/dev/null)
            if [ "$addr_dec" -ge "$start_dec" ] 2>/dev/null && [ "$addr_dec" -lt "$end_dec" ] 2>/dev/null; then
                echo "$name"
                return
            fi
        done < malloc_track_maps.txt
    fi
    echo "unknown"
}

echo ""
echo "================================================================"
echo "  RESOLVING TOP LEAKERS FROM malloc_track_dump.txt"
echo "================================================================"

if [ -f "malloc_track_dump.txt" ]; then
    # Extract caller addresses from the dump (last snapshot)
    grep -oP '^\s+0x[0-9a-f]+' malloc_track_dump.txt | sort -u | while read -r addr; do
        addr=$(echo "$addr" | tr -d ' ')
        module=$(get_module "$addr")
        if echo "$module" | grep -q "Eagle_Main"; then
            resolved=$(resolve_addr "$addr")
            printf "  %s -> %s\n" "$addr" "$resolved"
        else
            printf "  %s -> [%s] (external library)\n" "$addr" "$(basename "$module")"
        fi
    done
else
    echo "  malloc_track_dump.txt not found"
fi

echo ""
echo "================================================================"
echo "  RESOLVING BACKTRACE FRAMES FROM malloc_track_btrace.txt"
echo "================================================================"

if [ -f "malloc_track_btrace.txt" ]; then
    # Find BT entries for the most common callers
    echo ""
    echo "--- Most sampled callers ---"
    grep "caller=" malloc_track_btrace.txt | grep -oP 'caller=0x[0-9a-f]+' | sort | uniq -c | sort -rn | head -10 | while read -r count caller_kv; do
        caller=$(echo "$caller_kv" | sed 's/caller=//')
        module=$(get_module "$caller")
        if echo "$module" | grep -q "Eagle_Main"; then
            resolved=$(resolve_addr "$caller")
            printf "  %4d samples: %s -> %s\n" "$count" "$caller" "$resolved"
        else
            printf "  %4d samples: %s -> [%s]\n" "$count" "$caller" "$(basename "$module")"
        fi
    done

    echo ""
    echo "--- Full backtrace for top leaker (first occurrence) ---"
    # Get the top leaker from dump
    if [ -f "malloc_track_dump.txt" ]; then
        TOP_LEAKER=$(grep -oP '^\s+0x[0-9a-f]+' malloc_track_dump.txt | head -1 | tr -d ' ')
        if [ -n "$TOP_LEAKER" ]; then
            echo "  Top leaker: $TOP_LEAKER"
            # Find first BT entry for this caller
            BT_BLOCK=$(grep -A 20 "caller=$TOP_LEAKER" malloc_track_btrace.txt | head -20)
            if [ -n "$BT_BLOCK" ]; then
                echo "$BT_BLOCK" | grep -oP '\] 0x[0-9a-f]+' | sed 's/\] //' | while read -r frame_addr; do
                    module=$(get_module "$frame_addr")
                    if echo "$module" | grep -q "Eagle_Main"; then
                        resolved=$(resolve_addr "$frame_addr")
                        printf "    %s -> %s\n" "$frame_addr" "$resolved"
                    else
                        printf "    %s -> [%s]\n" "$frame_addr" "$(basename "$module")"
                    fi
                done
            else
                echo "  No backtrace sample found for this caller"
            fi
        fi
    fi
else
    echo "  malloc_track_btrace.txt not found"
fi

echo ""
echo "================================================================"
echo "  RESOLVING TARGETED BACKTRACES (if available)"
echo "================================================================"

if [ -f "malloc_track_target_bt.txt" ]; then
    echo "  Found targeted backtrace file."
    # Show unique call chains
    echo ""
    echo "--- Unique call chains (by frame[4] = likely originating function) ---"
    grep -oP '\[4\] 0x[0-9a-f]+' malloc_track_target_bt.txt | sort | uniq -c | sort -rn | head -10 | while read -r count frame_kv; do
        frame_addr=$(echo "$frame_kv" | grep -oP '0x[0-9a-f]+')
        resolved=$(resolve_addr "$frame_addr")
        printf "  %4d occurrences: %s -> %s\n" "$count" "$frame_addr" "$resolved"
    done
    echo ""
    echo "--- First targeted backtrace (full resolution) ---"
    head -20 malloc_track_target_bt.txt | grep -oP '\] 0x[0-9a-f]+' | sed 's/\] //' | head -12 | while read -r frame_addr; do
        module=$(get_module "$frame_addr")
        if echo "$module" | grep -q "Eagle_Main"; then
            resolved=$(resolve_addr "$frame_addr")
            printf "    %s -> %s\n" "$frame_addr" "$resolved"
        else
            printf "    %s -> [%s]\n" "$frame_addr" "$(basename "$module")"
        fi
    done
else
    echo "  No targeted backtrace file found."
    echo "  To generate: MALLOC_TRACK_TARGET=0x<suspect_addr> LD_PRELOAD=/tmp/malloc_track.so <app>"
fi

echo ""
echo "Done."
