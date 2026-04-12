#ifndef MALLOC_TRACK_INTERNAL_H
#define MALLOC_TRACK_INTERNAL_H

#define _GNU_SOURCE

#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * Shared internal header for the malloc_track interposer.
 *
 * Reading order for newcomers:
 *   1. malloc_track.c           -- entrypoints, globals, lifecycle
 *   2. malloc_track_runtime.c   -- bootstrap allocation, dlsym, maps
 *   3. malloc_track_tracking.c  -- pointer tracking, backtraces, reports
 */

/*
 * ============================================================================
 * GLOBAL TRACKING CONSTANTS
 * ============================================================================
 */

/*
 * DUMP_INTERVAL
 * WHAT: The number of total allocations (malloc/calloc) to wait before taking a stats snapshot.
 * WHERE: Used in `malloc_track_tracking.c` inside `record_alloc()`.
 * UNIT: Count (Number of individual malloc/calloc function calls). NOT time, NOT bytes.
 * WHY 500,000?: Memory allocation in C/C++ is extremely frequent. A smaller number (like 1,000) 
 * would spam the disk with massive I/O overhead and lock up CPU time. A larger number 
 * (like 10 million) might miss smaller transient leaks before a short-lived program exits.
 * 500k provides a good balance, yielding a dump roughly every few seconds in heavy apps.
 * EXAMPLE: If your code loops `char *buf = malloc(1024); free(buf);`, the tracker will wait 
 * until that loop executes exactly 500,000 times before writing the first snapshot to disk.
 */
#define DUMP_INTERVAL 500000

/*
 * MAX_CALLERS
 * WHAT: Maximum number of UNIQUE source code lines/functions requesting memory that we will track.
 * WHERE: Used in `malloc_track_tracking.c` to size the `g_tab` statistics array.
 * UNIT: Count (Number of unique instruction pointers).
 * WHY 512?: Most applications have a bounded number of unique allocation sites (factories, etc.). 
 * 512 is comfortably large enough for most tools. Keeping it relatively small ensures that the 
 * bubble-sort algorithm used during snapshot generation remains extremely fast and doesn't 
 * cause latency spikes in the host application.
 * EXAMPLE: If `main.c` has 10 entirely separate `malloc()` calls written on different lines, 
 * and `utils.c` has 5, you exist at 15/512 slots. Even if a single specific `malloc()` line 
 * allocates randomly 1,000,000 times in a `while` loop, it STILL only consumes 1 slot because 
 * the caller point (the instruction address) is identical for all 1,000,000 calls.
 */
#define MAX_CALLERS 512

/*
 * ============================================================================
 * LOG FILE PATHS
 * ============================================================================
 * WHY /tmp/?: We write all logs to /tmp/ because it is universally globally writable 
 * on Linux/Unix systems. This ensures the tracking tool won't randomly fail due to lack 
 * of directory permissions where the target executable happens to be launched.
 */
#define DUMP_FILE "/tmp/malloc_track_log.txt"       // Appended history of all snapshots
#define LATEST_FILE "/tmp/malloc_track_dump.txt"    // Overwritten with only the most recent dump
#define MAPS_FILE "/tmp/malloc_track_maps.txt"      // Snapshot of /proc/self/maps for address resolution
#define SUMMARY_FILE "/tmp/malloc_track_summary.txt" // Final verdict written natively upon exit

/*
 * ============================================================================
 * BACKTRACE SAMPLING CONSTANTS
 * ============================================================================
 */
#define BT_FILE "/tmp/malloc_track_btrace.txt"

/*
 * BT_SAMPLE_RATE
 * WHAT: How often to capture a full call-stack backtrace (1 out of every X allocations).
 * WHERE: Used in `malloc_track.c` during `track_allocation_if_needed()`.
 * UNIT: Count (Number of allocation calls). Specifically, 1 in every 10,000 allocations.
 * WHY 10000?: Stack unwinding via `backtrace()` is computationally expensive. Running it on 
 * EVERY memory allocation would slow the application down by 100x into an unusable crawl.
 * Sampling 1 in 10,000 gives a statistically significant representation of who is calling 
 * malloc without destroying runtime performance.
 * EXAMPLE: If the program allocates memory 50,000 times, backtraces will only be written 
 * for allocation #10,000, #20,000, #30,000, #40,000, and #50,000.
 */
