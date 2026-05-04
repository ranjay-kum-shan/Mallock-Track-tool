# malloc_track — How To Use
***************************************************************************************************************************************************
A step-by-step guide for detecting memory leaks in Eagle_Main on Eagle security panels.

malloc_track is a shared library that gets injected into Eagle_Main at runtime via `LD_PRELOAD`. It intercepts every `malloc`, `free`, `calloc`, `realloc`, and `operator new` call, records who allocated what, and periodically writes snapshots showing which callers are leaking. No changes to Eagle_Main are needed — you just load the .so, wait, and read the output.

> Confluence note: this page intentionally uses plain Markdown tables and lists instead of Mermaid or repo-local image links. Confluence imports standard Markdown reliably, but Mermaid blocks and local image paths often fail unless they are converted to native Confluence macros or uploaded as page attachments.

---

## End-to-End Workflow
***************************************************************************************************************************************************
| Stage | What happens | Output |
|------|--------------|--------|
| 1. Build | Compile `malloc_track.so` from WSL. | `bin/malloc_track.so` |
| 2. Deploy | Copy the shared library to the target panel with SCP. | `/tmp/malloc_track.so` |
| 3. Activate | Inject `LD_PRELOAD=/tmp/malloc_track.so` into the Eagle_Main service. | Tracker loaded into Eagle_Main |
| 4. Run | Let Eagle_Main run under tracking for 10-30 minutes. | Multiple snapshots in `/tmp/` |
| 5. Collect | Pull the generated `malloc_track_*.txt` files back to your workstation. | Local `logs/` directory |
| 6. Deactivate | Remove the preload setting and restart Eagle_Main normally. | Clean panel state |
| 7. Resolve | Run `addr2line` or `resolve_leaks.sh` against the unstripped binary. | Function names and source lines |
| 8. Report | Generate the optional HTML report. | `docs/leak_report.html` |

There are two ways to do this: the **one-command way** (automated script handles everything) or the **manual way** (you do each step yourself). Both are covered below.

---

## Prerequisites
***************************************************************************************************************************************************

Before you start, make sure you have:

- **WSL** with the ARM cross-compiler toolchain installed. The compiler binary is `arm-fslc-linux-gnueabi-gcc`. If it's not in your PATH, add it:
  ```bash
  export PATH=/opt/iotgw-debug/3.1/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi/:$PATH
  ```

- **SSH key access** to the target panel. You should be able to `ssh root@<panel_ip>` without a password. If not:
  ```bash
  ssh-copy-id root@<panel_ip>
  ```

- **The unstripped Eagle_Main binary** (with debug symbols) for address resolution. Place it at:
  ```
  Tools/malloc_track/eagle_binaries/Eagle_Main_unstripped
  ```
  The stripped binary from the panel (`/honeywell/app/Eagle_Main`) won't give you function names.

- **Python 3.6+** if you want the HTML report.

---

## Option A — One Command (Recommended)
***************************************************************************************************************************************************

The `deploy_and_run.sh` script handles the entire workflow — build, deploy, activate, wait, collect, deactivate, resolve.

```bash
cd Tools/malloc_track

# Basic 20-minute run:
./scripts/deploy_and_run.sh 192.168.1.100

# 60-minute run with automatic address resolution:
./scripts/deploy_and_run.sh 192.168.1.100 -t 60 -b eagle_binaries/Eagle_Main_unstripped
```

When it finishes, your results are in `./results_<timestamp>/`. Skip ahead to **Reading the Results** below.

**Available options:**

| Option | Default | What it does |
|--------|---------|-------------|
| `-t, --time MINUTES` | 20 | How long to let Eagle_Main run while tracking |
| `-b, --binary PATH` | *(none)* | Path to unstripped binary — enables auto addr2line resolution |
| `-s, --service NAME` | `01eagleMain.service` | Systemd service name |
| `-o, --output DIR` | `./results_<timestamp>` | Where to save collected logs |
| `--target HEX_ADDR` | *(none)* | Deep-trace mode (Pass 2) — see below |
| `--collect-only` | — | Just collect, don't deploy again |
| `--cleanup-only` | — | Just remove malloc_track from panel |
| `--no-cleanup` | — | Leave malloc_track running after collection |

