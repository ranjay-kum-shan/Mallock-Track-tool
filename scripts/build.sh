#!/bin/bash
#
# build.sh -- Build malloc_track.so for a Linux target or host.
#
# Usage:
#   ./scripts/build.sh
#   ./scripts/build.sh --arch armv7 --sysroot /opt/sdk/sysroots/armv7
#   ./scripts/build.sh --cc aarch64-linux-gnu-gcc --output bin/malloc_track-aarch64.so
#
# Environment overrides:
#   CC, SYSROOT, CROSS_COMPILE, TOOLCHAIN_ROOT, EXTRA_CFLAGS, EXTRA_LDFLAGS,
#   HEAP_REAPER_NO_PROMPT

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC_DIR="$PROJECT_ROOT/src"
BIN_DIR="$PROJECT_ROOT/bin"

CC_CMD="${CC:-}"
SYSROOT_DIR="${SYSROOT:-}"
TARGET_ARCH="${TARGET_ARCH:-}"
OUTPUT_PATH="$BIN_DIR/malloc_track.so"
EXTRA_CFLAGS_STR="${EXTRA_CFLAGS:-}"
EXTRA_LDFLAGS_STR="${EXTRA_LDFLAGS:-}"
PTR_MAP_BITS_OVERRIDE=""
MAX_CALLERS_OVERRIDE=""
TOOLCHAIN_PATH_HINT=""
PROMPT_FOR_TOOLCHAIN=1
SYSROOT_WAS_EXPLICIT=0

if [ -n "${SYSROOT:-}" ]; then
    SYSROOT_WAS_EXPLICIT=1
fi

if [ -n "${HEAP_REAPER_NO_PROMPT:-}" ]; then
    PROMPT_FOR_TOOLCHAIN=0
fi

usage() {
    cat <<'EOF'
Usage: ./scripts/build.sh [options]

Options:
  -c, --cc CMD            Compiler command to use.
  -a, --arch ARCH         Target arch hint: armv7, aarch64, x86_64, native.
      --sysroot DIR       Optional sysroot passed to the compiler.
    --toolchain-path P  Toolchain root, bin directory, or full compiler path.
      --no-prompt         Skip interactive toolchain confirmation.
  -o, --output PATH       Output shared library path.
      --ptr-map-bits N    Override PTR_MAP_BITS at build time.
      --max-callers N     Override MAX_CALLERS at build time.
      --extra-cflags STR  Extra compiler flags.
      --extra-ldflags STR Extra linker flags.
  -h, --help              Show this help.

Examples:
    ./scripts/build.sh
    ./scripts/build.sh --toolchain-path /opt/sdk
    ./scripts/build.sh --toolchain-path /opt/sdk/sysroots/x86_64/usr/bin/arm-linux-gnueabi
  ./scripts/build.sh --arch armv7 --sysroot /opt/sdk/sysroots/armv7
  ./scripts/build.sh --ptr-map-bits 22 --max-callers 2048
  ./scripts/build.sh --cc aarch64-linux-gnu-gcc --output bin/malloc_track-aarch64.so

If a Yocto SDK toolchain is on PATH, the script will try to auto-detect a usable
target sysroot. Interactive runs will show the detected toolchain and let you
override it with a different toolchain path. The toolchain path can be a Yocto
SDK root, a bin directory, or a full compiler path. Pass --sysroot to override
the detected sysroot explicitly.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -c|--cc)
            CC_CMD="$2"
            shift 2
            ;;
        -a|--arch)
            TARGET_ARCH="$2"
            shift 2
            ;;
        --sysroot)
            SYSROOT_DIR="$2"
            SYSROOT_WAS_EXPLICIT=1
            shift 2
            ;;
        --toolchain-path)
            TOOLCHAIN_PATH_HINT="$2"
            shift 2
            ;;
        --no-prompt)
            PROMPT_FOR_TOOLCHAIN=0
            shift
            ;;
        -o|--output)
            OUTPUT_PATH="$2"
            shift 2
            ;;
        --ptr-map-bits)
            PTR_MAP_BITS_OVERRIDE="$2"
            shift 2
            ;;
        --max-callers)
            MAX_CALLERS_OVERRIDE="$2"
            shift 2
            ;;
        --extra-cflags)
            EXTRA_CFLAGS_STR="$2"
            shift 2
            ;;
        --extra-ldflags)
            EXTRA_LDFLAGS_STR="$2"
            shift 2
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