#define BT_SAMPLE_RATE 10000

/*
 * BT_MAX_SAMPLES
 * WHAT: A hard limit on the total number of random backtraces to write to disk.
 * WHERE: Used in `sample_backtrace()` in `malloc_track_tracking.c`.
 * UNIT: Count (Number of backtraces written to the log file).
 * WHY 5000?: 5,000 text-based backtraces consume roughly 5MB of disk space. This ceiling 
 * acts as a safety valve. Without it, a long-running daemon would eventually fill the 
 * entire /tmp/ partition and crash the server.
 * EXAMPLE: If an application runs for 3 weeks and randomly captures 2 million backtraces, 
 * the tool will simply ignore captures after the early 5,000 limit is breached, capping 
 * the file strictly at 5MB rather than letting it bloat to 2GB.
 */
#define BT_MAX_SAMPLES 5000

/*
 * BT_DEPTH
 * WHAT: Maximum number of frames (functions) to record when walking the call stack.
 * WHERE: Passed to the libc `backtrace()` function.
 * UNIT: Count (Number of stack frames/functions deep).
 * WHY 12?: Deep enough to traverse custom internal application allocator wrappers (like 
 * `MyObjectFactory -> MyMemoryManager -> malloc`) but short enough to avoid traversing 
 * all the way back to `main()` which pointlessly wastes disk I/O and processing time.
 * EXAMPLE: If memory is requested in `main` -> `compute` -> `setup` -> `factory` -> 
 * `custom_alloc` -> `malloc` (6 layers deep), a BT_DEPTH of 12 captures the whole stack,
 * revealing `main` at the bottom. If the stack was 30 layers deep, it would truncate 
 * at the top 12 functions.
 */
#define BT_DEPTH 12

/*
 * TARGET_BT_MAX
 * WHAT: Safety limit for specifically targeted backtraces via `MALLOC_TRACK_TARGET`.
 * WHERE: Used in `targeted_backtrace()`.
 * UNIT: Count (Number of targeted backtraces written to the log file).
 * WHY 50000?: When a user is specifically hunting a single address, they want thorough data. 
 * We allow 10x more samples (50,000) than random sampling to ensure they capture the bug, 
 * while still maintaining a generous safety ceiling against infinite log growth.
 * EXAMPLE: Once `MALLOC_TRACK_TARGET` is enabled, the tool will furiously log all stacks 
 * ONLY for that target until 50,000 logs are dumped, which equates to ~50MB of text.
 */
#define TARGET_BT_FILE "/tmp/malloc_track_target_bt.txt"
#define TARGET_BT_MAX 50000

/*
 * ============================================================================
 * INTERNAL MEMORY MANAGEMENT LIMITS
 * ============================================================================
 */

/*
 * PTR_MAP_SIZE and PTR_MAP_MASK
 * WHAT: The size of the globally maintained hash map tracking active pointers.
 * WHERE: Used for the bounded array `g_pmap` in `malloc_track_tracking.c`.
 * UNIT: Count (Number of array elements/pointers capable of being tracked).
 * WHY (1 << 21)?: `1 << 21` is 2,097,152. This gives the tool the capacity to track up to 
 * ~2.1 million concurrent, unfreed memory allocations at any given instant. This handles 
 * very heavy workloads while consuming a reasonable ~50MB of memory for the tracker itself. 
 * WHY A POWER OF 2?: Choosing a power of two allows us to use bitwise AND (`PTR_MAP_MASK`) 
 * for hashing instead of the modulo `%` operator, which is vastly faster on older CPUs. 
 * (PTR_MAP_MASK is just a bitmask helper for PTR_MAP_SIZE).
 * EXAMPLE: You can `malloc` 100 million times throughout execution, and as long as you 
 * sequentially `free` them, the map remains nearly empty. But if you hold entirely on to 
 * 2.5 million active, unfreed pointers at the exact same moment, this 2.1M table will 
 * fill up. New additions will randomly overwrite ("evict") older untracked pointers.
 */
#define PTR_MAP_SIZE (1 << 21)
#define PTR_MAP_MASK (PTR_MAP_SIZE - 1)

