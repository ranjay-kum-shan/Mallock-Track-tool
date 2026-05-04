# heap-reaper

LD_PRELOAD-based runtime memory leak tracker for Linux user-space applications, aimed at embedded and firmware teams who need something lighter-weight than a full debugger and easier to deploy on constrained targets.

It intercepts `malloc`, `free`, `calloc`, `realloc`, `operator new`, and `operator new[]` without recompiling the target process. It produces periodic snapshots, sampled backtraces, `/proc/self/maps` capture, and a final exit summary.

## Scope

This tool is a good fit when the target is:

- A dynamically linked ELF process on Linux
- Launchable with `LD_PRELOAD`, either directly or through systemd
- Running on glibc-style systems where `dlsym`, `/proc/self/maps`, and `backtrace()` are available

This tool is not a fit for:

- Bare-metal firmware or RTOS targets
- Statically linked binaries
- Kernel-space leaks
- Deep origin tracking of the kind you would get from ASan or Valgrind on a desktop-class system

## Quick Start

Build the shared library:

```bash
./scripts/build.sh
```

Run the end-to-end remote workflow on a systemd-managed target:

```bash
./scripts/deploy_and_run.sh 192.168.1.20 --service myapp.service -b binaries/myapp.debug
```

Generate an HTML report from collected logs:

```bash
./scripts/generate_report.sh --binary binaries/myapp.debug --open
```

If you already have logs and only want source resolution:

```bash
cd logs
../scripts/resolve_leaks.sh --binary ../binaries/myapp.debug
```

## Main Workflows

### 1. Direct Launch

For a process you can start yourself:

```bash
LD_PRELOAD=/path/to/malloc_track.so ./myapp
```

Or with a focused deep trace for one suspect caller:

```bash
LD_PRELOAD=/path/to/malloc_track.so \
MALLOC_TRACK_TARGET=0x00ac9503 \
./myapp
```

### 2. Remote systemd Service

For a remote Linux target where the application is managed by systemd:

```bash
./scripts/deploy_and_run.sh <host> --service <service-name> -t 30 -b /path/to/unstripped-binary
```

The wrapper now uses a systemd drop-in under `/etc/systemd/system/<service>.d/` instead of editing the vendor unit file in place.

### 3. Manual systemd Flow

If you want to do the activation manually:

```bash
scp bin/malloc_track.so root@<host>:/tmp/

ssh root@<host> "mkdir -p /etc/systemd/system/myapp.service.d && \
printf '%s\n' '[Service]' 'Environment=\"LD_PRELOAD=/tmp/malloc_track.so\"' \
> /etc/systemd/system/myapp.service.d/heap-reaper.conf && \
systemctl daemon-reload && systemctl restart myapp.service"
```

To remove it later:

```bash
ssh root@<host> "rm -f /etc/systemd/system/myapp.service.d/heap-reaper.conf && \
systemctl daemon-reload && systemctl restart myapp.service && \
rm -f /tmp/malloc_track.so /tmp/malloc_track_*.txt"
```

## Build Notes

The build script is now compiler- and sysroot-driven instead of depending on one project-specific SDK layout.

On an interactive terminal, the build script now shows the detected compiler and sysroot before building and lets you override the toolchain with a different SDK root, bin path, or compiler path.

Examples:

```bash
./scripts/build.sh
./scripts/build.sh --toolchain-path /opt/sdk
./scripts/build.sh --toolchain-path /opt/sdk/sysroots/x86_64/usr/bin/arm-linux-gnueabi
./scripts/build.sh --arch armv7 --sysroot /opt/sdk/sysroots/armv7
./scripts/build.sh --ptr-map-bits 22 --max-callers 2048
./scripts/build.sh --cc aarch64-linux-gnu-gcc --output bin/malloc_track-aarch64.so
```

Supported build knobs:

