# malloc_track — Memory Leak Detector for YourApp Panels

**Version 11** — LD_PRELOAD-based runtime memory leak detector for ARM YourApp_Main.

Intercepts `malloc`, `free`, `calloc`, `realloc`, `operator new`, and `operator new[]` without modifying or recompiling YourApp_Main. Produces periodic snapshots showing which callers are leaking memory, sampled backtraces, and a final verdict on exit.

---

## Quick Start (One Command)

```bash
# Deploy, run for 20 minutes, collect results, clean up:
./scripts/deploy_and_run.sh <panel_ip> (xxx.xxx.x.xxx)

# Longer run with auto-resolve:
./scripts/deploy_and_run.sh <panel_ip> -t 60 -b YourApp_binaries/YourApp_Main_unstripped
```

## Manual Workflow (Step by Step)

### 1. Build

```bash
cd Tools/malloc_track/scripts
./build.sh
# Output: ../bin/malloc_track.so
```

Requires the ARM cross-compiler in PATH (same toolchain used for YourApp_Main).

### 2. Deploy to Panel

```bash
scp bin/malloc_track.so root@<panel_ip>:/tmp/
```

### 3. Activate

Edit the YourApp_Main systemd service to inject `LD_PRELOAD`:

```bash
# On the panel:
sed -i '/\[Service\]/a Environment="LD_PRELOAD=/tmp/malloc_track.so"' \
    /lib/systemd/system/YourApp'sMain.service

systemctl daemon-reload
systemctl restart YourApp'sMain.service
```

### 4. Wait

Let YourApp_Main run for **10–30 minutes** (longer = more confident results). malloc_track writes periodic snapshots to `/tmp/malloc_track_dump.txt`.

```bash
# Check progress:
cat /tmp/malloc_track_dump.txt
```

### 5. Collect

Copy the output files from the panel:

```bash
mkdir -p logs
scp root@<panel_ip>:/tmp/malloc_track_*.txt ./logs/
```

### 6. Deactivate (Important!)

```bash
# On the panel:
sed -i '/LD_PRELOAD.*malloc_track/d' /lib/systemd/system/YourApp'sMain.service
systemctl daemon-reload
systemctl restart YourApp'sMain.service
rm /tmp/malloc_track.so /tmp/malloc_track_*.txt
```

### 7. Resolve Addresses

```bash
cd logs
../scripts/resolve_leaks.sh ../YourApp_binaries/YourApp_Main_unstripped
```

### 8. Generate Interactive HTML Report

```bash
# From WSL (needs ARM addr2line + Python 3):
cd Tools/malloc_track
./scripts/generate_report.sh            # defaults: logs/, YourApp_binaries/, -> docs/leak_report.html
./scripts/generate_report.sh --open     # auto-open in Windows browser

# Or directly:
python3 scripts/generate_report.py -l logs/ -b YourApp_binaries/YourApp_Main_unstripped
```

Opens a self-contained dark-themed HTML dashboard with:
- **Dashboard** — summary cards, health status, top leakers
- **Callers** — full table with resolved function names, source locations, searchable
- **Trends** — SVG chart of memory growth across snapshots
- **Backtraces** — expandable per-caller stack traces with resolved frames
- **Raw Logs** — syntax-highlighted original log files

Just update the files in `logs/` and `YourApp_binaries/`, re-run the script, and refresh the report.

Or manually:
```bash
arm-fslc-linux-gnueabi-addr2line -e YourApp_Main_unstripped -f -C 0x<address>
```

> **PIE Binary Note**: YourApp_Main is Position-Independent (PIE). You must subtract the PIE base address (first line of `malloc_track_maps.txt`) from the runtime address before passing it to `addr2line`. The `resolve_leaks.sh` script handles this automatically.

---

## Reading the Output

### Snapshot (malloc_track_dump.txt)

```
  malloc_track v11  |  SNAPSHOT #5  |  Uptime: 25m 30s  |  VmData: 96.0 MB
  --------------------------------------------------------------------------------
  Allocs: 2,500,000  |  Frees: 2,120,000 (84%)  |  Live ptrs: 380,000  |  Evictions: 0
  --------------------------------------------------------------------------------
  HEALTH CHECK:  ATTENTION NEEDED
    *** LEAK:    1 caller(s) growing >100 KB/snapshot
    OK  STABLE:  45 caller(s)
  ESTIMATED LEAK RATE: ~4 KB/min  (~0.2 MB/hour)
  ========================================================...

     #  Caller      Module            Live Cnt    D.Cnt   Live Size      D.Size     Allocs     Frees  Free%    AvgSz  Status
  ----  ----------  ----------------  ---------  --------  ----------  ----------  ---------  ---------  -----  -------  ------------
     1  0x00ac9503  YourApp_Main           13,698    +1,650      246 KB     +27 KB     41,234     27,536    66%     17 B  *** LEAK ***
     2  0x008a9250  YourApp_Main           12,431       +12      321 KB      +1 KB    274,867    262,436    95%     34 B  ~ growing ~
     3  0x754c6f2f  libstdc++             7,031         0      180 KB          0     27,870     20,839    74%     92 B  ok
```