---

## Option B — Step by Step (Manual)
***************************************************************************************************************************************************

If you want full control or the automated script doesn't work for your setup.

---

**Step 1 — Build**
**************************************************************************

Compile the shared library from WSL:

```bash
cd Tools/malloc_track/scripts
./build.sh
```

This produces `../bin/malloc_track.so` (~80-90 KB). The script finds the ARM compiler automatically — it looks for `arm-fslc-linux-gnueabi-gcc`, `arm-poky-linux-gnueabi-gcc`, or `arm-linux-gnueabi-gcc` in PATH.

If the build fails with "no compiler found", set the toolchain path first:
```bash
export PATH=/opt/iotgw-debug/3.1/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi/:$PATH
```

---

**Step 2 — Deploy to the panel**
**************************************************************************

Copy the .so file to the panel over SCP:

```bash
scp bin/malloc_track.so root@192.168.1.100:/tmp/
```

---

**Step 3 — Activate**
**************************************************************************

On the panel, inject `LD_PRELOAD` into the Eagle_Main systemd service so the tracker loads when Eagle_Main starts:

```bash
ssh root@192.168.1.100

# Add the LD_PRELOAD environment variable to the service
sed -i '/\[Service\]/a Environment="LD_PRELOAD=/tmp/malloc_track.so"' \
    /lib/systemd/system/01eagleMain.service

# Restart Eagle_Main with the tracker loaded
systemctl daemon-reload
systemctl restart 01eagleMain.service
```

At this point, malloc_track is running inside Eagle_Main. It starts writing output files to `/tmp/` immediately.

---

**Step 4 — Wait and monitor**
**************************************************************************

Let it run for at least 10-30 minutes. Longer runs give more confident results — you need at least 3-4 snapshots to distinguish real leaks from startup noise.

Check progress at any time:

```bash
# From your workstation:
ssh root@192.168.1.100 "cat /tmp/malloc_track_dump.txt"
```

You'll see the latest snapshot with a table of callers, their live allocation counts, and delta sizes. If you see entries marked `*** LEAK ***` or `* suspect *`, the tracker is finding something.

---

**Step 5 — Collect the output**
**************************************************************************

Once you've waited long enough, pull all the output files to your workstation:

```bash
mkdir -p logs
scp root@192.168.1.100:/tmp/malloc_track_*.txt ./logs/
```

---

**Step 6 — Deactivate**
**************************************************************************

This is important. Don't leave the tracker running — it uses ~24 MB of RAM for its hash map and adds 5-10% CPU overhead.

```bash
ssh root@192.168.1.100

# Remove the LD_PRELOAD line from the service
sed -i '/LD_PRELOAD.*malloc_track/d' /lib/systemd/system/01eagleMain.service

# Restart Eagle_Main without the tracker
systemctl daemon-reload
systemctl restart 01eagleMain.service

# Clean up temp files
rm /tmp/malloc_track.so /tmp/malloc_track_*.txt
```

---

**Step 7 — Resolve addresses**
**************************************************************************

The output files contain raw hex addresses like `0x00ac9503`. To convert these to function names and source locations:

```bash
cd logs
../scripts/resolve_leaks.sh ../eagle_binaries/Eagle_Main_unstripped
```

The script handles PIE base subtraction automatically (reads it from `malloc_track_maps.txt`).

You can also resolve manually:
```bash
# Get the PIE base from the maps file (first address on the first line)
# e.g., 00499000-00e1f000 r-xp ... Eagle_Main → base = 0x00499000

# Subtract base from runtime address
python3 -c "print(hex(0x00ac9503 - 0x00499000))"
# → 0x613503

# Resolve with addr2line
arm-fslc-linux-gnueabi-addr2line -e Eagle_Main_unstripped -f -C 0x613503
```

---

**Step 8 — Generate an HTML report** (optional)
**************************************************************************

```bash
cd Tools/malloc_track
./scripts/generate_report.sh --open
```