- `CC` or `--cc`
- `CROSS_COMPILE`
- `SYSROOT` or `--sysroot`
- `--toolchain-path`
- `--no-prompt`
- `--ptr-map-bits`
- `--max-callers`
- `EXTRA_CFLAGS`
- `EXTRA_LDFLAGS`

## Output Files

The tracker writes these files under `MALLOC_TRACK_OUTPUT_DIR` (default `/tmp`). The remote wrapper sets that to the chosen `--remote-dir` so deployment and collected logs stay in the same location.

| File | Purpose |
|------|---------|
| `<output-dir>/malloc_track_log.txt` | Full snapshot history |
| `<output-dir>/malloc_track_dump.txt` | Latest snapshot only |
| `<output-dir>/malloc_track_btrace.txt` | Sampled backtraces |
| `<output-dir>/malloc_track_maps.txt` | Captured process memory map |
| `<output-dir>/malloc_track_summary.txt` | Final verdict written on exit |
| `<output-dir>/malloc_track_target_bt.txt` | Deep-trace backtraces for `MALLOC_TRACK_TARGET` |

## Reading the Output

The primary signal is `D.Size` in the snapshot table.

- `*** LEAK ***` means a caller is growing by more than 100 KB per snapshot.
- `* suspect *` means more than 10 KB per snapshot.
- `~ growing ~` means positive growth that is smaller but still worth watching.
- `ok` means stable.

The practical rule is simple: a consistently positive `D.Size` across 3 or more snapshots is a leak until proven otherwise.

Backtrace samples are recorded as `module+offset`, for example:

```text
BT#42 alloc#420000 caller=0x00ac9503 (myapp+0x0066c503) sz=17 depth=8
  [0] 0x76e12345  libc.so.6+0x00012345
  [1] 0x00ac9503  myapp+0x0066c503
  [2] 0x00ab1234  myapp+0x00654234
```

## Address Resolution

Use the helper script when you have the unstripped binary:

```bash
./scripts/resolve_leaks.sh --binary /path/to/unstripped-binary
```

On an interactive terminal, `resolve_leaks.sh` now shows the detected binary and `addr2line` command before resolving and lets you override either one. Use `--toolchain-path` to point at a different toolchain bin directory or `--no-prompt` for scripted runs.

For PIE executables, the resolver uses `malloc_track_maps.txt` to subtract the runtime base address before calling `addr2line`.

Manual resolution looks like this:

```bash
addr2line -e /path/to/unstripped-binary -f -C 0x<file-offset>
```

## HTML Report

The HTML report generator reads the collected logs, resolves caller addresses where possible, and emits a self-contained report at `docs/leak_report.html`.

Interactive runs of `generate_report.py` use the same confirmation flow for the detected binary and `addr2line` tool. Use `--toolchain-path` to redirect resolution to a different toolchain, or `--no-prompt` to keep automation noninteractive.

Examples:

```bash
./scripts/generate_report.sh
./scripts/generate_report.sh --binary binaries/myapp.debug --open
python3 scripts/generate_report.py --toolchain-path /opt/sdk/bin
python3 scripts/generate_report.py -l logs/ -b binaries/myapp.debug -o docs/leak_report.html
```

The report includes:

- Summary cards for allocations, frees, live pointers, and health state
- Searchable caller table
- Snapshot trend charts
- Expandable sampled backtraces
- Embedded raw logs

## Runtime Tunables

All tunables are runtime environment variables:

| Variable | Default | Description |
|----------|---------|-------------|
| `MALLOC_TRACK_INTERVAL` | `500000` | Allocations between snapshots |
| `MALLOC_TRACK_SAMPLE_RATE` | `10000` | Sample one backtrace every N allocations |
| `MALLOC_TRACK_BT_DEPTH` | `12` | Backtrace depth, 4 to 32 |
| `MALLOC_TRACK_OOM_CEILING_KB` | `524288` | Memory ceiling used for time-to-OOM estimates |
| `MALLOC_TRACK_OUTPUT_DIR` | `/tmp` | Directory where tracker logs and summaries are written |
| `MALLOC_TRACK_TARGET` | *(none)* | Caller address for focused deep tracing |