**Key columns:**
| Column | Meaning |
|--------|---------|
| `#` | Row number for easy reference |
| `Caller` | Return address of the allocation call site |
| `Module` | Which binary/library the caller belongs to |
| `Live Cnt` | Number of allocations currently alive (not freed) |
| `D.Cnt` | Change since last snapshot (positive = growing) |
| `Live Size` | Total bytes currently alive (human-readable KB/MB) |
| `D.Size` | Change in size since last snapshot (**leak signal**) |
| `Free%` | Percentage of allocations freed (low = suspicious) |
| `AvgSz` | Average allocation size for this caller |
| `Status` | `*** LEAK ***` (>100KB/snap), `* suspect *` (>10KB), `~ growing ~`, `ok` |

**The #1 rule:** A consistent positive `D.Size` across 3+ snapshots = leak.

### Final Summary (malloc_track_summary.txt)

Written automatically when the process exits:
```
  VERDICT: LEAKS DETECTED -- 2 caller(s) hold 246 KB at exit.

  TOP LEAKERS AT EXIT (sorted by live bytes, descending):
     #  Caller      Module            Live Cnt   Live Size     Allocs     Frees  Free%   Evicts
  ----  ----------  ----------------  ---------  ----------  ---------  ---------  -----  -------
     1  0x00ac9503  YourApp_Main           13,698      246 KB     41,234     27,536    66%        0
```

### Backtrace Samples (malloc_track_btrace.txt)

Shows sampled call stacks with module+offset resolution:
```
BT#42 alloc#420000 caller=0x00ac9503 (YourApp_Main+0x0066c503) sz=17 depth=8
  [0] 0x76e12345  libc.so.6+0x00012345
  [1] 0x00ac9503  YourApp_Main+0x0066c503
  [2] 0x00ab1234  YourApp_Main+0x00654234
  ...
```

---

## Two-Pass Workflow

### Pass 1: Discovery
Run with no special env vars. Examine the dump to find suspect caller addresses.

### Pass 2: Deep-Trace
Once you know the suspect address, get **every** backtrace for that specific caller:

```bash
# On the panel:
sed -i '/\[Service\]/a Environment="LD_PRELOAD=/tmp/malloc_track.so"\nEnvironment="MALLOC_TRACK_TARGET=0x00ac9503"' \
    /lib/systemd/system/YourApp'sMain.service
systemctl daemon-reload
systemctl restart YourApp'sMain.service
```

Or with the wrapper:
```bash
./scripts/deploy_and_run.sh 192.168.1.100 --target 0x00ac9503
```

Results go to `/tmp/malloc_track_target_bt.txt`.

---

## Environment Variables

All settings are tunable at runtime without recompiling:

| Variable | Default | Description |
|----------|---------|-------------|
| `MALLOC_TRACK_INTERVAL` | `500000` | Allocs between snapshots. Lower = more frequent snapshots. |
| `MALLOC_TRACK_SAMPLE_RATE` | `10000` | Backtrace sample every Nth allocation. Lower = more samples. |
| `MALLOC_TRACK_BT_DEPTH` | `12` | Backtrace frame depth (4–32). Deeper = more context, slightly slower. |
| `MALLOC_TRACK_OOM_CEILING_KB` | `524288` | Expected memory ceiling (KB) for time-to-OOM calculation. |
| `MALLOC_TRACK_TARGET` | *(none)* | Caller address for deep-trace mode (captures every BT from this caller). |

Example: faster snapshots with deeper stacks:
```bash
Environment="LD_PRELOAD=/tmp/malloc_track.so"
Environment="MALLOC_TRACK_INTERVAL=100000"
Environment="MALLOC_TRACK_BT_DEPTH=16"
```

---

## Output Files

| File | Description |
|------|-------------|
| `/tmp/malloc_track_log.txt` | All snapshots (append-only history) |
| `/tmp/malloc_track_dump.txt` | Latest snapshot only (quick check) |
| `/tmp/malloc_track_btrace.txt` | Sampled backtraces |
| `/tmp/malloc_track_maps.txt` | Process memory map (for PIE offset calculation) |
| `/tmp/malloc_track_summary.txt` | **Final verdict** — written on process exit |
| `/tmp/malloc_track_target_bt.txt` | Targeted deep-trace backtraces (Pass 2 only) |

---

## File Structure