This produces a self-contained HTML file at `docs/leak_report.html` with a dashboard, searchable caller table, trend charts, and expandable backtraces. The `--open` flag opens it in your browser automatically.

Or call the Python script directly:
```bash
python3 scripts/generate_report.py -l logs/ -b eagle_binaries/Eagle_Main_unstripped
```

---

## How It Works Under the Hood
***************************************************************************************************************************************************

**Runtime path**

| Step | What happens |
|------|--------------|
| Application call | Eagle_Main calls `malloc()`, `calloc()`, `realloc()`, or `new`. |
| Intercept | `malloc_track.so` receives the call first because it was loaded with `LD_PRELOAD`. |
| Track | The tracker records `ptr -> (caller, size)` in its hash map and updates live counters. |
| Allocate | The call is forwarded to the real glibc allocator. |
| Free path | On `free()`, the tracker looks up the original owner, credits the free, and removes the pointer entry. |

**Files written by the tracker**

| File | When it is written | What it is for |
|------|--------------------|----------------|
| `/tmp/malloc_track_dump.txt` | Every 500K allocations | Latest snapshot only |
| `/tmp/malloc_track_log.txt` | Every 500K allocations | Full snapshot history |
| `/tmp/malloc_track_btrace.txt` | Every 10K allocations | Sampled backtraces |
| `/tmp/malloc_track_maps.txt` | Once at startup | Process memory map and PIE base |
| `/tmp/malloc_track_summary.txt` | On process exit | Final verdict and top leakers |

When Eagle_Main starts with `LD_PRELOAD=/tmp/malloc_track.so`, the .so's constructor runs first. It resolves the real glibc `malloc`/`free`/etc. via `dlsym`, parses `/proc/self/maps` for module address ranges, and sets up a 2M-entry hash map (~24 MB).

From that point on, every allocation call goes through the tracker first. It grabs the return address of the caller (`__builtin_return_address(0)`), stores `ptr → (caller, size)` in the hash map, then calls the real glibc allocator. On `free()`, it looks up the pointer, credits the free back to whoever originally allocated it, and deletes the entry.

Every 500,000 allocations (configurable), it writes a snapshot — a sorted table of all callers with their live allocation counts, byte totals, and how much each has changed since the last snapshot. That delta (`D.Size`) is the leak signal.

---

## Reading the Results
***************************************************************************************************************************************************

Here's what a typical snapshot looks like in `malloc_track_dump.txt`:

```
  malloc_track v11  |  SNAPSHOT #5  |  Uptime: 25m 30s  |  VmData: 96.0 MB
  ────────────────────────────────────────────────────────────────────────────
  Allocs: 2,500,000  |  Frees: 2,120,000 (84%)  |  Live ptrs: 380,000  |  Evictions: 0
  ────────────────────────────────────────────────────────────────────────────
  HEALTH CHECK:  ATTENTION NEEDED
    *** LEAK:    1 caller(s) growing >100 KB/snapshot
    OK  STABLE:  45 caller(s)
  ESTIMATED LEAK RATE: ~4 KB/min  (~0.2 MB/hour)

     #  Caller      Module         Live Cnt   D.Cnt   Live Size    D.Size    Allocs    Frees  Free%   AvgSz  Status
  ────  ──────────  ───────────    ────────  ───────  ──────────  ────────  ────────  ───────  ─────  ──────  ──────────
     1  0x00ac9503  Eagle_Main       13,698   +1,650     246 KB    +27 KB    41,234   27,536    66%    17 B  *** LEAK ***
     2  0x008a9250  Eagle_Main       12,431      +12     321 KB      +1 KB  274,867  262,436    95%    34 B  ~ growing ~
     3  0x754c6f2f  libstdc++         7,031        0     180 KB         0    27,870   20,839    74%    92 B  ok
```

The columns that matter most:

| Column | What to look at |
|--------|----------------|
| **D.Size** | The change in live bytes since the last snapshot. This is the leak signal. A consistently positive value across 3+ snapshots = confirmed leak. |
| **Free%** | How much of a caller's allocations have been freed. Below 70% is suspicious. |
| **Status** | `*** LEAK ***` = growing >100 KB per snapshot. `* suspect *` = >10 KB. `~ growing ~` = any positive delta. `ok` = stable. |
| **Live Size** | Total bytes currently alive from this caller — tells you the magnitude. |

---

## Decision Tree — Is It a Real Leak?
***************************************************************************************************************************************************
1. Start with `malloc_track_dump.txt` and look at `D.Size` for the same caller across at least 3 snapshots.
2. If `D.Size` is only large in snapshot #1, treat it as startup initialization, not a leak.
3. If `D.Size` fluctuates around zero, treat it as normal churn, not a leak.
4. If `D.Size` stays positive across 3 or more snapshots, treat it as a real leak and note the caller address.

| `D.Size` per snapshot | Interpretation | Priority |
|-----------------------|----------------|----------|
| `> 100 KB` | Marked `*** LEAK ***` | High |
| `10-100 KB` | Marked `* suspect *` | Medium |
| `< 10 KB` but consistently positive | Marked `~ growing ~` | Low |

Common false positives to ignore:

- **Snapshot #1 shows large D.Size, then it drops to zero.** This is normal startup — the application allocates caches, lookup tables, etc. during init. They're permanent but bounded. Not a leak.

- **A caller has low Free% but D.Size is zero.** It allocated a lot of memory that it intends to keep forever (data structures, singletons). That's fine — no growth means no leak.

---

## Going Deeper — The Two-Pass Workflow
***************************************************************************************************************************************************

If you find a leaker, you probably want full call stacks to trace it back to the source code. That's what Pass 2 is for.

| Pass | Goal | Steps | Result |
|------|------|-------|--------|
| Pass 1 — Discovery | Find a leaking caller address. | Deploy with defaults, run for about 20 minutes, inspect `malloc_track_dump.txt`, and note any caller with consistently positive `D.Size`. | A suspect caller such as `0x00ac9503`. |
| Pass 2 — Deep Trace | Capture full call stacks for one specific caller. | Redeploy with `MALLOC_TRACK_TARGET=<address>`, run again, collect `malloc_track_target_bt.txt`, and resolve every frame. | A source-level allocation path you can debug and fix. |

If Pass 1 does not find a clear leaker, run longer or reduce `MALLOC_TRACK_INTERVAL` so snapshots happen more often.

**Pass 1** is what you've already done — a normal run to find out which callers are leaking. You get a hex address.

**Pass 2** re-runs with the `MALLOC_TRACK_TARGET` env var set to that address. In this mode, the tracker captures a full backtrace for every single allocation from that caller (not just sampled ones). The output goes to `/tmp/malloc_track_target_bt.txt`.

With the automated script:
```bash
./scripts/deploy_and_run.sh 192.168.1.100 --target 0x00ac9503 -t 10
```

Or manually on the panel:
```bash
sed -i '/\[Service\]/a Environment="LD_PRELOAD=/tmp/malloc_track.so"\nEnvironment="MALLOC_TRACK_TARGET=0x00ac9503"' \
    /lib/systemd/system/01eagleMain.service
systemctl daemon-reload
systemctl restart 01eagleMain.service
```

After collecting `malloc_track_target_bt.txt`, resolve the addresses and you'll have full stack traces showing exactly which code path is allocating without freeing.

---

## Tuning
***************************************************************************************************************************************************

All settings can be adjusted via environment variables without recompiling. Set them in the systemd service file alongside `LD_PRELOAD`.

| Variable | Default | What it controls |
|----------|---------|-----------------|
| `MALLOC_TRACK_INTERVAL` | 500,000 | Allocations between snapshots. Lower = more frequent but more I/O. |
| `MALLOC_TRACK_SAMPLE_RATE` | 10,000 | Take a backtrace sample every Nth allocation. |
| `MALLOC_TRACK_BT_DEPTH` | 12 | Stack frame depth for backtraces (4-32). |
| `MALLOC_TRACK_OOM_CEILING_KB` | 524,288 | Expected memory ceiling for the time-to-OOM estimate. |
| `MALLOC_TRACK_TARGET` | *(none)* | Hex address for deep-trace mode (Pass 2). |