/*
 * MAX_MAP_ENTRIES
 * WHAT: Limit on how many shared libraries (`.so` files) we can track from `/proc/self/maps`.
 * WHERE: Sizing `g_maps_tab`.
 * UNIT: Count (Number of loaded library file segments).
 * WHY 256?: An average Linux process maps libc, ld.so, and perhaps 20-50 other shared 
 * library regions. 256 provides a massive buffer over the expected average case without 
 * deploying a dynamically grown list (which would require dangerous internal malloc calls).
 * EXAMPLE: Running `cat /proc/self/maps` shows all loaded objects (libc, graphics drivers, 
 * the app itself). Each line mapping executable (`r-xp`) space uses 1 slot in this 256 array.
 */
#define MAX_MAP_ENTRIES 256

/*
 * BOOT_BUF_SIZE
 * WHAT: Size of a static fallback byte array used BEFORE the real `malloc` is located.
 * WHERE: Used in `boot_alloc()` inside `malloc_track_runtime.c`.
 * UNIT: Bytes.
 * WHY 8192?: During startup, `dlopen`/`dlsym` internally ask for a few tiny chunks of memory
 * to load libraries. Because we are currently intercepting those calls and haven't fully booted, 
 * we serve them from this buffer. 8192 Bytes (8KB) is mathematically proven to be enough to 
 * satisfy `ld-linux.so` without failing, while taking up negligible static binary space.
 * EXAMPLE: The moment the OS starts the app, it calls `malloc(80)`. We answer instantly using
 * 80 bytes belonging to this 8192 byte static backup array, keeping the app alive until we 
 * use `dlsym` to hook the real allocator.
 */
#define BOOT_BUF_SIZE 8192

typedef struct {
  unsigned long ptr;
  unsigned long caller;
  unsigned long size;
} ptr_entry_t;

typedef struct {
  unsigned long caller;
  unsigned long alloc_count;
  unsigned long alloc_bytes;
  unsigned long free_count;
  unsigned long free_bytes;
  unsigned long live_count;
  unsigned long live_bytes;
  unsigned long prev_live_count;
  unsigned long prev_live_bytes;
  unsigned long evict_count;
} entry_t;

typedef struct {
  unsigned long start;
  unsigned long end;
  char name[80];
} map_entry_t;

extern unsigned long cfg_dump_interval;
extern unsigned long cfg_bt_sample_rate;
extern int cfg_bt_depth;
extern unsigned long cfg_oom_ceiling_kb;

extern ptr_entry_t g_pmap[PTR_MAP_SIZE];
extern unsigned long g_pmap_used;
extern unsigned long g_pmap_collisions;

extern entry_t g_tab[MAX_CALLERS];
extern int g_n;

extern unsigned long g_cnt;
extern unsigned long g_free_cnt;
extern unsigned long g_bytes;
extern unsigned long g_dump_cnt;
extern unsigned long g_snap_num;
extern unsigned long g_start_sec;
extern pthread_mutex_t g_mtx;

extern void *(*real_malloc)(size_t);
extern void (*real_free)(void *);
extern void *(*real_calloc)(size_t, size_t);
extern void *(*real_realloc)(void *, size_t);

extern unsigned long g_bt_samples;
extern unsigned long g_target_caller;
extern unsigned long g_target_bt_count;

extern map_entry_t g_maps_tab[MAX_MAP_ENTRIES];
extern int g_maps_n;

extern volatile int g_in;
extern char g_boot[BOOT_BUF_SIZE];
extern volatile size_t g_boot_off;
extern volatile int g_resolving;
extern volatile int g_maps_done;

unsigned long parse_hex_str(const char *s);
void parse_maps_table(void);
const char *resolve_map_addr(unsigned long addr, unsigned long *out_offset);
int is_boot_ptr(void *p);
void *boot_alloc(size_t total);
void resolve(void);
void capture_maps_lazy(void);

void sample_backtrace(unsigned long caller, size_t sz);
void targeted_backtrace(unsigned long caller, size_t sz);
void record_alloc(unsigned long caller, unsigned long ptr, size_t sz);
void record_free(unsigned long ptr);
void malloc_track_write_final_summary(void);

#endif