if [ -n "$PTR_MAP_BITS_OVERRIDE" ]; then
    case "$PTR_MAP_BITS_OVERRIDE" in
        ''|*[!0-9]*)
            echo "ERROR: --ptr-map-bits requires a positive integer." >&2
            exit 1
            ;;
    esac
fi

if [ -n "$MAX_CALLERS_OVERRIDE" ]; then
    case "$MAX_CALLERS_OVERRIDE" in
        ''|*[!0-9]*)
            echo "ERROR: --max-callers requires a positive integer." >&2
            exit 1
            ;;
    esac
fi

mkdir -p "$BIN_DIR"
mkdir -p "$(dirname "$OUTPUT_PATH")"

normalize_toolchain_hint() {
    local hint="$1"
    local dup_prefix

    hint="${hint#"${hint%%[![:space:]]*}"}"
    hint="${hint%"${hint##*[![:space:]]}"}"

    while [ "${#hint}" -gt 1 ] && [ "${hint%/}" != "$hint" ]; do
        hint="${hint%/}"
    done

    if [ -n "${TOOLCHAIN_ROOT:-}" ]; then
        dup_prefix="${TOOLCHAIN_ROOT%/}/${TOOLCHAIN_ROOT#/}/"
        if [[ "$hint" == "$dup_prefix"* ]]; then
            hint="${TOOLCHAIN_ROOT%/}/${hint#"$dup_prefix"}"
        fi
    fi

    printf '%s' "$hint"
}

find_compiler_in_dir() {
    local dir="$1"
    local candidate

    for candidate in \
        aarch64-linux-gnu-gcc \
        arm-linux-gnueabihf-gcc \
        arm-linux-gnueabi-gcc \
        arm-fslc-linux-gnueabi-gcc \
        arm-poky-linux-gnueabi-gcc \
        x86_64-linux-gnu-gcc \
        cc \
        gcc \
        clang; do
        if [ -x "$dir/$candidate" ]; then
            printf '%s' "$dir/$candidate"
            return 0
        fi
    done

    return 1
}

find_sdk_compiler() {
    local sdk_root="$1"
    local sysroots_dir="$sdk_root/sysroots"
    local host_machine
    local host_dir
    local tool_dir
    local compiler_path
    local base

    [ -d "$sysroots_dir" ] || return 1
    host_machine="$(uname -m)"

    for host_dir in "$sysroots_dir"/*; do
        [ -d "$host_dir/usr/bin" ] || continue
        base="$(basename "$host_dir")"
        case "$base" in
            "$host_machine"*|*sdk-linux|*fslcsdk-linux)
                ;;
            *)
                continue
                ;;
        esac

        compiler_path="$(find_compiler_in_dir "$host_dir/usr/bin" || true)"
        if [ -n "$compiler_path" ]; then
            printf '%s' "$compiler_path"
            return 0
        fi

        for tool_dir in "$host_dir"/usr/bin/*; do
            [ -d "$tool_dir" ] || continue
            compiler_path="$(find_compiler_in_dir "$tool_dir" || true)"
            if [ -n "$compiler_path" ]; then
                printf '%s' "$compiler_path"
                return 0
            fi
        done
    done

    return 1
}

print_toolchain_hint_examples() {
    local example_bin=""

    if [ -n "${TOOLCHAIN_ROOT:-}" ]; then
        example_bin="$(find_sdk_compiler "$TOOLCHAIN_ROOT" 2>/dev/null || true)"
        echo "Examples:"
        echo "  TOOLCHAIN_ROOT: ${TOOLCHAIN_ROOT}"
        if [ -n "$example_bin" ]; then
            echo "  Compiler path:  $example_bin"
            echo "  Bin directory:  $(dirname "$example_bin")"
        fi
    else
        echo "Enter one of:"
        echo "  - a Yocto SDK root like /opt/sdk"
        echo "  - a toolchain bin directory"
        echo "  - a full compiler path"
    fi
}

apply_toolchain_hint() {
    local hint="$1"
    local compiler_path=""

    hint="$(normalize_toolchain_hint "$hint")"

    if [ -z "$hint" ]; then
        return 1
    fi

    if [ -d "$hint/sysroots" ]; then
        TOOLCHAIN_ROOT="$hint"
        export TOOLCHAIN_ROOT
        compiler_path="$(find_sdk_compiler "$hint" || true)"
        if [ -n "$compiler_path" ]; then
            PATH="$(dirname "$compiler_path"):$PATH"
            export PATH
            CC_CMD="$(basename "$compiler_path")"
            return 0
        fi
    fi

    if [ -d "$hint" ]; then
        compiler_path="$(find_compiler_in_dir "$hint" || true)"
        PATH="$hint:$PATH"
        export PATH
        if [ -n "$compiler_path" ]; then
            CC_CMD="$(basename "$compiler_path")"
        else
            CC_CMD=""
        fi
        return 0
    fi

    if [ -x "$hint" ]; then
        PATH="$(dirname "$hint"):$PATH"
        export PATH
        CC_CMD="$(basename "$hint")"
        return 0
    fi

    if command -v "$hint" >/dev/null 2>&1; then
        CC_CMD="$hint"
        return 0
    fi

    echo "ERROR: Toolchain path not found: $hint" >&2
    print_toolchain_hint_examples >&2
    return 1
}

choose_compiler() {
    local candidate

    if [ -n "$CC_CMD" ]; then
        echo "$CC_CMD"
        return 0
    fi

    if [ -n "${CROSS_COMPILE:-}" ] && command -v "${CROSS_COMPILE}gcc" >/dev/null 2>&1; then
        echo "${CROSS_COMPILE}gcc"
        return 0
    fi

    for candidate in \
        aarch64-linux-gnu-gcc \
        arm-linux-gnueabihf-gcc \
        arm-linux-gnueabi-gcc \
        arm-fslc-linux-gnueabi-gcc \
        arm-poky-linux-gnueabi-gcc \
        x86_64-linux-gnu-gcc \
        cc \
        gcc \
        clang; do
        if command -v "$candidate" >/dev/null 2>&1; then
            echo "$candidate"
            return 0
        fi
    done

    return 1
}

toolchain_prompt_enabled() {
    [ "$PROMPT_FOR_TOOLCHAIN" = "1" ] && [ -t 0 ] && [ -t 1 ]
}

prompt_for_toolchain_hint() {
    local hint

    print_toolchain_hint_examples
    printf "Enter alternate toolchain root, bin directory, or full compiler path: "
    IFS= read -r hint
    if [ -z "$hint" ]; then
        echo "ERROR: No toolchain override provided." >&2
        return 1
    fi

    TOOLCHAIN_PATH_HINT="$hint"
    apply_toolchain_hint "$TOOLCHAIN_PATH_HINT"
}

infer_arch() {
    local compiler_name="$1"
    local compiler_base

    compiler_base="$(basename "$compiler_name")"

    if [ -n "$TARGET_ARCH" ]; then
        echo "$TARGET_ARCH"
        return 0
    fi

    case "$compiler_base" in
        aarch64*) echo "aarch64" ;;
        arm*-gnueabihf*|arm*-gnueabi*) echo "armv7" ;;
        x86_64*) echo "x86_64" ;;
        *)
            case "$(uname -m)" in
                aarch64|arm64) echo "aarch64" ;;
                armv7*|armv6*|arm) echo "armv7" ;;
                x86_64|amd64) echo "x86_64" ;;
                *) echo "native" ;;
            esac
            ;;
    esac
}

pick_sdk_sysroot() {
    local sysroots_dir="$1"
    local machine="$2"
    local candidate
    local base

    [ -d "$sysroots_dir" ] || return 1

    if [ -n "$machine" ] && [ -d "$sysroots_dir/$machine/usr/include" ]; then
        echo "$sysroots_dir/$machine"
        return 0
    fi

    for candidate in "$sysroots_dir"/*; do
        [ -d "$candidate/usr/include" ] || continue
        base="$(basename "$candidate")"
        case "$base" in
            x86_64*|i?86*|*sdk-linux|*fslcsdk-linux)
                continue
                ;;
        esac
        if [ -n "$machine" ] && { [ "$base" = "$machine" ] || [[ "$base" == *"$machine" ]] || [[ "$base" == *"${machine#*-}" ]]; }; then
            echo "$candidate"
            return 0
        fi
    done

    case "$TARGET_ARCH" in
        arm|armv7|armhf)
            for candidate in "$sysroots_dir"/*; do
                [ -d "$candidate/usr/include" ] || continue
                base="$(basename "$candidate")"
                case "$base" in
                    x86_64*|i?86*|*sdk-linux|*fslcsdk-linux)
                        continue
                        ;;
                    arm*|cortex*|*arm*)
                        echo "$candidate"
                        return 0
                        ;;
                esac
            done
            ;;
        aarch64|arm64)
            for candidate in "$sysroots_dir"/*; do
                [ -d "$candidate/usr/include" ] || continue
                base="$(basename "$candidate")"
                case "$base" in
                    x86_64*|i?86*|*sdk-linux|*fslcsdk-linux)
                        continue
                        ;;
                    aarch64*|arm64*)
                        echo "$candidate"
                        return 0
                        ;;
                esac
            done
            ;;
    esac

    for candidate in "$sysroots_dir"/*; do
        [ -d "$candidate/usr/include" ] || continue
        base="$(basename "$candidate")"
        case "$base" in
            x86_64*|i?86*|*sdk-linux|*fslcsdk-linux)
                continue
                ;;
        esac
        echo "$candidate"
        return 0
    done

    return 1
}

detect_sysroot() {
    local reported
    local compiler_path
    local sdk_root
    local sysroots_dir
    local machine

    reported="$($CC_CMD -print-sysroot 2>/dev/null || true)"
    if [ -n "$reported" ] && [ "$reported" != "/" ] && [ "$reported" != "/not/exist" ] && [ -d "$reported" ]; then
        echo "$reported"
        return 0
    fi

    machine="$($CC_CMD -dumpmachine 2>/dev/null || true)"

    if [ -n "${TOOLCHAIN_ROOT:-}" ] && [ -d "${TOOLCHAIN_ROOT}/sysroots" ]; then
        pick_sdk_sysroot "${TOOLCHAIN_ROOT}/sysroots" "$machine" && return 0
    fi

    compiler_path="$(command -v "$CC_CMD" 2>/dev/null || true)"
    case "$compiler_path" in
        */sysroots/*)
            sdk_root="${compiler_path%%/sysroots/*}"
            sysroots_dir="$sdk_root/sysroots"
            pick_sdk_sysroot "$sysroots_dir" "$machine" && return 0
            ;;
    esac

    return 1
}

resolve_toolchain() {
    local compiler_path
    local answer

    if [ -n "$TOOLCHAIN_PATH_HINT" ]; then
        apply_toolchain_hint "$TOOLCHAIN_PATH_HINT"
    fi

    while :; do
        if [ -z "$CC_CMD" ]; then
            CC_CMD="$(choose_compiler || true)"
        fi

        if [ -z "$CC_CMD" ]; then
            if toolchain_prompt_enabled; then
                echo "No suitable compiler found in PATH."
                prompt_for_toolchain_hint || continue
                continue
            fi
            echo "ERROR: No suitable compiler found in PATH." >&2
            echo "Set CC or CROSS_COMPILE, use --toolchain-path, or pass --cc explicitly." >&2
            exit 1
        fi

        TARGET_ARCH="$(infer_arch "$CC_CMD")"
        if [ "$SYSROOT_WAS_EXPLICIT" = "0" ]; then
            SYSROOT_DIR="$(detect_sysroot || true)"
        fi

        if ! toolchain_prompt_enabled; then
            return 0
        fi

        compiler_path="$(command -v "$CC_CMD" 2>/dev/null || printf '%s' "$CC_CMD")"
        echo
        echo "Detected toolchain:"
        echo "  Compiler: $CC_CMD"
        echo "  Path:     $compiler_path"
        if [ -n "$SYSROOT_DIR" ]; then
            echo "  Sysroot:  $SYSROOT_DIR"
        else
            echo "  Sysroot:  <not detected>"
        fi
        printf "Use this toolchain? [Y/n]: "
        IFS= read -r answer
        case "$answer" in
            ""|Y|y)
                return 0
                ;;
            N|n)
                CC_CMD=""
                if [ "$SYSROOT_WAS_EXPLICIT" = "0" ]; then
                    SYSROOT_DIR=""
                fi
                prompt_for_toolchain_hint || continue
                ;;
            *)
                echo "Please answer Y or N." >&2
                ;;
        esac
    done
}

resolve_toolchain

COMMON_CFLAGS=(
    -shared
    -fPIC
    -O2
    -fno-omit-frame-pointer
    -funwind-tables
    -Wall
    -Wextra
)

ARCH_CFLAGS=()
case "$TARGET_ARCH" in
    arm|armv7|armhf)
        ARCH_CFLAGS=(-mthumb -march=armv7-a -mfloat-abi=hard -mfpu=neon)
        ;;
    aarch64|arm64|x86_64|amd64|native)
        ;;
    *)
        echo "WARN: Unknown arch '$TARGET_ARCH'. Building without arch-specific flags." >&2
        ;;
esac

SYSROOT_FLAGS=()
if [ -n "$SYSROOT_DIR" ]; then
    if [ ! -d "$SYSROOT_DIR" ]; then
        echo "ERROR: Sysroot not found: $SYSROOT_DIR" >&2
        exit 1
    fi
    SYSROOT_FLAGS=("--sysroot=$SYSROOT_DIR")
fi

EXTRA_CFLAGS=()
EXTRA_LDFLAGS=()
if [ -n "$EXTRA_CFLAGS_STR" ]; then
    read -r -a EXTRA_CFLAGS <<< "$EXTRA_CFLAGS_STR"
fi
if [ -n "$EXTRA_LDFLAGS_STR" ]; then
    read -r -a EXTRA_LDFLAGS <<< "$EXTRA_LDFLAGS_STR"
fi

if [ -n "$PTR_MAP_BITS_OVERRIDE" ]; then
    EXTRA_CFLAGS+=("-DPTR_MAP_BITS=$PTR_MAP_BITS_OVERRIDE")
fi

if [ -n "$MAX_CALLERS_OVERRIDE" ]; then
    EXTRA_CFLAGS+=("-DMAX_CALLERS=$MAX_CALLERS_OVERRIDE")
fi

echo "Using compiler: $CC_CMD"
echo "Target arch:   $TARGET_ARCH"
if [ -n "$SYSROOT_DIR" ]; then
    echo "Sysroot:       $SYSROOT_DIR"
fi
if [ -n "$PTR_MAP_BITS_OVERRIDE" ]; then
    echo "PtrMap bits:   $PTR_MAP_BITS_OVERRIDE"
fi
if [ -n "$MAX_CALLERS_OVERRIDE" ]; then
    echo "Max callers:   $MAX_CALLERS_OVERRIDE"
fi
echo "Output:        $OUTPUT_PATH"

"$CC_CMD" \
    "${SYSROOT_FLAGS[@]}" \
    "${ARCH_CFLAGS[@]}" \
    "${COMMON_CFLAGS[@]}" \
    "${EXTRA_CFLAGS[@]}" \
    -o "$OUTPUT_PATH" \
    "$SRC_DIR/malloc_track.c" \
    "$SRC_DIR/malloc_track_runtime.c" \
    "$SRC_DIR/malloc_track_tracking.c" \
    -ldl -lpthread \
    "${EXTRA_LDFLAGS[@]}"

echo
echo "Built: $OUTPUT_PATH"
ls -la "$OUTPUT_PATH"