For a quicker feedback loop during investigation, lower the interval:
```bash
Environment="LD_PRELOAD=/tmp/malloc_track.so"
Environment="MALLOC_TRACK_INTERVAL=100000"
Environment="MALLOC_TRACK_BT_DEPTH=16"
```

---

## Output Files Reference
***************************************************************************************************************************************************

All files are written to `/tmp/` on the panel.

| File | When written | Description |
|------|-------------|-------------|
| `malloc_track_dump.txt` | Every snapshot (overwritten) | Latest snapshot only — check this for a quick status. |
| `malloc_track_log.txt` | Every snapshot (appended) | Full history of all snapshots. Use this to see trends over time. |
| `malloc_track_btrace.txt` | Periodically (appended) | Sampled call stacks with module+offset addresses. |
| `malloc_track_maps.txt` | Once at startup | Process memory map. First line has the PIE base address. |
| `malloc_track_summary.txt` | On process exit | Final verdict with top leakers sorted by live bytes. |
| `malloc_track_target_bt.txt` | Pass 2 only (appended) | Every backtrace for the targeted caller address. |

---

## Troubleshooting
***************************************************************************************************************************************************

**No output files appear.**
Check that LD_PRELOAD is actually set: `cat /proc/$(pidof Eagle_Main)/environ | tr '\0' '\n' | grep PRELOAD`. If it's missing, the sed command may not have matched the `[Service]` section — check the service file manually.

**Only one snapshot shows up.**
Either Eagle_Main isn't allocating enough to trigger the 500K-alloc threshold, or it hasn't run long enough. Lower the interval: `MALLOC_TRACK_INTERVAL=100000`.

**addr2line shows `??` for everything.**
You're using the stripped binary. You need the unstripped one with debug symbols.

**addr2line gives wrong function names / line numbers.**
Eagle_Main is a PIE binary — runtime addresses are relocated. Subtract the PIE base (from `malloc_track_maps.txt` first line) before passing to addr2line. The `resolve_leaks.sh` script does this automatically.

**The panel becomes noticeably slower.**
Normal. The tracker adds ~5-10% overhead. This is a debug tool, not meant for production.

**High eviction count in the snapshot header.**
The hash map is filling up. The data is still usable — the top leakers are accurately tracked — but if you need precise numbers for smaller callers, increase `PTR_MAP_SIZE` in `src/malloc_track_internal.h` and rebuild.

**Build fails: no compiler found.**
Set the toolchain path:
```bash
export PATH=/opt/iotgw-debug/3.1/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi/:$PATH
```

---

## Quick Reference Card
***************************************************************************************************************************************************


```
BUILD:    cd Tools/malloc_track/scripts && ./build.sh
DEPLOY:   scp bin/malloc_track.so root@PANEL:/tmp/
ACTIVATE: ssh root@PANEL "sed -i '/\[Service\]/a Environment=\"LD_PRELOAD=/tmp/malloc_track.so\"' \
              /lib/systemd/system/01eagleMain.service && systemctl daemon-reload && \
              systemctl restart 01eagleMain.service"
CHECK:    ssh root@PANEL "cat /tmp/malloc_track_dump.txt"
COLLECT:  scp root@PANEL:/tmp/malloc_track_*.txt ./logs/
CLEANUP:  ssh root@PANEL "sed -i '/LD_PRELOAD.*malloc_track/d' \
              /lib/systemd/system/01eagleMain.service && systemctl daemon-reload && \
              systemctl restart 01eagleMain.service && rm -f /tmp/malloc_track*"
RESOLVE:  cd logs && ../scripts/resolve_leaks.sh ../eagle_binaries/Eagle_Main_unstripped
REPORT:   cd Tools/malloc_track && ./scripts/generate_report.sh --open

ONE-SHOT: ./scripts/deploy_and_run.sh PANEL_IP -t 30 -b eagle_binaries/Eagle_Main_unstripped
```