Example:

```bash
LD_PRELOAD=/tmp/malloc_track.so \
MALLOC_TRACK_INTERVAL=100000 \
MALLOC_TRACK_BT_DEPTH=16 \
./myapp
```

## Implementation Notes

The tracker is initialized in `malloc_track_init()` and resolves allocator entry points through `dlsym(RTLD_NEXT, ...)`.

It records:

- Immediate caller address using `__builtin_return_address(0)`
- Pointer and size in a fixed hash map
- Per-caller allocation and free counters
- Optional sampled or targeted backtraces using `backtrace()`

The current codebase now intercepts both 32-bit and 64-bit C++ `new` / `new[]` symbols in addition to the C allocation APIs.

## Current Limitations

The tool is broader than before, but it is still opinionated:

- The remote wrapper assumes a systemd-managed service
- Output file names are fixed, even though the output directory is configurable
- External shared-library symbol resolution is not automated beyond module identification
- The pointer map and caller table are fixed-size build-time structures
- Static binaries and non-Linux targets are out of scope

## Repo Layout

```text
.
├── src/
│   ├── malloc_track.c
│   ├── malloc_track_runtime.c
│   ├── malloc_track_tracking.c
│   └── malloc_track_internal.h
├── scripts/
│   ├── build.sh
│   ├── deploy_and_run.sh
│   ├── generate_report.sh
│   ├── generate_report.py
│   ├── resolve_leaks.sh
│   ├── resolve_lib.sh
│   └── resolve_v81.sh
├── bin/
├── docs/
├── eagle_binaries/
└── sample output logs/
```

## Legacy, Examples, and Case Studies

This repository still contains legacy Eagle-specific material because it was the original proving ground for the tool.

- `docs/Eagle_Main_Memory_Leak_Analysis.md` is a concrete case study.
- `docs/malloc_track_howto.md` documents the original Eagle panel workflow.
- `scripts/resolve_lib.sh` and `scripts/resolve_v81.sh` are target-specific helper examples, not part of the generic workflow.

## Troubleshooting

| Problem | Fix |
|---------|-----|
| No output files appear | Verify the process actually launched with `LD_PRELOAD` and confirm the `.so` path exists on the target. |
| Only one snapshot appears | Run longer or lower `MALLOC_TRACK_INTERVAL`. |
| `addr2line` shows `??` everywhere | Use the unstripped binary with debug symbols, not the stripped runtime binary. |
| Resolved locations are wrong | The target is probably PIE. Use `malloc_track_maps.txt` or `resolve_leaks.sh --base ...`. |
| The target slows down | Expected. The tool adds memory and CPU overhead and is meant for debug runs, not production. |
| High PtrMap evictions | Increase `PTR_MAP_SIZE` and rebuild. High evictions mean some frees cannot be matched back reliably. |
| Build fails with no compiler found | Set `CC`, `CROSS_COMPILE`, or `SYSROOT`, or pass them to `./scripts/build.sh`. |

## FAQ

**Does it modify the application binary?**
No. It is a separate shared object loaded via `LD_PRELOAD`.

**What architectures can it be built for?**
The build script now supports host or cross compilation. The most practical targets are `armv7`, `aarch64`, and `x86_64` Linux user-space applications.

**How much memory does it use?**
The pointer hash map is fixed-size and is the dominant cost. On 32-bit targets the current defaults are around 24 MB plus the caller table and log buffers. On 64-bit targets the footprint is higher.

**What if the process crashes while tracking?**
The destructor summary may not be written, but the periodic snapshots already emitted to `malloc_track_log.txt` remain useful.

**Can it be left enabled in production?**
That is not the intended mode. Use it for bounded diagnostic runs, then remove the preload and restart the service normally.
