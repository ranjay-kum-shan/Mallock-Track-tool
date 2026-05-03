# malloc_track — Complete Codebase Walkthrough (Updated)

> **Version 11** | ARM LD_PRELOAD-based memory leak detector  
> Refactored: monolithic source → **4-file split** for maintainability

---

## Table of Contents

1. [High-Level Architecture](#1-high-level-architecture)
2. [What Changed: The Refactoring](#2-what-changed-the-refactoring)
3. [Data Flow (Sequence Diagram)](#3-data-flow)
4. [File 1: malloc_track_internal.h — Shared Header](#4-file-1-malloc_track_internalh--shared-header)
5. [File 2: malloc_track.c — Entrypoints & Lifecycle](#5-file-2-malloc_trackc--entrypoints--lifecycle)
6. [File 3: malloc_track_runtime.c — Bootstrap & Maps](#6-file-3-malloc_track_runtimec--bootstrap--maps)
7. [File 4: malloc_track_tracking.c — Tracking & Reports](#7-file-4-malloc_track_trackingc--tracking--reports)
8. [Scripts](#8-scripts)
9. [Output Files Reference](#9-output-files-reference)
10. [Key Design Decisions](#10-key-design-decisions)
11. [Application Impact & System Overhead](#11-application-impact--system-overhead)

---

## 1. High-Level Architecture

```mermaid
graph TB
    A["YourApp_Main (ARM Process)"] -->|"calls malloc/free/new"| B["malloc_track.so<br/>(LD_PRELOAD interceptor)"]
    B -->|"calls real_malloc/real_free"| C["libc.so<br/>(actual allocator)"]
    B -->|"records to"| D["Pointer Map<br/>(2M-slot hash table)"]
    B -->|"updates"| E["Caller Table<br/>(512-row stats)"]
    B -->|"writes every Nth call"| F["Snapshot Files<br/>(log + dump)"]
    B -->|"samples backtraces"| G["Backtrace File"]
    B -->|"on exit"| H["Summary File<br/>(VERDICT)"]
    
    subgraph "Post-Processing (Host)"
        I["resolve_leaks.sh"] -->|"addr2line"| J["Source Lines"]
        K["generate_report.py"] -->|"parses logs"| L["Interactive HTML"]
    end
    
    F --> I
    G --> I
    F --> K
    G --> K
```

**In one paragraph:** `malloc_track.so` is injected via Linux's `LD_PRELOAD` into the target process. It defines `malloc`, `free`, `calloc`, `realloc`, and `operator new` / `operator new[]`, so the dynamic linker uses our implementations first. Our interceptors call the *real* libc allocators (found via `dlsym(RTLD_NEXT, ...)`), then record who allocated what into a 2M-entry hash table and a 512-row stats table. Periodically, a human-readable snapshot is written to disk. On process exit, a final verdict is produced.

---

## 2. What Changed: The Refactoring

The old monolithic `malloc_track.c` (2,229 lines) has been **split into 4 files by responsibility**:

```mermaid
graph LR
    subgraph "OLD (single file)"
        OLD["malloc_track.c<br/>2,229 lines<br/>Everything in one file"]
    end

    subgraph "NEW (4 files)"
        H["malloc_track_internal.h<br/>122 lines<br/>Types, constants, externs"]
        M["malloc_track.c<br/>238 lines<br/>Interceptors + lifecycle"]
        R["malloc_track_runtime.c<br/>146 lines<br/>Bootstrap + dlsym + maps"]
        T["malloc_track_tracking.c<br/>878 lines<br/>Pointer map + reports"]
    end

    OLD -->|refactored into| H
    OLD -->|refactored into| M
    OLD -->|refactored into| R
    OLD -->|refactored into| T

    M -->|"#include"| H
    R -->|"#include"| H
    T -->|"#include"| H
```

| Aspect | Before | After |
|--------|--------|-------|
| Source files | 1 (`malloc_track.c`, 2229 lines) | 4 files (1384 total lines) |
| Global variables | `static` in one file | `extern` in header, defined in `malloc_track.c` |
| Internal functions | `static` in one file | Non-static with prototypes in header |
| Interceptors | Inline tracking logic (duplicated) | Delegated to `track_allocation_if_needed()` helper |
| Build | Single `.c` file | Three `.c` files compiled + linked together |

> [!TIP]
> **Recommended reading order for newcomers:**
> 1. [malloc_track_internal.h](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/src/malloc_track_internal.h) — understand the types and constants
> 2. [malloc_track.c](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/src/malloc_track.c) — see how interception & lifecycle works
> 3. [malloc_track_runtime.c](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/src/malloc_track_runtime.c) — understand bootstrap & address resolution
> 4. [malloc_track_tracking.c](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/src/malloc_track_tracking.c) — the heavy lifting (pointer map, snapshots, reports)

---

## 3. Data Flow

```mermaid
sequenceDiagram
    participant App as YourApp_Main code
    participant MC as malloc_track.c<br/>(interceptor)
    participant RT as malloc_track_runtime.c<br/>(bootstrap/resolve)
    participant TK as malloc_track_tracking.c<br/>(tracking)
    participant Libc as real_malloc (libc)

    Note over App,MC: App calls malloc(64)
    App->>MC: malloc(64)
    MC->>RT: resolve() — find real_malloc if needed
    MC->>Libc: real_malloc(64) → ptr=0xABC
    MC->>MC: track_allocation_if_needed()
    MC->>TK: record_alloc(caller, 0xABC, 64)
    TK->>TK: pmap_insert() + update caller stats
    Note over TK: Every 500K allocs → write snapshot
    MC-->>App: return 0xABC

    Note over App,MC: App calls free(0xABC)
    App->>MC: free(0xABC)
    MC->>RT: is_boot_ptr()? No
    MC->>MC: track_free_if_needed()
    MC->>TK: record_free(0xABC)
    TK->>TK: pmap_remove() → credit caller
    MC->>Libc: real_free(0xABC)
```

---

## 4. File 1: malloc_track_internal.h — Shared Header

[malloc_track_internal.h](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/src/malloc_track_internal.h) — **122 lines**

This is the central contract between all three `.c` files. It contains **no logic** — only declarations.

### Include Guard & System Headers (Lines 1–13)

```c
#ifndef MALLOC_TRACK_INTERNAL_H
#define MALLOC_TRACK_INTERNAL_H

#define _GNU_SOURCE     // Exposes RTLD_NEXT in <dlfcn.h>

#include <dlfcn.h>      // dlsym(), RTLD_NEXT
#include <execinfo.h>   // backtrace()
#include <fcntl.h>      // open(), O_WRONLY, O_CREAT
#include <pthread.h>    // pthread_mutex_t
#include <stdlib.h>     // getenv(), size_t
#include <string.h>     // memset(), strlen(), strstr()
#include <time.h>       // clock_gettime()
#include <unistd.h>     // write(), read(), close()
```

> [!IMPORTANT]
> `_GNU_SOURCE` MUST appear before `<dlfcn.h>`. Without it, `RTLD_NEXT` is undefined and the entire tool cannot function.

### Configuration Constants (Lines 24–43)

```c
#define DUMP_INTERVAL     500000      // Allocs between snapshots
#define MAX_CALLERS       512         // Max unique caller addresses tracked
#define DUMP_FILE         "/tmp/malloc_track_log.txt"
#define LATEST_FILE       "/tmp/malloc_track_dump.txt"
#define MAPS_FILE         "/tmp/malloc_track_maps.txt"
#define SUMMARY_FILE      "/tmp/malloc_track_summary.txt"
#define BT_FILE           "/tmp/malloc_track_btrace.txt"
#define BT_SAMPLE_RATE    10000       // BT every 10,000th allocation
#define BT_MAX_SAMPLES    5000        // Max sampled backtraces
#define BT_DEPTH          12          // Stack frames per BT (4–32)
#define TARGET_BT_FILE    "/tmp/malloc_track_target_bt.txt"
#define TARGET_BT_MAX     50000       // Deep-trace max captures
#define PTR_MAP_SIZE      (1 << 21)   // 2^21 = 2,097,152 slots (~24 MB)
#define PTR_MAP_MASK      (PTR_MAP_SIZE - 1)
#define MAX_MAP_ENTRIES   256         // Max /proc/self/maps entries
#define BOOT_BUF_SIZE     8192        // Bootstrap buffer (8 KB)
```

### Data Structures (Lines 45–68)

#### `ptr_entry_t` — One slot in the pointer hash map
```c
typedef struct {
    unsigned long ptr;      // Allocated pointer (0 = empty slot)
    unsigned long caller;   // Code address that called malloc/new
    unsigned long size;     // Allocation size in bytes
} ptr_entry_t;              // 12 bytes per entry × 2M = ~24 MB total
```

#### `entry_t` — Per-caller statistics row
```c
typedef struct {
    unsigned long caller;          // Code address (e.g., 0x00ac9503)
    unsigned long alloc_count;     // Total allocs made (cumulative)
    unsigned long alloc_bytes;     // Total bytes allocated (cumulative)
    unsigned long free_count;      // Total frees credited back
    unsigned long free_bytes;      // Total bytes freed
    unsigned long live_count;      // Currently alive (allocs - frees)
    unsigned long live_bytes;      // Currently held (alloc_bytes - free_bytes)
    unsigned long prev_live_count; // Value at LAST snapshot (for delta)
    unsigned long prev_live_bytes; // Value at LAST snapshot (for delta)
    unsigned long evict_count;     // Ptr map evictions for this caller
} entry_t;
```

**The key leak signal:** `delta = live_bytes - prev_live_bytes`. Consistently positive across 3+ snapshots = **leak**.

#### `map_entry_t` — One entry in the memory map table
```c
typedef struct {
    unsigned long start;   // Region start address
    unsigned long end;     // Region end address
    char name[80];         // Module name ("YourApp_Main", "libc.so.6")
} map_entry_t;
```

### Extern Declarations (Lines 70–106)

All global variables are **defined** in `malloc_track.c` and declared `extern` here so the other `.c` files can access them:

| Category | Variables |
|----------|-----------|
| **Runtime config** | `cfg_dump_interval`, `cfg_bt_sample_rate`, `cfg_bt_depth`, `cfg_oom_ceiling_kb` |
| **Pointer map** | `g_pmap[]`, `g_pmap_used`, `g_pmap_collisions` |
| **Caller table** | `g_tab[]`, `g_n` |
| **Global counters** | `g_cnt`, `g_free_cnt`, `g_bytes`, `g_dump_cnt`, `g_snap_num`, `g_start_sec` |
| **Thread safety** | `g_mtx` |
| **Real allocators** | `real_malloc`, `real_free`, `real_calloc`, `real_realloc` |
| **Backtrace state** | `g_bt_samples`, `g_target_caller`, `g_target_bt_count` |
| **Memory map** | `g_maps_tab[]`, `g_maps_n` |
| **Guards** | `g_in`, `g_boot[]`, `g_boot_off`, `g_resolving`, `g_maps_done` |

### Function Prototypes (Lines 108–121)

```c
// From malloc_track_runtime.c
unsigned long parse_hex_str(const char *s);
void parse_maps_table(void);
const char *resolve_map_addr(unsigned long addr, unsigned long *out_offset);
int is_boot_ptr(void *p);
void *boot_alloc(size_t total);
void resolve(void);
void capture_maps_lazy(void);

// From malloc_track_tracking.c
void sample_backtrace(unsigned long caller, size_t sz);
void targeted_backtrace(unsigned long caller, size_t sz);
void record_alloc(unsigned long caller, unsigned long ptr, size_t sz);
void record_free(unsigned long ptr);
void malloc_track_write_final_summary(void);
```

---

## 5. File 2: malloc_track.c — Entrypoints & Lifecycle

[malloc_track.c](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/src/malloc_track.c) — **238 lines**

This is the **shortest path through the tool**: constructor → interceptors → destructor. All heavy lifting is delegated to the other two files.

### Global Variable Definitions (Lines 16–52)

All the `extern` declarations from the header are **defined** here. This file "owns" the memory for every shared variable:

```c
unsigned long cfg_dump_interval = DUMP_INTERVAL;  // Runtime-configurable
unsigned long cfg_bt_sample_rate = BT_SAMPLE_RATE;
int cfg_bt_depth = BT_DEPTH;
unsigned long cfg_oom_ceiling_kb = 512 * 1024;    // 512 MB OOM ceiling

ptr_entry_t g_pmap[PTR_MAP_SIZE];                 // ~24 MB hash table
unsigned long g_pmap_used = 0;
unsigned long g_pmap_collisions = 0;

entry_t g_tab[MAX_CALLERS];                       // 512 caller rows
int g_n = 0;

// ... counters, mutex, function pointers, backtrace state, maps, guards ...

volatile int g_in = 0;                            // Re-entrancy guard
char g_boot[BOOT_BUF_SIZE];                       // 8 KB bootstrap buffer
volatile size_t g_boot_off = 0;
volatile int g_resolving = 0;
volatile int g_maps_done = 0;
```

### `track_allocation_if_needed()` — New Shared Helper (Lines 54–67)

```c
static void track_allocation_if_needed(unsigned long caller, void *ptr, size_t size)
{
    if (!ptr || g_in) return;              // NULL pointer or re-entering → skip

    g_in = 1;                              // Set re-entrancy guard
    record_alloc(caller, (unsigned long)ptr, size);  // → tracking.c
    if (g_cnt % cfg_bt_sample_rate == 0 && g_bt_samples < BT_MAX_SAMPLES) {
        sample_backtrace(caller, size);    // → tracking.c (periodic sampling)
    }
    if (g_target_caller && caller == g_target_caller && g_target_bt_count < TARGET_BT_MAX) {
        targeted_backtrace(caller, size);  // → tracking.c (deep-trace mode)
    }
    g_in = 0;                              // Clear re-entrancy guard
}
```

> [!TIP]
> This is **new in the refactored code**. Previously, every interceptor (`malloc`, `calloc`, `_Znwj`, etc.) duplicated this logic inline. Now it's a single helper — **DRY principle in action**.

### `track_free_if_needed()` — New Shared Helper (Lines 69–75)

```c
static void track_free_if_needed(void *ptr)
{
    if (g_in) return;                      // Skip if re-entering
    g_in = 1;
    record_free((unsigned long)ptr);       // → tracking.c
    g_in = 0;
}
```

### Constructor — `malloc_track_init()` (Lines 77–144)

```c
__attribute__((constructor))
static void malloc_track_init(void)
```

Runs **automatically** when the `.so` is loaded, before `main()`. Parses 5 environment variables using manual decimal/hex conversion (no `atoi`/`strtol` — they may call `malloc`):

| Env Var | Parsed Into | Validation | Default |
|---------|-------------|------------|---------|
| `MALLOC_TRACK_INTERVAL` | `cfg_dump_interval` | ≥ 10,000 | 500,000 |
| `MALLOC_TRACK_SAMPLE_RATE` | `cfg_bt_sample_rate` | ≥ 100 | 10,000 |
| `MALLOC_TRACK_BT_DEPTH` | `cfg_bt_depth` | 4–32 | 12 |
| `MALLOC_TRACK_OOM_CEILING_KB` | `cfg_oom_ceiling_kb` | > 0 | 524,288 (512 MB) |
| `MALLOC_TRACK_TARGET` | `g_target_caller` | hex parse | 0 (disabled) |

After parsing:
- Calls `parse_maps_table()` → runtime.c (build module address table)
- If target mode enabled: creates `TARGET_BT_FILE` with header (manual hex output using `write()`)

### Interceptors (Lines 147–229)

All 6 interceptors follow the same streamlined pattern:

```
resolve() → real_alloc(size) → track_allocation_if_needed() → return pointer
```

#### `malloc(size_t size)` — Lines 147–157
```c
void *malloc(size_t size) {
    void *p;
    resolve();                              // Ensure real_malloc is found
    if (!real_malloc) return boot_alloc(size);  // Startup: use bootstrap
    p = real_malloc(size);                  // ACTUAL allocation
    track_allocation_if_needed(             // Record + optional BT
        (unsigned long)__builtin_return_address(0), p, size);
    return p;
}
```

`__builtin_return_address(0)` = GCC intrinsic → the instruction address that called `malloc`. This is our "caller" identifier.

#### `free(void *ptr)` — Lines 159–166
```c
void free(void *ptr) {
    if (!ptr) return;                       // free(NULL) = no-op (C standard)
    if (is_boot_ptr(ptr)) return;           // Don't pass bootstrap ptrs to libc
    resolve();
    track_free_if_needed(ptr);              // Credit the free to original caller
    if (real_free) real_free(ptr);          // ACTUAL free
}
```

#### `calloc(size_t n, size_t sz)` — Lines 168–185
Special bootstrap handling: `dlsym()` calls `calloc()` during `resolve()`. If `real_calloc` isn't ready yet → `boot_alloc()` + `memset(0)`.

#### `realloc(void *ptr, size_t size)` — Lines 187–209
Treated as **free(old) + malloc(new)**:
1. `track_free_if_needed(old_ptr)` — BEFORE `real_realloc` (old ptr may become invalid)
2. `real_realloc(ptr, size)` → new pointer
3. `track_allocation_if_needed(new_ptr)` — record the new allocation

Bootstrap edge case: if `ptr` is from `g_boot[]`, do `real_malloc` + `memcpy` instead.

#### `_Znwj` and `_Znaj` — Lines 211–229

C++ `operator new` and `operator new[]` on ARM 32-bit. Mangled names:
- `_Znwj` = `operator new(unsigned int)` (size_t = unsigned int on ARM32, mangled as `j`)
- `_Znaj` = `operator new[](unsigned int)`

Both identical to `malloc` in logic. Benefit: `__builtin_return_address(0)` captures app code, not libstdc++.

### Destructor — `malloc_track_fini()` (Lines 231–238)

```c
__attribute__((destructor))
static void malloc_track_fini(void) {
    if (g_in) return;
    g_in = 1;
    malloc_track_write_final_summary();       // → tracking.c
    g_in = 0;
}
```

Runs automatically on process exit (but NOT on `SIGKILL`). Delegates heavy report generation to tracking.c.

---

## 6. File 3: malloc_track_runtime.c — Bootstrap & Maps

[malloc_track_runtime.c](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/src/malloc_track_runtime.c) — **146 lines**

This file answers three questions:
1. How do we find the real `malloc`/`free` without recursing?
2. How do we survive allocations during `dlsym()`?
3. How do we map raw addresses to module names?

### `parse_hex_str(const char *s)` — Lines 12–25

Converts hex strings like `"0x00ac9503"` to `unsigned long`. Handles optional `0x` prefix. Manual nibble-by-nibble: shift-left-4, OR in digit.

### `parse_maps_table()` — Lines 27–78

Reads `/proc/self/maps` at startup and populates `g_maps_tab[]`. Each line looks like:
```
0045d000-00de2000 r-xp 00000000 08:01 12345  /honeywell/app/YourApp_Main
```

**Step by step:**
1. `open("/proc/self/maps", O_RDONLY)` — raw read, no `fopen()`
2. Read chunks, parse line-by-line manually (no `fgets` — it calls `malloc`)
3. For lines containing `"r-xp"` (executable code regions only):
   - Parse start/end addresses around the `-` separator
   - Find pathname (last token starting with `/`)
   - Extract basename → store in `g_maps_tab[g_maps_n++]`

### `resolve_map_addr(addr, *out_offset)` — Lines 80–91

Linear search through `g_maps_tab[]`. Returns module name + offset:
- `0x00ac9503` in range `[0x0045d000, 0x00de2000)` → `"YourApp_Main"`, offset `0x0066c503`
- Not found → `"???"` with offset = raw address

### `is_boot_ptr(void *p)` — Lines 93–96

One-liner: checks if a pointer is inside the 8 KB `g_boot[]` buffer. `free()` uses this to avoid passing bootstrap memory to `real_free()` (which would crash).

### `boot_alloc(size_t total)` — Lines 98–107

Simple **bump allocator** over `g_boot[8192]`:
1. Round up to 8-byte alignment: `total = (total + 7) & ~7` (ARM requires aligned access)
2. If space available → advance `g_boot_off`, return pointer
3. Otherwise → `NULL` (shouldn't happen — `dlsym` needs ~200 bytes)

### `resolve()` — Lines 109–119

**Lazy one-shot** resolver:
```c
void resolve(void) {
    if (real_malloc) return;    // Fast path: already resolved
    if (g_resolving) return;    // Prevent dlsym→calloc→resolve recursion
    g_resolving = 1;
    real_malloc  = dlsym(RTLD_NEXT, "malloc");
    real_free    = dlsym(RTLD_NEXT, "free");
    real_calloc  = dlsym(RTLD_NEXT, "calloc");
    real_realloc = dlsym(RTLD_NEXT, "realloc");
    g_resolving = 0;
}
```

`RTLD_NEXT` = "skip our library, find the *next* implementation" = libc's real allocator.

### `capture_maps_lazy()` — Lines 121–146

Copies `/proc/self/maps` → `/tmp/malloc_track_maps.txt`. Called once on first snapshot.

**Why lazy?** During the constructor, the process isn't fully initialized. By the first snapshot, all shared libraries are loaded and the address space is stable.

---

## 7. File 4: malloc_track_tracking.c — Tracking & Reports

[malloc_track_tracking.c](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/src/malloc_track_tracking.c) — **878 lines**

This is the biggest file. It owns the **data path** from pointer insertion through snapshot reporting.

### Pointer Map Operations (Lines 10–69)

#### `ptr_hash(unsigned long p)` — Lines 10–17
```c
static inline unsigned long ptr_hash(unsigned long p) {
    p >>= 3;             // ARM pointers 8-byte aligned → bottom 3 bits always 0
    p ^= (p >> 16);      // XOR-shift mixing
    p *= 0x45d9f3b;      // Knuth's multiplicative hash constant
    p ^= (p >> 16);      // Final mix
    return p & PTR_MAP_MASK;
}
```

#### `pmap_insert(ptr, caller, sz)` — Lines 19–49

**Linear probing with eviction** (max 4 probes):
1. Hash `ptr` → primary slot
2. Try slots `[idx, idx+1, idx+2, idx+3]`
3. Empty or same pointer → use it
4. All 4 occupied → **evict primary slot** (lost tracking, counted in `evict_count`)

#### `pmap_remove(ptr, *out_caller, *out_sz)` — Lines 51–69

Reverse of insert. Probes up to 4 slots. Returns `1` if found (fills caller/size), `0` if not.

### Backtrace Output Helpers (Lines 71–137)

All use raw `write()` — zero `printf` calls.

| Function | Lines | Purpose | Example |
|----------|-------|---------|---------|
| `bt_write_hex(fd, v)` | 71–81 | Write hex | `0x00ac9503` |
| `bt_write_dec(fd, v)` | 83–91 | Write decimal | `42` |
| `bt_write_frames(fd, bt, n, ...)` | 93–137 | Full BT entry with resolved frames | See below |

Output format from `bt_write_frames`:
```
BT#42 alloc#420000 caller=0x00ac9503 (YourApp_Main+0x0066c503) sz=17 depth=8
  [0] 0x76e12345  libc.so.6+0x00012345
  [1] 0x00ac9503  YourApp_Main+0x0066c503
```

### Backtrace Capture (Lines 139–175)

#### `sample_backtrace(caller, sz)` — Lines 139–156
Called every `cfg_bt_sample_rate` allocations. Captures stack via `backtrace()`, writes to `BT_FILE` with `"BT#"` prefix. Skips if < 3 frames (frames 0–2 are internal).

#### `targeted_backtrace(caller, sz)` — Lines 158–175
Pass 2 deep-trace: captures **every** allocation from the target caller. Higher limit (50K), separate file (`TARGET_BT_FILE`), `"TGT#"` prefix.

### Caller Table Lookup (Lines 177–189)

#### `find_or_add_caller(caller)`
Linear search through `g_tab[]`. O(n) where n ≤ 512 — fast enough inside the mutex. Returns index or -1 if table full.

### Formatted Output Helpers (Lines 191–355)

These create the aligned, human-readable snapshot tables using only `write()`.

| Function | Lines | Purpose | Example |
|----------|-------|---------|---------|
| `fmt_comma(out, val)` | 191–210 | Comma-separated number | `1441824` → `"1,441,824"` |
| `write_ralign(fd, str, len, w)` | 212–221 | Right-align in field | `"ABC"` in w=8 → `"     ABC"` |
| `write_lalign(fd, str, w)` | 223–238 | Left-align, truncate with `..` | For module names |
| `write_rnum(fd, val, w)` | 240–245 | Comma'd number, right-aligned | `"   274,867"` |
| `write_rdelta(fd, val, w)` | 247–257 | Signed delta with +/- | `"+4,506"` |
| `write_dashes(fd, w)` | 259–262 | Write `--` (N/A) | For early snapshots |
| `write_size(fd, bytes, w)` | 264–286 | Bytes → KB/MB | `"1,408 KB"` |
| `write_size_delta(fd, val, w)` | 288–314 | Signed size delta | `"+27 KB"` |
| `write_pct(fd, num, den, w)` | 316–338 | Percentage | `"73%"` |
| `write_avg_sz(fd, bytes, w)` | 340–355 | Average with B/KB unit | `"196 B"` |

### `record_alloc(caller, ptr, sz)` — Lines 357–706

**The main tracking function.** Called from every interceptor via `track_allocation_if_needed()`.

**Core tracking (lines 359–375):**
```c
pthread_mutex_lock(&g_mtx);
g_cnt++;  g_bytes += sz;  g_dump_cnt++;
pmap_insert(ptr, caller, sz);
int idx = find_or_add_caller(caller);
g_tab[idx].alloc_count++;  g_tab[idx].alloc_bytes += sz;
g_tab[idx].live_count++;   g_tab[idx].live_bytes += sz;
```

**Snapshot logic (when `g_dump_cnt >= cfg_dump_interval`):**

1. **Capture `/proc/self/maps`** on first snapshot (line 385)
2. **Read elapsed time** via `clock_gettime(CLOCK_MONOTONIC)` (lines 387–395)
3. **Read VmData** from `/proc/self/status` (lines 397–417) — manual parsing, no `fscanf`
4. **Sort caller table** by delta descending (bubble sort, lines 419–429)
5. **Health check** (lines 460–470, only after snapshot #3):

   | Category | Threshold | Meaning |
   |----------|-----------|---------|
   | `*** LEAK ***` | delta > 100 KB | Definite leak |
   | `* suspect *` | delta > 10 KB | Probable leak |
   | `~ growing ~` | delta > 0, count > 0 | Slow growth |
   | `ok` / `stable` | No growth | Healthy |

6. **Leak rate estimation** (lines 525–550): KB/min, MB/hour, projected time-to-OOM
7. **Dual file output** (lines 457–458): `DUMP_FILE` (append) + `LATEST_FILE` (overwrite)
8. **Per-caller table** (lines 586–633): Up to 40 rows, 12 columns, status flags
9. **Actionable hints** (lines 635–689): addr2line command, deep-trace command, embedded how-to guide (first snapshot only)
10. **Save prev values** (lines 699–702) for next delta

### `record_free(ptr)` — Lines 708–729

```c
pthread_mutex_lock(&g_mtx);
if (pmap_remove(ptr, &caller, &sz)) {
    g_free_cnt++;
    idx = find_or_add_caller(caller);
    g_tab[idx].free_count++;  g_tab[idx].free_bytes += sz;
    g_tab[idx].live_count--;  g_tab[idx].live_bytes -= sz;  // with underflow guard
}
pthread_mutex_unlock(&g_mtx);
```

### `malloc_track_write_final_summary()` — Lines 731–878

Writes the **final verdict** to `/tmp/malloc_track_summary.txt`. Called from the destructor.

1. **Header stats**: duration, snapshots, allocs, frees, BT samples, ptr map occupancy
2. **Sort by `live_bytes` descending** (at exit, absolute bytes matter)
3. **Count significant leakers**: `live_count > 100 AND live_bytes > 1024`
4. **Verdict**: `CLEAN` or `LEAKS DETECTED — N caller(s) hold X KB at exit`
5. **Top leakers table** (up to 20 rows, skip tiny allocations)
6. Resolution instructions + output file reference

---

## 8. Scripts

### build.sh — Updated
[build.sh](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/scripts/build.sh) — **103 lines**

Now compiles **all three** `.c` files together into one shared library:

```bash
$CC --sysroot="$SYSROOT" \
    -mthumb -march=armv7-a -mfloat-abi=hard -mfpu=neon \
    -shared -fPIC -O2 -fno-omit-frame-pointer -funwind-tables -Wall \
    -o "$BIN_DIR/malloc_track.so" \
    "$SRC_DIR/malloc_track.c" \
    "$SRC_DIR/malloc_track_runtime.c" \
    "$SRC_DIR/malloc_track_tracking.c" \
    -ldl -lpthread
```

| Flag | Why |
|------|-----|
| `-shared -fPIC` | Build as shared library for `LD_PRELOAD` |
| `-O2` | Minimize hot-path overhead |
| `-fno-omit-frame-pointer` | Reliable `backtrace()` |
| `-funwind-tables` | ARM `.ARM.exidx` unwind tables |
| `-mthumb -march=armv7-a` | Thumb-2 on ARMv7 (i.MX6) |
| `-mfloat-abi=hard -mfpu=neon` | Hard-float ABI match |
| `-ldl -lpthread` | libdl for `dlsym()`, pthreads for mutex |

### deploy_and_run.sh
[deploy_and_run.sh](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/scripts/deploy_and_run.sh) — **323 lines** (unchanged)

7-step automation: Build → Deploy (SCP) → Activate (LD_PRELOAD) → Wait → Collect → Cleanup → Resolve. Supports `--collect-only`, `--cleanup-only`, `--target ADDR`, `-t MINUTES`.

### resolve_leaks.sh
[resolve_leaks.sh](file:///Users/ranjaykumar/Work_Directory_Personal/Codings/Mallock-Track-tool/scripts/resolve_leaks.sh) — **229 lines** (unchanged)

Converts hex addresses to source lines via `addr2line`. Handles PIE binaries. Three passes: top leakers, BT frames, targeted traces.

### generate_report.sh / generate_report.py
Wrapper + Python report generator → self-contained dark-themed HTML dashboard (Dashboard, Callers, Trends, Backtraces, Raw Logs tabs).

### resolve_lib.sh / resolve_v81.sh
One-off helpers for resolving specific library/panel addresses.

---

## 9. Output Files Reference

| File | Written By | File | When |
|------|-----------|------|------|
| `malloc_track_log.txt` | `record_alloc()` in tracking.c | Every snapshot (append) | Full history |
| `malloc_track_dump.txt` | `record_alloc()` in tracking.c | Every snapshot (overwrite) | Latest only |
| `malloc_track_btrace.txt` | `sample_backtrace()` in tracking.c | Every Nth alloc | Sampled stacks |
| `malloc_track_maps.txt` | `capture_maps_lazy()` in runtime.c | First snapshot | PIE base addr |
| `malloc_track_summary.txt` | `malloc_track_write_final_summary()` in tracking.c | Process exit | **VERDICT** |
| `malloc_track_target_bt.txt` | `targeted_backtrace()` in tracking.c | Every target alloc | Deep-trace |

---

## 10. Key Design Decisions

| Decision | Reason |
|----------|--------|
| **Pure C, no C++** | C++ `new`/STL would re-enter our interceptor → infinite loop |
| **`write()` not `printf()`** | `printf` calls `malloc` internally → re-entrancy crash |
| **Global `g_in`, not `__thread`** | ARM TLS access (`__tls_get_addr`) calls `malloc` → recursion |
| **Static arrays, not dynamic** | Dynamic containers need `malloc` → self-interception loop |
| **Power-of-2 table size** | `& MASK` instead of `% SIZE` (~10x faster) |
| **4 linear probes + eviction** | Simple, cache-friendly, bounded. Evictions counted & flagged |
| **Bubble sort** | ≤512 entries. No allocation needed (vs quicksort's call stack) |
| **Manual hex/decimal conversion** | `sprintf`/`strtol` may call `malloc` internally |
| **Constructor/destructor** | Auto-init before `main()`, auto-summary on exit |
| **4-file split** | Each file has a single responsibility — newcomers follow one path at a time |
| **`extern` globals in header** | Variables defined once in `malloc_track.c`, shared across all translation units |

---




## 11. Application Impact & System Overhead

Because `malloc_track` sits precisely between your application and the Operating System, it fundamentally changes runtime behavior. Here is what happens when you deploy this library against your main application:

### 1. Memory Overhead (RAM Footprint)
Your application will immediately use about **~50 MB** of extra RAM the second it starts.
* **Why**: The tracker uses pre-allocated static arrays to avoid calling `malloc` itself. The `PTR_MAP_SIZE` is fixed to 2,097,152 entries. On a 64-bit system, each entry is 24 bytes (50.3 MB total).
* **The Benefit**: It will **never** exceed this 50 MB footprint. The memory overhead is strictly bounded, meaning the tracking tool won't accidentally leak memory itself.

### 2. CPU and Performance Overhead (Speed)
The tool will cause noticeable, but manageable, performance slowdowns:
* **Thread Contention**: If you have a highly multithreaded application, every single thread is forced to wait to acquire a `pthread_mutex` lock linearly every time it calls `malloc` or `free`. This will slow down heavily parallelized workloads.
* **Micro-Stutters**: Every 500,000 allocations (the `DUMP_INTERVAL`), the tool pauses your entire application to parse data, run a bubble sort, and dump logs to your hard drive. This results in brief latency spikes every few seconds for aggressively allocating apps.
* **Backtracing**: Unwinding the CPU call stack is extremely heavy on the processor. Because `BT_SAMPLE_RATE` is 10,000, your app smartly safely skips this heavy payload 9,999 times out of 10,000 to keep the host alive.

### 3. Disk Space (I/O)
The tool constantly drops files into your `/tmp/` directory.
* The system limits `BT_MAX_SAMPLES` to 5000 records, so the `malloc_track_btrace.txt` file will securely cap out around **~5 MB to 10 MB** and stop growing.
* The continuous log file (`/tmp/malloc_track_log.txt`) appends a snapshot block every 500,000 allocations. If you leave the application running for weeks, this specific text file might grow to hundreds of Megabytes.

### 4. Tracking Accuracy (The "Eviction" Limit)
If your application purposefully holds onto more than **~2.1 Million un-freed pointers** at the exact same moment, the tool's hash map will fill entirely. 
* **It will NOT crash your app.**
* Instead, it simply overwrites and kicks old pointers out of the tracking map (logging an `Evict` metric). You will lose analytical tracking accuracy for those evicted pointers, but your main application will continue functioning completely normally.

> [!WARNING]
> **Production Safety Verdict**: While it is extremely safe and robust for staging, debugging, and targeted long-term profiling, you should generally **NOT** compile or load this into customer-facing Production environments purely due to the `pthread_mutex` global lock and the fixed 50MB static footprint.



## 12. Why do we need to "Ensure we know where the 'real' malloc is"?

The phrase "Ensure we know where the 'real' malloc is" refers to solving the core problem of interception loops.

When you inject this tracking tool into an application, you are telling the Linux operating system: "Whenever the application asks for memory, send them to my custom malloc() function instead of the standard system one."

But there is a catch: Your custom function doesn't actually know how to negotiate with the OS hardware to give out memory. You still need the standard, native C Library (libc) to do the heavy lifting of actually granting memory.

So, your custom malloc must act as a middle-man. To do this, it calls resolve() (and specifically dlsym(RTLD_NEXT, "malloc")) which tells Linux: "Find the original, native malloc function that I just intercepted, and give me a direct line to it so I can use it secretly."

A Real-World Example
Imagine you are at a fast-food restaurant:

The Application: A customer ordering a burger.
The "Real" Malloc (libc): The Cook sitting in the kitchen.
Your malloc_track tool: A Cashier explicitly placed in between them.
Normally, the customer yells their order straight to the Cook. But with malloc_track installed, you force the customer to talk to the Cashier.

When the customer says "I need a burger" (malloc(50)):

The Cashier realizes they don't know how to cook.
(The Resolution Check): The Cashier turns around to "Ensure we know where the real Cook is" (resolve()).
The Hand-off: The Cashier goes to the Cook and says "Make a burger" (real_malloc(50)).
The tracking: The Cook hands the burger to the Cashier. The Cashier writes down "Customer X ordered a burger" in their notebook.
The Return: The Cashier turns around and hands the burger to the Customer.
The customer has no idea they didn't talk directly to the Cook, and you successfully logged the transaction. If you didn't look up where the "Real" malloc was, your custom malloc tool would just endlessly loop calling itself until the application crashed!