```
Tools/malloc_track/
├── README.md                    # This file
├── src/                         # Source code
│   ├── malloc_track.c           #   Entry points, globals, constructor/destructor
│   ├── malloc_track_runtime.c   #   Bootstrap allocator, dlsym, maps parsing
│   ├── malloc_track_tracking.c  #   Pointer map, backtraces, snapshots, summary
│   └── malloc_track_internal.h  #   Shared config, structs, internal prototypes
├── scripts/                     # Build, deploy, and resolve scripts
│   ├── build.sh                 #   Cross-compile for ARM
│   ├── deploy_and_run.sh        #   One-command workflow automation
│   ├── generate_report.sh       #   HTML report generator (wrapper)
│   ├── generate_report.py       #   HTML report generator (Python)
│   ├── resolve_leaks.sh         #   Address → source line resolver
│   ├── resolve_lib.sh           #   Resolve shared library addresses
│   └── resolve_v81.sh           #   Panel-specific address resolver
├── bin/                         # Build output
│   └── malloc_track.so          #   Compiled shared library (ARM)
├── YourApp_binaries/              # YourApp_Main binaries for addr2line
│   ├── YourApp_Main               #   Stripped binary (from panel)
│   └── YourApp_Main_unstripped    #   Debug binary (with symbols)
├── logs/                        # Captured panel output logs
│   ├── malloc_track_log.txt     #   All snapshots (append history)
│   ├── malloc_track_dump.txt    #   Latest snapshot only
│   ├── malloc_track_btrace.txt  #   Sampled backtraces
│   ├── malloc_track_maps.txt    #   Process memory map
│   └── malloc_track_summary.txt #   Final verdict (on exit)
└── docs/                        # Analysis notes, HTML reports & generated reports
    ├── leak_report.html             Generated interactive report
    ├── YourApp_Main_Memory_Leak_Analysis.md
    ├── YourApp_main_leak_master.html
    ├── isom_leak_callflow.html
    └── leak_simulation.html
```

---

## How It Works (Technical Details)

1. **LD_PRELOAD injection**: Linux's dynamic linker loads `malloc_track.so` before `libc.so`, so our `malloc`/`free` run first.

2. **Pointer hash map** (2M entries, ~24 MB): Maps every live `(ptr → caller, size)`. On `free`, the map credits the free back to the original caller.

3. **Per-caller stats table** (512 entries): Tracks `live_count`, `live_bytes`, cumulative allocs/frees, and delta-between-snapshots.

4. **Backtrace sampling**: Every Nth allocation, captures an 8–12 frame backtrace via `glibc backtrace()` (uses `.ARM.exidx` unwind tables).

5. **No stdio**: All output uses raw `write()` syscalls to avoid re-entering `malloc` through `printf/fprintf`.

6. **No C++ linkage**: Compiled as pure C to avoid our own `operator new` being intercepted.

7. **Small-module split**: The source is split by responsibility rather than by tiny helpers, so newcomers can follow the runtime path without jumping across too many files.

---

## Troubleshooting

| Problem | Solution |
|---------|----------|
| No output files appear | Check `LD_PRELOAD` is set correctly: `cat /proc/<pid>/environ \| tr '\0' '\n' \| grep PRELOAD` |
| Only 1 snapshot | Wait longer, or lower `MALLOC_TRACK_INTERVAL` to 100000 |
| All addresses show `??` in addr2line | Use the **unstripped** binary (with debug symbols), not the stripped one |
| addr2line gives wrong locations | Binary is PIE — subtract the base from `malloc_track_maps.txt` first. Use `resolve_leaks.sh`. |
| Panel becomes slow | Normal — tracking adds ~5-10% overhead. Not suitable for production. |
| "PtrMap evictions" is high | Increase `PTR_MAP_SIZE` in source. High evictions mean some frees aren't tracked. |
| `Build fails: no compiler` | `export PATH=/opt/iotgw-debug/3.1/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi/:$PATH` then `./scripts/build.sh` |

---

## FAQ

**Q: Does it modify YourApp_Main?**
A: No. It's a separate `.so` loaded via `LD_PRELOAD`. Zero changes to the application binary.

**Q: Can I use it on other ARM applications?**
A: Yes. It works with any dynamically-linked ARM 32-bit ELF binary.

**Q: How much memory does it use?**
A: ~24 MB for the pointer hash map + ~20 KB for the caller table. Fixed regardless of application size.

**Q: What if the application crashes during tracking?**
A: The summary file won't be written (destructor doesn't run on SIGKILL). But periodic snapshots in `malloc_track_log.txt` are still preserved.

**Q: Can I run it in production?**
A: Not recommended. The 5-10% performance overhead and 24 MB memory usage are acceptable for debug runs but not production.
