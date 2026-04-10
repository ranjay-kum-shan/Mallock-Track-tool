/*
 * malloc_track.c v11 -- LD_PRELOAD malloc/free tracker for ARM Eagle_Main.
 *
 * =====================================================================
 * HOW THIS TOOL WORKS (BEGINNER'S GUIDE)
 * =====================================================================
 *
 * WHAT IS A MEMORY LEAK?
 *   When your program calls malloc() or "new" to get memory, it MUST
 *   call free() or "delete" when done. If it forgets, that memory is
 *   "leaked" -- still reserved but never returned. Over hours/days the
 *   process eats more and more RAM until it crashes (OOM = Out Of Memory).
 *
 * WHAT DOES THIS TOOL DO?
 *   It sits between your program and the C library. Every time your
 *   program calls malloc(), this tool records WHO asked for memory
 *   (the "caller address") and HOW MUCH. When free() is called, it
 *   credits the returned memory back to that caller. By comparing
 *   snapshots over time, callers whose memory keeps GROWING and never
 *   shrinks are your leakers.
 *
 * HOW IS IT LOADED?
 *   Linux has a feature called LD_PRELOAD: you can tell the dynamic
 *   linker to load a shared library (.so) BEFORE the C library. Since
 *   our .so defines malloc/free/new, the linker uses OURS instead of
 *   the real ones. Our versions do the tracking, then call the REAL
 *   malloc/free underneath (via dlsym(RTLD_NEXT, ...)).
 *
 * KEY DATA STRUCTURES:
 *   1. POINTER MAP (g_pmap): A big hash table with 2 million slots.
 *      For every live (not-yet-freed) pointer, it stores:
 *        { pointer_address, who_allocated_it, how_many_bytes }
 *      When free() is called, we look up the pointer here to find
 *      the original caller, so we credit the free to the right place.
 *
 *   2. CALLER TABLE (g_tab): A small table (512 rows max). One row
 *      per unique "caller address" (the code location that called
 *      malloc/new). Each row tracks:
 *        - live_count/live_bytes: how much memory this caller holds NOW
 *        - prev_live_*: what it held at the LAST snapshot (for delta calc)
 *        - alloc_count/free_count: cumulative totals
 *      Rows are sorted by delta (change since last snapshot) so the
 *      biggest leaker always appears first.
 *
 *   3. BACKTRACE SAMPLES: Every Nth allocation, we call backtrace() to
 *      capture the full call stack (8-12 frames deep). This lets you
 *      trace a leaking caller address back through the chain of function
 *      calls to find the real source of the leak.
 *
 * WHY IS IT WRITTEN IN C (NOT C++)?
 *   If we wrote this in C++, our own constructors and STL containers
 *   would call "operator new" which we're intercepting -- creating an
 *   infinite loop! Pure C avoids this entirely.
 *
 * WHY RAW write() INSTEAD OF printf()?
 *   printf() internally calls malloc() to manage its buffers. If our
 *   malloc() calls printf() which calls malloc()... that's infinite
 *   recursion -> stack overflow -> crash. Raw write() is a direct
 *   system call that needs zero memory allocation.
 *
 * =====================================================================
 * VERSION HISTORY
 * =====================================================================
 *
 * v7: counted total allocs per caller but NOT frees -- showed allocation
 *     velocity, not actual leaks. All top callers turned out to be
 *     high-throughput allocators whose memory IS freed by the framework.
 *
 * v8 KEY CHANGE: tracks NET LIVE allocations per caller.
 *   - Hash table maps (ptr -> caller, size) for every live allocation
 *   - On free: lookup ptr, credit the free back to the original caller
 *   - Per-caller table now has: live_count, live_bytes (net, not cumulative)
 *   - Delta of live_bytes between snapshots = true leak signal
 *   - Sorted by delta_live_bytes descending (biggest leakers first)
 *   - Hash table is fixed size with linear probing; collisions evict old
 *     entries (some tracking loss, but keeps memory bounded)
 *
 * v9 KEY CHANGE: backtrace sampling for deep caller identification.
 *   - Every BT_SAMPLE_RATE allocations, capture an 8-frame backtrace
 *     using glibc backtrace() which walks .ARM.exidx unwind tables.
 *   - Writes sampled backtraces to /tmp/malloc_track_btrace.txt
 *
 * v10 KEY CHANGES: targeted deep-trace + address resolution.
 *   - TARGETED MODE: set env MALLOC_TRACK_TARGET=0xNNNNNNNN to capture
 *     a full backtrace for EVERY allocation from that specific caller.
 *     Writes to /tmp/malloc_track_target_bt.txt
 *   - PTR_MAP doubled to 2M entries (reduced eviction at high occupancy).
 *   - BT_MAX_SAMPLES raised to 5000 (sampling continues entire run).
 *   - Maps-based module name + offset in backtrace output.
 *   - Dump output includes addr2line hint for top leaker.
 *   - Per-caller eviction counter to flag false positives.
 *
 * v11 KEY CHANGES: team-friendly output + runtime config + exit summary.
 *   - HEALTH CHECK summary in each snapshot (leak/suspect/growing/stable).
 *   - ESTIMATED LEAK RATE: KB/min, MB/hour, projected time-to-OOM.
 *   - HOW TO INVESTIGATE guide embedded in first snapshot.
 *   - DESTRUCTOR: prints final leak verdict on process exit.
 *   - RUNTIME CONFIGURATION via environment variables (no recompile):
 *       MALLOC_TRACK_INTERVAL    -- allocs between snapshots (default 500000)
 *       MALLOC_TRACK_SAMPLE_RATE -- BT sample every Nth call (default 10000)
 *       MALLOC_TRACK_BT_DEPTH    -- backtrace frame depth (default 12)
 *       MALLOC_TRACK_TARGET      -- caller address for deep-trace mode
 *
 * =====================================================================
 * TWO-PASS WORKFLOW
 * =====================================================================
 *   Pass 1 (discovery): run with no env vars. Examine dump for suspects.
 *   Pass 2 (deep-trace): MALLOC_TRACK_TARGET=0x<suspect> to capture
 *     every backtrace for that caller. Resolve with addr2line.
 *
 * BUILD (must be C, not C++):
 *   arm-fslc-linux-gnueabi-gcc --sysroot=<sysroot> -shared -fPIC -O2 \
 *       -funwind-tables -o malloc_track.so malloc_track.c -ldl -lpthread
 */

/* =====================================================================
 * SECTION 1: INCLUDES
 * =====================================================================
 * _GNU_SOURCE is needed to make RTLD_NEXT visible. RTLD_NEXT tells
 * dlsym() to find the "next" implementation of a function (i.e., the
 * REAL malloc from libc, not our interceptor).
 */
#define _GNU_SOURCE
#include <dlfcn.h>       /* dlsym(), RTLD_NEXT -- find the real malloc/free      */
#include <string.h>      /* memset(), memcpy(), strlen(), strstr(), strchr()      */
#include <pthread.h>     /* pthread_mutex_t -- thread safety for shared tables    */
#include <unistd.h>      /* write(), read(), close() -- raw I/O (no malloc!)     */
#include <fcntl.h>       /* open(), O_WRONLY, O_CREAT, etc. -- file open flags   */
#include <time.h>        /* clock_gettime() -- measure elapsed time              */
#include <execinfo.h>    /* backtrace() -- capture call stack frames on ARM      */

/* =====================================================================
 * SECTION 2: CONFIGURATION CONSTANTS
 * =====================================================================
 * These #defines set the DEFAULT values. Most can be overridden at
 * runtime via environment variables (parsed in malloc_track_init).
 */

/*
 * DUMP_INTERVAL: How many malloc() calls between each snapshot.
 *   Example: 500000 means "take a snapshot every 500K allocations".
 *   Lower = more frequent snapshots (more data, slightly more overhead).
 *   Override at runtime: MALLOC_TRACK_INTERVAL=100000
 */
#define DUMP_INTERVAL  500000

/*
 * MAX_CALLERS: Maximum unique caller addresses we can track.
 *   A "caller" is a specific code location that called malloc/new.
 *   512 is more than enough -- most programs have <100 unique callers.
 *   If this fills up, new callers are silently dropped (not a problem).
 */
#define MAX_CALLERS    512

/*
 * Output file paths -- all written to /tmp/ on the target panel.
 *   DUMP_FILE:    Append-only log of ALL snapshots (full history)
 *   LATEST_FILE:  Overwritten each snapshot (just the latest -- quick check)
 *   MAPS_FILE:    Copy of /proc/self/maps (needed for PIE address resolution)
 *   SUMMARY_FILE: Final verdict written when the process exits
 */
#define DUMP_FILE      "/tmp/malloc_track_log.txt"
#define LATEST_FILE    "/tmp/malloc_track_dump.txt"
#define MAPS_FILE      "/tmp/malloc_track_maps.txt"
#define SUMMARY_FILE   "/tmp/malloc_track_summary.txt"

/*
 * Backtrace sampling configuration (v9+):
 *   BT_FILE:        Where sampled backtraces are written
 *   BT_SAMPLE_RATE: Capture a backtrace every Nth malloc call (10000 = 0.01%)
 *                   Override: MALLOC_TRACK_SAMPLE_RATE=5000
 *   BT_MAX_SAMPLES: Stop sampling after this many (prevents huge files)
 *   BT_DEPTH:       How many stack frames to capture per backtrace (4-32)
 *                   Override: MALLOC_TRACK_BT_DEPTH=16
 */
#define BT_FILE        "/tmp/malloc_track_btrace.txt"
#define BT_SAMPLE_RATE 10000
#define BT_MAX_SAMPLES 5000
#define BT_DEPTH       12

/*
 * Targeted deep-trace configuration (v10+):
 * In Pass 2, you set MALLOC_TRACK_TARGET=0x<suspect_address>.
 * This captures a full backtrace for EVERY allocation from that caller
 * (not just sampled), giving you the complete call chain.
 *   TARGET_BT_FILE: Output file for targeted backtraces
 *   TARGET_BT_MAX:  Max captures (50K is enough to see patterns)
 */
#define TARGET_BT_FILE "/tmp/malloc_track_target_bt.txt"
#define TARGET_BT_MAX  50000

/*
 * v11: Runtime-configurable settings.
 * These are the actual variables used at runtime. They start with the
 * #define defaults above, but can be overridden by env vars in the
 * constructor (malloc_track_init).
 */
static unsigned long cfg_dump_interval = DUMP_INTERVAL;
static unsigned long cfg_bt_sample_rate = BT_SAMPLE_RATE;
static int           cfg_bt_depth = BT_DEPTH;
static unsigned long cfg_oom_ceiling_kb = 512 * 1024;  /* 512 MB default OOM ceiling */

/* =====================================================================
 * SECTION 3: POINTER MAP (the big hash table)
 * =====================================================================
 *
 * Think of this as a giant lookup table:
 *   Given a pointer (memory address), tell me WHO allocated it and HOW BIG.
 *
 * WHY DO WE NEED THIS?
 *   When free(ptr) is called, we only know the pointer being freed.
 *   But we need to know WHICH CALLER originally allocated it, so we
 *   can decrement that caller's live_count/live_bytes.
 *
 * HOW IT WORKS:
 *   - Hash the pointer to get a table index (like a locker number)
 *   - Store {ptr, caller, size} in that slot
 *   - On free: hash the ptr, find the slot, read caller/size, clear slot
 *   - If two pointers hash to the same slot (collision), we try up to
 *     4 neighboring slots (linear probing). If all 4 are taken, we
 *     evict the oldest one (losing its tracking -- counted as "eviction").
 *
 * SIZE: 2M entries * 12 bytes each = ~24 MB. This is a lot but the
 *   Eagle panel has enough RAM. At 700K live allocations (observed),
 *   occupancy is only 35%, keeping collisions low.
 *
 * MUST be a power of 2 so we can use bitwise AND instead of modulo (faster).
 */
#define PTR_MAP_SIZE   (1 << 21)   /* 2^21 = 2,097,152 entries (~24 MB) */
#define PTR_MAP_MASK   (PTR_MAP_SIZE - 1)  /* Bitmask for fast modulo: idx & MASK */

/*
 * ptr_entry_t: One slot in the pointer map.
 *   ptr    = the allocated pointer (0 means this slot is empty/available)
 *   caller = the code address that called malloc/new for this pointer
 *   size   = how many bytes were allocated
 */
typedef struct {
    unsigned long ptr;
    unsigned long caller;
    unsigned long size;
} ptr_entry_t;

/* The actual hash table -- 2M entries, all zeroed at program start */
static ptr_entry_t g_pmap[PTR_MAP_SIZE];

/* How many slots are currently occupied (for monitoring occupancy %) */
static unsigned long g_pmap_used = 0;

/* How many times we had to evict an entry due to collision (ideally 0) */
static unsigned long g_pmap_collisions = 0;

/* =====================================================================
 * SECTION 4: CALLER TABLE (per-caller statistics)
 * =====================================================================
 *
 * This table has one row per unique "caller address". A caller address
 * is the instruction address that called malloc/new -- i.e., the
 * __builtin_return_address(0) captured at the point of allocation.
 *
 * For example, if function JSONStats::setCallbacks() at address 0x00ac9503
 * calls "new objectStructure()", then 0x00ac9503 is the caller.
 *
 * Each row tracks:
 *   - alloc_count / alloc_bytes: TOTAL allocations ever made (cumulative)
 *   - free_count / free_bytes:   TOTAL frees attributed back (cumulative)
 *   - live_count / live_bytes:   NET right now (allocs - frees)
 *   - prev_live_*:               Values at the LAST snapshot (for delta)
 *   - evict_count:               How many ptr_map evictions hit this caller
 *                                (high evict = unreliable live_count)
 *
 *   The DELTA (live_bytes - prev_live_bytes) is the KEY LEAK SIGNAL:
 *   - Positive delta every snapshot = LEAK (memory keeps growing)
 *   - Zero delta = STABLE (allocs match frees)
 *   - Negative delta = memory is being FREED (cleanup in progress)
 */
typedef struct {
    unsigned long caller;          /* Code address that called malloc/new       */
    unsigned long alloc_count;     /* Total allocations by this caller (ever)   */
    unsigned long alloc_bytes;     /* Total bytes allocated (ever)              */
    unsigned long free_count;      /* Total frees credited (ever)               */
    unsigned long free_bytes;      /* Total bytes freed (ever)                  */
    unsigned long live_count;      /* Currently alive: alloc_count - free_count */
    unsigned long live_bytes;      /* Currently held:  alloc_bytes - free_bytes */
    unsigned long prev_live_count; /* live_count at last snapshot (for delta)   */
    unsigned long prev_live_bytes; /* live_bytes at last snapshot (for delta)   */
    unsigned long evict_count;     /* Ptr map evictions for this caller         */
} entry_t;

/* The caller table -- up to 512 unique callers */
static entry_t g_tab[MAX_CALLERS];

/* How many callers are currently in the table (0 to MAX_CALLERS) */
static int g_n = 0;

/* =====================================================================
 * SECTION 5: GLOBAL STATE VARIABLES
 * =====================================================================
 */

/* g_cnt: Total number of malloc/new calls seen (ever, across all callers) */
static unsigned long g_cnt = 0;

/* g_free_cnt: Total number of free/delete calls we successfully tracked
 *   (i.e., found the original caller in the pointer map) */
static unsigned long g_free_cnt = 0;

/* g_bytes: Total bytes allocated (cumulative, for general stats) */
static unsigned long g_bytes = 0;

/* g_dump_cnt: Counter that resets every cfg_dump_interval.
 *   When it reaches cfg_dump_interval, we write a snapshot and reset to 0. */
static unsigned long g_dump_cnt = 0;

/* g_snap_num: Which snapshot number we're on (1, 2, 3, ...) */
static unsigned long g_snap_num = 0;

/* g_start_sec: Timestamp (seconds) when tracking started.
 *   Used to calculate elapsed time in snapshots. Set on first snapshot. */
static unsigned long g_start_sec = 0;

/*
 * g_mtx: Mutex (lock) to protect all shared data from concurrent access.
 *   Eagle_Main is multi-threaded, so multiple threads can call malloc/free
 *   simultaneously. Without this lock, two threads could corrupt our tables.
 *   PTHREAD_MUTEX_INITIALIZER = pre-initialized, no malloc needed.
 */
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

/* =====================================================================
 * SECTION 6: FUNCTION POINTERS TO THE REAL malloc/free/etc.
 * =====================================================================
 * These start as NULL. On first use, resolve() fills them in using
 * dlsym(RTLD_NEXT, "malloc"), which finds libc's actual malloc.
 * After that, we call real_malloc(size) to do the actual allocation,
 * and our wrapper just does tracking around it.
 */
static void *(*real_malloc)(size_t) = NULL;
static void (*real_free)(void *) = NULL;
static void *(*real_calloc)(size_t, size_t) = NULL;
static void *(*real_realloc)(void *, size_t) = NULL;

/* =====================================================================
 * SECTION 7: BACKTRACE STATE
 * =====================================================================
 */

/* How many backtrace samples we've captured so far (capped at BT_MAX_SAMPLES) */
static unsigned long g_bt_samples = 0;

/* v10: Targeted deep-trace -- active when MALLOC_TRACK_TARGET is set.
 *   g_target_caller:   The specific caller address to deep-trace (0 = disabled)
 *   g_target_bt_count: How many targeted backtraces captured so far */
static unsigned long g_target_caller = 0;
static unsigned long g_target_bt_count = 0;

/* =====================================================================
 * SECTION 8: MEMORY MAP TABLE
 * =====================================================================
 * Parsed from /proc/self/maps at startup. Maps runtime addresses to
 * module names (e.g., "Eagle_Main", "libc.so.6"). Used to annotate
 * backtrace frames with human-readable module+offset info.
 *
 * WHY IS THIS NEEDED?
 *   A backtrace gives raw addresses like 0x00ac9503. Without the maps
 *   table, you can't tell if that's in Eagle_Main, libc, or libpthread.
 *   With it, you see: "Eagle_Main+0x0066c503" -- much more useful.
 */
#define MAX_MAP_ENTRIES 256
typedef struct {
    unsigned long start;   /* Start address of this memory region  */
    unsigned long end;     /* End address of this memory region    */
    char name[80];         /* Module name (e.g., "Eagle_Main")     */
} map_entry_t;

static map_entry_t g_maps_tab[MAX_MAP_ENTRIES];
static int g_maps_n = 0;  /* How many map entries we parsed */

/* =====================================================================
 * SECTION 9: RE-ENTRANCY GUARD AND BOOTSTRAP
 * =====================================================================
 */

/*
 * g_in: Re-entrancy guard.
 *
 * PROBLEM: Our malloc() interceptor calls record_alloc(), which does
 * various work. If any of that work somehow calls malloc() again, we'd
 * re-enter our interceptor -> infinite loop -> crash.
 *
 * SOLUTION: Before doing tracking work, set g_in = 1. If malloc() is
 * called while g_in == 1, skip tracking and just call real_malloc directly.
 *
 * WHY NOT __thread (thread-local)?
 *   On ARM, accessing TLS (thread-local storage) calls __tls_get_addr,
 *   which internally calls malloc -> infinite recursion -> stack overflow.
 *   A plain global variable is safe: on single-core ARM, the worst case
 *   is occasionally missing a few records (acceptable trade-off).
 */
static volatile int g_in = 0;

/*
 * g_boot / g_boot_off: Bootstrap buffer for early allocations.
 *
 * PROBLEM: When our .so is first loaded, dlsym() needs to be called to
 * find the REAL malloc/free. But dlsym() internally calls calloc() and
 * malloc()! We can't call the real malloc yet because we haven't found it.
 *
 * SOLUTION: Use a small static buffer (8 KB) for these early allocations.
 * boot_alloc() hands out chunks from this buffer. Once dlsym() completes
 * and we have real_malloc, all subsequent calls use the real one.
 *
 * free() checks is_boot_ptr() to avoid trying to free bootstrap memory.
 */
static char g_boot[8192];
static volatile size_t g_boot_off = 0;  /* Next available offset in g_boot */

/*
 * g_resolving: Guard against resolve() -> dlsym() -> calloc() -> resolve()
 * recursion. If resolve() is already in progress, don't re-enter it.
 */
static volatile int g_resolving = 0;


/* =====================================================================
 * SECTION 10: UTILITY FUNCTIONS
 * ===================================================================== */

/*
 * parse_hex_str() -- Convert a hex string like "0x00ac9503" to a number.
 *
 * Used to parse environment variables (MALLOC_TRACK_TARGET) and
 * /proc/self/maps addresses. Handles with or without "0x" prefix.
 *
 * Example: "0x00ac9503" -> returns 0x00ac9503 (11310339 decimal)
 *
 * @param s  The hex string to parse (NULL-safe)
 * @return   The parsed unsigned long value, or 0 on error
 */
static unsigned long parse_hex_str(const char *s)
{
    unsigned long r = 0;
    if (!s) return 0;
    /* Skip "0x" or "0X" prefix if present */
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    /* Process each hex digit: shift left 4 bits and OR in the new digit */
    while (*s) {
        int c = *s++;
        if (c >= '0' && c <= '9')      r = (r << 4) | (unsigned long)(c - '0');
        else if (c >= 'a' && c <= 'f') r = (r << 4) | (unsigned long)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') r = (r << 4) | (unsigned long)(c - 'A' + 10);
        else break;  /* Stop at first non-hex character */
    }
    return r;
}

/*
 * parse_maps_table() -- Read /proc/self/maps and build a lookup table.
 *
 * /proc/self/maps is a Linux pseudo-file that shows all memory regions
 * mapped into the current process. Each line looks like:
 *   0045d000-00de2000 r-xp 00000000 08:01 12345  /honeywell/app/Eagle_Main
 *
 * We only care about "r-xp" regions (readable + executable = code).
 * For each one, we store: start address, end address, and the module
 * name (basename of the path, e.g., "Eagle_Main" or "libc.so.6").
 *
 * This is called once at startup. Later, resolve_map_addr() uses
 * this table to convert any runtime address to "module+offset" form.
 */
static void parse_maps_table(void)
{
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return;
    char buf[8192];
    ssize_t n;
    char linebuf[512];
    int lpos = 0;
    g_maps_n = 0;

    /* Read the file in chunks (it can be large for complex processes) */
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        ssize_t i;
        for (i = 0; i < n && g_maps_n < MAX_MAP_ENTRIES; i++) {
            if (buf[i] == '\n' || lpos >= (int)sizeof(linebuf) - 1) {
                linebuf[lpos] = 0;

                /* Only process lines with "r-xp" (executable code regions) */
                if (lpos > 20 && strstr(linebuf, "r-xp")) {
                    /* Parse the start address (before the dash) */
                    unsigned long start = parse_hex_str(linebuf);
                    /* Parse the end address (after the dash) */
                    char *dash = strchr(linebuf, '-');
                    unsigned long end = dash ? parse_hex_str(dash + 1) : 0;

                    /* Find the pathname (last token starting with '/') */
                    char *name = NULL;
                    char *p = linebuf + lpos - 1;
                    while (p > linebuf && *p != ' ' && *p != '\t') p--;
                    if (p > linebuf && *(p+1) == '/') name = p + 1;

                    if (start && end && name) {
                        g_maps_tab[g_maps_n].start = start;
                        g_maps_tab[g_maps_n].end = end;

                        /* Extract just the filename (after last '/') */
                        char *slash = name;
                        char *s;
                        for (s = name; *s; s++) { if (*s == '/') slash = s + 1; }

                        /* Copy the basename into our table */
                        int nlen = 0;
                        for (s = slash; *s && nlen < 79; s++) {
                            g_maps_tab[g_maps_n].name[nlen++] = *s;
                        }
                        g_maps_tab[g_maps_n].name[nlen] = 0;
                        g_maps_n++;
                    }
                }
                lpos = 0;  /* Reset line buffer for next line */
            } else {
                linebuf[lpos++] = buf[i];
            }
        }
    }
    close(fd);
}

/*
 * resolve_map_addr() -- Given a runtime address, find its module and offset.
 *
 * Example: address 0x00ac9503 might be in the range [0x0045d000, 0x00de2000)
 *   which belongs to "Eagle_Main". The offset would be:
 *   0x00ac9503 - 0x0045d000 = 0x0066c503
 *   So this returns "Eagle_Main" with *out_offset = 0x0066c503.
 *
 * This is used in backtrace output to show human-readable info like:
 *   "Eagle_Main+0x0066c503" instead of just "0x00ac9503".
 *
 * @param addr        The runtime address to look up
 * @param out_offset  Output: the offset within the module (addr - module_start)
 * @return            Module name (e.g., "Eagle_Main"), or "???" if not found
 */
static const char* resolve_map_addr(unsigned long addr, unsigned long *out_offset)
{
    int i;
    for (i = 0; i < g_maps_n; i++) {
        if (addr >= g_maps_tab[i].start && addr < g_maps_tab[i].end) {
            *out_offset = addr - g_maps_tab[i].start;
            return g_maps_tab[i].name;
        }
    }
    /* Address not found in any mapped region */
    *out_offset = addr;
    return "???";
}


/* =====================================================================
 * SECTION 11: CONSTRUCTOR -- runs automatically when .so is loaded
 * =====================================================================
 *
 * __attribute__((constructor)) tells the compiler/linker:
 *   "Call this function AUTOMATICALLY when the shared library is loaded,
 *    BEFORE any user code runs."
 *
 * We use this to:
 *   1. Read environment variables to configure runtime settings
 *   2. Parse /proc/self/maps for address resolution
 *   3. Initialize the targeted backtrace file (if target mode)
 */
__attribute__((constructor))
static void malloc_track_init(void)
{
    /*
     * Parse MALLOC_TRACK_INTERVAL from environment.
     * This controls how many allocs between snapshots.
     * Lower value = more frequent snapshots (more detail).
     * Minimum 10000 to avoid excessive I/O.
     */
    const char *env_interval = getenv("MALLOC_TRACK_INTERVAL");
    if (env_interval) {
        unsigned long v = 0;
        const char *p = env_interval;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
        if (v >= 10000) cfg_dump_interval = v;
    }

    /*
     * Parse MALLOC_TRACK_SAMPLE_RATE from environment.
     * This controls how often we capture a backtrace sample.
     * Lower value = more samples (more detail, slightly more overhead).
     * Minimum 100 to avoid flooding the BT file.
     */
    const char *env_rate = getenv("MALLOC_TRACK_SAMPLE_RATE");
    if (env_rate) {
        unsigned long v = 0;
        const char *p = env_rate;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
        if (v >= 100) cfg_bt_sample_rate = v;
    }

    /*
     * Parse MALLOC_TRACK_BT_DEPTH from environment.
     * How many stack frames to capture per backtrace.
     * Deeper = more context but slightly slower.
     * Range: 4 to 32 (BT_DEPTH is the hard max array size).
     */
    const char *env_depth = getenv("MALLOC_TRACK_BT_DEPTH");
    if (env_depth) {
        int v = 0;
        const char *p = env_depth;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
        if (v >= 4 && v <= 32) cfg_bt_depth = v;
    }

    /*
     * Parse MALLOC_TRACK_OOM_CEILING_KB from environment.
     * Used to estimate "time to OOM" in the leak rate calculation.
     * Default = 512 MB (524288 KB).
     */
    const char *env_ceiling = getenv("MALLOC_TRACK_OOM_CEILING_KB");
    if (env_ceiling) {
        unsigned long v = 0;
        const char *p = env_ceiling;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
        if (v > 0) cfg_oom_ceiling_kb = v;
    }

    /*
     * Parse MALLOC_TRACK_TARGET from environment.
     * If set to a caller address (e.g., "0x00ac9503"), enables Pass 2
     * targeted deep-trace mode: captures a backtrace for EVERY allocation
     * from that caller, not just sampled ones.
     */
    const char *tgt = getenv("MALLOC_TRACK_TARGET");
    if (tgt) {
        g_target_caller = parse_hex_str(tgt);
    }

    /* Parse /proc/self/maps so we can resolve addresses to module names */
    parse_maps_table();

    /* If targeted mode, create/truncate the target BT file with a header */
    if (g_target_caller) {
        int fd = open(TARGET_BT_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            const char *hdr = "=== TARGETED BACKTRACE MODE ===\nTarget caller: ";
            (void)write(fd, hdr, strlen(hdr));
            /* Write the target address as hex (manual conversion, no printf) */
            char hb[12] = "0x00000000";
            unsigned long v = g_target_caller;
            int hi;
            for (hi = 9; hi >= 2; hi--) {
                int d = v & 0xF;
                hb[hi] = d < 10 ? '0' + d : 'a' + d - 10;
                v >>= 4;
            }
            (void)write(fd, hb, 10);
            (void)write(fd, "\n\n", 2);
            close(fd);
        }
    }
}


/* =====================================================================
 * SECTION 12: BOOTSTRAP HELPERS
 * ===================================================================== */

/*
 * is_boot_ptr() -- Check if a pointer was allocated from our bootstrap buffer.
 *
 * free() needs this to avoid calling real_free() on bootstrap memory,
 * which would crash because the real allocator didn't allocate it.
 *
 * @param p  Pointer to check
 * @return   1 if the pointer is inside g_boot[], 0 otherwise
 */
static int is_boot_ptr(void *p)
{
    return (char *)p >= g_boot && (char *)p < g_boot + sizeof(g_boot);
}

/*
 * boot_alloc() -- Allocate memory from the static bootstrap buffer.
 *
 * Used only during early startup when dlsym() calls calloc/malloc
 * before we've resolved the real implementations. Returns aligned
 * pointers from the 8KB g_boot[] buffer.
 *
 * @param total  Number of bytes requested
 * @return       Pointer to allocated memory, or NULL if buffer is full
 */
static void *boot_alloc(size_t total)
{
    size_t off = g_boot_off;
    /* Round up to 8-byte alignment (ARM requires aligned access) */
    total = (total + 7) & ~(size_t)7;
    if (off + total <= sizeof(g_boot)) {
        g_boot_off = off + total;
        return g_boot + off;
    }
    return NULL;  /* Bootstrap buffer exhausted -- shouldn't happen (8KB is plenty) */
}

/*
 * resolve() -- Find the REAL malloc/free/calloc/realloc from libc.
 *
 * Uses dlsym(RTLD_NEXT, "malloc") to find the NEXT implementation
 * of malloc in the library loading order. Since our .so was loaded
 * first (via LD_PRELOAD), RTLD_NEXT skips us and finds libc's version.
 *
 * Called once (lazily). After that, real_malloc etc. are non-NULL
 * and this function returns immediately.
 *
 * The g_resolving guard prevents recursion:
 *   resolve() -> dlsym() -> calloc() -> our calloc() -> resolve() -> ...
 * If g_resolving is 1, our calloc() uses boot_alloc() instead.
 */
static void resolve(void)
{
    if (real_malloc) return;    /* Already resolved -- fast path */
    if (g_resolving) return;    /* Prevent recursion from dlsym->calloc->resolve */
    g_resolving = 1;
    real_malloc  = dlsym(RTLD_NEXT, "malloc");
    real_free    = dlsym(RTLD_NEXT, "free");
    real_calloc  = dlsym(RTLD_NEXT, "calloc");
    real_realloc = dlsym(RTLD_NEXT, "realloc");
    g_resolving = 0;
}


/* =====================================================================
 * SECTION 13: MAPS FILE CAPTURE
 * ===================================================================== */

/* Flag to ensure we capture maps only once (first snapshot) */
static volatile int g_maps_done = 0;

/*
 * capture_maps_lazy() -- Save a copy of /proc/self/maps to a file.
 *
 * Called once (on first snapshot). The maps file is essential for
 * address resolution later: it tells you the PIE base address of
 * Eagle_Main, which you need to subtract before using addr2line.
 *
 * WHY "LAZY"?
 *   We can't do this in the constructor because the process isn't
 *   fully initialized yet. By the first snapshot, all libraries are
 *   loaded and the maps are stable.
 */
static void capture_maps_lazy(void)
{
    if (g_maps_done) return;  /* Already captured */
    g_maps_done = 1;

    /* Read /proc/self/maps and write it to MAPS_FILE */
    int src = open("/proc/self/maps", O_RDONLY);
    if (src < 0) return;
    int dst = open(MAPS_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dst < 0) { close(src); return; }
    char buf[1024];
    ssize_t n;
    while ((n = read(src, buf, sizeof(buf))) > 0)
        (void)write(dst, buf, n);
    close(dst);
    close(src);
}


/* =====================================================================
 * SECTION 14: POINTER MAP OPERATIONS (hash table)
 * ===================================================================== */

/*
 * ptr_hash() -- Hash a pointer to get a table index.
 *
 * Takes a pointer value (e.g., 0x76f12340) and produces an index
 * between 0 and PTR_MAP_SIZE-1. The hash must spread values evenly
 * to minimize collisions.
 *
 * Step 1: Shift right 3 bits (pointers are 8-byte aligned on ARM,
 *         so the bottom 3 bits are always 0 -- useless for hashing)
 * Step 2: XOR-shift mixing to spread the bits
 * Step 3: AND with PTR_MAP_MASK to keep within table bounds
 *
 * @param p  The pointer value (cast to unsigned long)
 * @return   Index into g_pmap[] (0 to PTR_MAP_SIZE-1)
 */
static inline unsigned long ptr_hash(unsigned long p)
{
    p >>= 3;
    p ^= (p >> 16);
    p *= 0x45d9f3b;   /* Knuth's multiplicative hash constant */
    p ^= (p >> 16);
    return p & PTR_MAP_MASK;
}

/*
 * pmap_insert() -- Store a pointer in the hash table.
 *
 * Called on every malloc/new. Records which caller allocated
 * which pointer, and how big the allocation was.
 *
 * COLLISION HANDLING (linear probing):
 *   1. Hash the pointer to get the primary slot
 *   2. If that slot is empty (ptr==0) or contains the same pointer, use it
 *   3. Otherwise try the next 3 slots (linear probe, max 4 tries)
 *   4. If all 4 are occupied, EVICT the primary slot (overwrite it)
 *      - The evicted entry is lost (we can't track its free anymore)
 *      - This is counted as a "collision/eviction"
 *      - The evicted caller's evict_count is incremented as a warning
 *
 * @param ptr     The allocated pointer
 * @param caller  The code address that called malloc/new
 * @param sz      The allocation size in bytes
 */
static void pmap_insert(unsigned long ptr, unsigned long caller, unsigned long sz)
{
    unsigned long idx = ptr_hash(ptr);
    int probe;
    /* Try up to 4 consecutive slots */
    for (probe = 0; probe < 4; probe++) {
        unsigned long slot = (idx + probe) & PTR_MAP_MASK;
        if (g_pmap[slot].ptr == 0 || g_pmap[slot].ptr == ptr) {
            /* Empty slot or same pointer (update) -- use it */
            if (g_pmap[slot].ptr == 0) g_pmap_used++;
            g_pmap[slot].ptr = ptr;
            g_pmap[slot].caller = caller;
            g_pmap[slot].size = sz;
            return;
        }
    }

    /*
     * All 4 probe slots occupied -- must evict the primary slot.
     * We lose tracking for whatever was in that slot. This means
     * when that old pointer is eventually freed, we won't be able
     * to credit the free to its caller. The caller's live_count
     * will be slightly inflated (false positive). The evict_count
     * field helps us detect this.
     */
    g_pmap_collisions++;
    unsigned long slot = idx;

    /* Record the eviction against the evicted entry's caller */
    {
        unsigned long evicted_caller = g_pmap[slot].caller;
        int ei;
        for (ei = 0; ei < g_n; ei++) {
            if (g_tab[ei].caller == evicted_caller) {
                g_tab[ei].evict_count++;
                break;
            }
        }
    }

    /* Overwrite with the new entry */
    g_pmap[slot].ptr = ptr;
    g_pmap[slot].caller = caller;
    g_pmap[slot].size = sz;
}

/*
 * pmap_remove() -- Look up a pointer and remove it from the hash table.
 *
 * Called on every free(). Finds the original allocation record for
 * this pointer, returns the caller and size, then clears the slot.
 *
 * @param ptr         The pointer being freed
 * @param out_caller  Output: the caller that originally allocated it
 * @param out_sz      Output: the original allocation size
 * @return            1 if found (caller/sz filled), 0 if not found
 *
 * Returns 0 if the pointer wasn't tracked (evicted by collision,
 * allocated before tracking started, or from the bootstrap buffer).
 */
static int pmap_remove(unsigned long ptr, unsigned long *out_caller, unsigned long *out_sz)
{
    unsigned long idx = ptr_hash(ptr);
    int probe;
    for (probe = 0; probe < 4; probe++) {
        unsigned long slot = (idx + probe) & PTR_MAP_MASK;
        if (g_pmap[slot].ptr == ptr) {
            /* Found it -- save the info and clear the slot */
            *out_caller = g_pmap[slot].caller;
            *out_sz = g_pmap[slot].size;
            g_pmap[slot].ptr = 0;
            g_pmap[slot].caller = 0;
            g_pmap[slot].size = 0;
            g_pmap_used--;
            return 1;
        }
        if (g_pmap[slot].ptr == 0) break; /* Hit an empty slot = not here */
    }
    return 0; /* Not found in any of the 4 probe slots */
}


/* =====================================================================
 * SECTION 15: BACKTRACE OUTPUT HELPERS
 * =====================================================================
 *
 * These functions write backtraces to files using only raw write()
 * (no printf/sprintf/snprintf -- those call malloc!).
 */

/*
 * bt_write_hex() -- Write an unsigned long as "0x00000000" hex to a file.
 *
 * Manually converts each nibble (4 bits) to a hex digit.
 * Always writes exactly 10 characters: "0x" + 8 hex digits.
 *
 * @param fd  File descriptor to write to
 * @param v   Value to write
 */
static void bt_write_hex(int fd, unsigned long v)
{
    char hb[12] = "0x00000000";
    int i;
    /* Fill from right to left: extract each 4-bit nibble */
    for (i = 9; i >= 2; i--) {
        int d = v & 0xF;           /* Get lowest 4 bits */
        hb[i] = d < 10 ? '0' + d : 'a' + d - 10;  /* Convert to hex char */
        v >>= 4;                   /* Shift to next nibble */
    }
    (void)write(fd, hb, 10);
}

/*
 * bt_write_dec() -- Write an unsigned long as a decimal number to a file.
 *
 * Converts to decimal by dividing by 10 and collecting remainders
 * (from least significant digit to most), then writes them in order.
 *
 * @param fd  File descriptor to write to
 * @param v   Value to write
 */
static void bt_write_dec(int fd, unsigned long v)
{
    char nb[24];
    int p = 23;
    nb[p] = 0;
    /* Build the decimal string backwards (right to left) */
    if (v == 0) nb[--p] = '0';
    else while (v > 0) { nb[--p] = '0' + (v % 10); v /= 10; }
    (void)write(fd, nb + p, 23 - p);
}

/*
 * bt_write_frames() -- Write a complete backtrace entry to a file.
 *
 * Output format:
 *   BT#42 alloc#420000 caller=0x00ac9503 (Eagle_Main+0x0066c503) sz=17 depth=8
 *     [0] 0x76e12345  libc.so.6+0x00012345
 *     [1] 0x00ac9503  Eagle_Main+0x0066c503
 *     [2] 0x00ab1234  Eagle_Main+0x00654234
 *     ...
 *
 * Each frame is resolved to "module+offset" using the maps table.
 *
 * @param fd          File descriptor to write to
 * @param bt          Array of backtrace frame addresses (from backtrace())
 * @param n           Number of frames in the array
 * @param caller      The malloc caller address (for the header line)
 * @param sz          The allocation size (for the header line)
 * @param sample_num  Which sample number this is (for the header line)
 * @param prefix      "BT#" for sampled, "TGT#" for targeted
 */
static void bt_write_frames(int fd, void **bt, int n,
                            unsigned long caller, size_t sz,
                            unsigned long sample_num, const char *prefix)
{
    /* Write header line: "BT#42 alloc#420000 caller=0xNNNN ..." */
    (void)write(fd, prefix, strlen(prefix));
    bt_write_dec(fd, sample_num);
    (void)write(fd, " alloc#", 7);
    bt_write_dec(fd, g_cnt);
    (void)write(fd, " caller=", 8);
    bt_write_hex(fd, caller);

    /* Resolve caller to module+offset */
    unsigned long coff;
    const char *cmod = resolve_map_addr(caller, &coff);
    (void)write(fd, " (", 2);
    (void)write(fd, cmod, strlen(cmod));
    (void)write(fd, "+", 1);
    bt_write_hex(fd, coff);
    (void)write(fd, ")", 1);
    (void)write(fd, " sz=", 4);
    bt_write_dec(fd, sz);
    (void)write(fd, " depth=", 7);
    bt_write_dec(fd, (unsigned long)n);
    (void)write(fd, "\n", 1);

    /* Write each stack frame: "  [0] 0xADDR  module+0xOFFSET" */
    int fi;
    for (fi = 0; fi < n; fi++) {
        unsigned long addr = (unsigned long)bt[fi];
        unsigned long offset;
        const char *modname = resolve_map_addr(addr, &offset);
        (void)write(fd, "  [", 3);
        bt_write_dec(fd, (unsigned long)fi);
        (void)write(fd, "] ", 2);
        bt_write_hex(fd, addr);
        (void)write(fd, "  ", 2);
        (void)write(fd, modname, strlen(modname));
        (void)write(fd, "+", 1);
        bt_write_hex(fd, offset);
        (void)write(fd, "\n", 1);
    }
    (void)write(fd, "\n", 1);  /* Blank line between entries */
}


/* =====================================================================
 * SECTION 16: BACKTRACE CAPTURE FUNCTIONS
 * ===================================================================== */

/*
 * sample_backtrace() -- Capture a stack trace sample and write it to BT_FILE.
 *
 * Called from the interceptors (malloc, new, etc.) at regular intervals
 * (every cfg_bt_sample_rate calls). Since it's called from WITHIN the
 * interceptor, the call stack looks like:
 *
 *   [0] backtrace()           <- this function
 *   [1] sample_backtrace()    <- this function
 *   [2] malloc() / _Znwj()    <- our interceptor
 *   [3] the_real_caller()     <- <-- THIS IS WHAT WE WANT
 *   [4] whatever_called_it()
 *   ...
 *
 * Frame [3] is the actual code that called malloc/new.
 * That's why we need at least 3 frames (skip frames 0-2).
 *
 * @param caller  The caller address (same as __builtin_return_address(0))
 * @param sz      The allocation size
 */
static void sample_backtrace(unsigned long caller, size_t sz)
{
    if (g_bt_samples >= BT_MAX_SAMPLES) return;  /* Sample limit reached */

    void *bt[BT_DEPTH];  /* Array to hold frame addresses */
    int depth = cfg_bt_depth < BT_DEPTH ? cfg_bt_depth : BT_DEPTH;
    int n = backtrace(bt, depth);  /* Capture the call stack */
    if (n < 3) return;  /* Too shallow to be useful */

    g_bt_samples++;

    /* Append to the backtrace file */
    int fd = open(BT_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    bt_write_frames(fd, bt, n, caller, sz, g_bt_samples, "BT#");
    close(fd);
}

/*
 * targeted_backtrace() -- Capture EVERY backtrace from a specific caller.
 *
 * This is Pass 2 of the two-pass workflow. After Pass 1 identifies a
 * suspect caller (e.g., 0x00ac9503), you restart with:
 *   MALLOC_TRACK_TARGET=0x00ac9503 LD_PRELOAD=...
 *
 * Then EVERY allocation from that caller gets a full backtrace captured
 * (not just 1-in-10000 like sampling). This gives you the complete
 * call chain pattern to find the exact source of the leak.
 *
 * @param caller  The caller address (must match g_target_caller)
 * @param sz      The allocation size
 */
static void targeted_backtrace(unsigned long caller, size_t sz)
{
    if (g_target_bt_count >= TARGET_BT_MAX) return;  /* Limit reached */

    void *bt[BT_DEPTH];
    int depth = cfg_bt_depth < BT_DEPTH ? cfg_bt_depth : BT_DEPTH;
    int n = backtrace(bt, depth);
    if (n < 3) return;

    g_target_bt_count++;

    int fd = open(TARGET_BT_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    bt_write_frames(fd, bt, n, caller, sz, g_target_bt_count, "TGT#");
    close(fd);
}


/* =====================================================================
 * SECTION 17: CORE TRACKING FUNCTIONS
 * ===================================================================== */

/*
 * find_or_add_caller() -- Find a caller in the table, or add it.
 *
 * Linear search through g_tab[] for a matching caller address.
 * If not found and table isn't full, adds a new row (zeroed out).
 *
 * This is O(n) but n <= 512 and each comparison is just a long ==,
 * so it's fast enough. Called inside the mutex, not a bottleneck.
 *
 * @param caller  The caller address to find or add
 * @return        Index into g_tab[], or -1 if table is full
 */
static int find_or_add_caller(unsigned long caller)
{
    int i;
    for (i = 0; i < g_n; i++) {
        if (g_tab[i].caller == caller) return i;
    }
    if (g_n < MAX_CALLERS) {
        memset(&g_tab[g_n], 0, sizeof(entry_t));
        g_tab[g_n].caller = caller;
        return g_n++;
    }
    return -1; /* Table full -- this caller won't be tracked */
}


/* =====================================================================
 * SECTION 17B: FORMATTED OUTPUT HELPERS (readable snapshot output)
 * =====================================================================
 *
 * These functions produce human-readable, column-aligned output using
 * only raw write(). No printf/sprintf (they call malloc -> re-enter).
 *
 * Design: Each function takes a file descriptor and a field width.
 *   - width > 0: output is right-aligned (left-padded with spaces).
 *   - width == 0: no padding (for inline use in sentences).
 */

/*
 * fmt_comma() -- Render unsigned long with comma separators into buffer.
 * Example: 1441824 -> "1,441,824"   0 -> "0"
 * Returns the number of characters written. buf must be >= 28 bytes.
 */
static int fmt_comma(char *out, unsigned long val)
{
    if (val == 0) { out[0] = '0'; return 1; }
    char tmp[28];
    int ti = 27;
    int digits = 0;
    while (val > 0) {
        if (digits > 0 && digits % 3 == 0) tmp[--ti] = ',';
        tmp[--ti] = '0' + (val % 10);
        val /= 10;
        digits++;
    }
    int len = 27 - ti;
    memcpy(out, tmp + ti, len);
    return len;
}

/*
 * write_ralign() -- Write a string right-aligned within a fixed-width field.
 * If width <= string length, just writes the string (no truncation).
 */
static void write_ralign(int fd, const char *str, int len, int width)
{
    int pad = width - len;
    if (pad > 0) {
        const char *spaces = "                                ";  /* 32 spaces */
        while (pad > 32) { (void)write(fd, spaces, 32); pad -= 32; }
        if (pad > 0) (void)write(fd, spaces, pad);
    }
    (void)write(fd, str, len);
}

/*
 * write_lalign() -- Write a string left-aligned in a fixed-width field.
 * Pads with spaces on the right. Truncates to (width-2)+".." if too long.
 */
static void write_lalign(int fd, const char *str, int width)
{
    int len = (int)strlen(str);
    if (len <= width) {
        (void)write(fd, str, len);
        int pad = width - len;
        const char *spaces = "                                ";
        while (pad > 32) { (void)write(fd, spaces, 32); pad -= 32; }
        if (pad > 0) (void)write(fd, spaces, pad);
    } else {
        (void)write(fd, str, width - 2);
        (void)write(fd, "..", 2);
    }
}

/*
 * write_rnum() -- Write unsigned long right-aligned with commas.
 * Example: write_rnum(fd, 274867, 10) -> "   274,867"
 * With width 0: writes "274,867" with no padding.
 */
static void write_rnum(int fd, unsigned long val, int width)
{
    char buf[28];
    int len = fmt_comma(buf, val);
    write_ralign(fd, buf, len, width);
}

/*
 * write_rdelta() -- Write signed long as +N or -N with commas, right-aligned.
 * Example: write_rdelta(fd, 4506, 9) -> "   +4,506"
 */
static void write_rdelta(int fd, long val, int width)
{
    char buf[29];
    int len = 0;
    buf[len++] = (val < 0) ? '-' : '+';
    unsigned long abs_val = (val < 0) ? (unsigned long)(-val) : (unsigned long)val;
    len += fmt_comma(buf + 1, abs_val);
    write_ralign(fd, buf, len, width);
}

/*
 * write_dashes() -- Write "--" right-aligned in a field (for N/A columns).
 */
static void write_dashes(int fd, int width)
{
    write_ralign(fd, "--", 2, width);
}

/*
 * write_size() -- Write bytes as human-readable "X,XXX KB" or "X.X MB".
 * Example: 1441824 -> "1,408 KB"   10485760 -> "10.0 MB"   512 -> "1 KB"
 */
static void write_size(int fd, unsigned long bytes, int width)
{
    char buf[32];
    int len;
    if (bytes >= 1048576) {
        unsigned long mb = bytes / 1048576;
        unsigned long frac = ((bytes % 1048576) * 10) / 1048576;
        len = fmt_comma(buf, mb);
        buf[len++] = '.'; buf[len++] = '0' + (char)(frac % 10);
        buf[len++] = ' '; buf[len++] = 'M'; buf[len++] = 'B';
    } else {
        unsigned long kb = bytes / 1024;
        if (kb == 0 && bytes > 0) kb = 1;
        len = fmt_comma(buf, kb);
        buf[len++] = ' '; buf[len++] = 'K'; buf[len++] = 'B';
    }
    write_ralign(fd, buf, len, width);
}

/*
 * write_size_delta() -- Write signed byte-delta as "+X KB" or "-X.X MB".
 */
static void write_size_delta(int fd, long val, int width)
{
    char buf[32];
    int len = 0;
    buf[len++] = (val < 0) ? '-' : '+';
    unsigned long ab = (val < 0) ? (unsigned long)(-val) : (unsigned long)val;
    if (ab >= 1048576) {
        unsigned long mb = ab / 1048576;
        unsigned long frac = ((ab % 1048576) * 10) / 1048576;
        len += fmt_comma(buf + len, mb);
        buf[len++] = '.'; buf[len++] = '0' + (char)(frac % 10);
        buf[len++] = ' '; buf[len++] = 'M'; buf[len++] = 'B';
    } else {
        unsigned long kb = ab / 1024;
        if (kb == 0 && ab > 0) kb = 1;
        len += fmt_comma(buf + len, kb);
        buf[len++] = ' '; buf[len++] = 'K'; buf[len++] = 'B';
    }
    write_ralign(fd, buf, len, width);
}

/*
 * write_pct() -- Write a percentage "XX%" right-aligned.
 * Example: write_pct(fd, 12244, 16750, 5) -> "  73%"
 */
static void write_pct(int fd, unsigned long num, unsigned long den, int width)
{
    char buf[8];
    int len = 0;
    if (den == 0) {
        buf[len++] = '-'; buf[len++] = '-';
    } else {
        unsigned long pct = (num * 100) / den;
        if (pct >= 100) { buf[len++] = '1'; buf[len++] = '0'; buf[len++] = '0'; }
        else if (pct >= 10) { buf[len++] = '0' + (char)(pct / 10); buf[len++] = '0' + (char)(pct % 10); }
        else { buf[len++] = '0' + (char)(pct % 10); }
        buf[len++] = '%';
    }
    write_ralign(fd, buf, len, width);
}

/*
 * write_avg_sz() -- Write average allocation size with unit.
 * Sizes >= 10240 show as KB, otherwise as bytes.
 * Example: 196 -> "196 B"   20224 -> "19 KB"
 */
static void write_avg_sz(int fd, unsigned long bytes, int width)
{
    char buf[16];
    int len;
    if (bytes >= 10240) {
        len = fmt_comma(buf, bytes / 1024);
        buf[len++] = ' '; buf[len++] = 'K'; buf[len++] = 'B';
    } else {
        len = fmt_comma(buf, bytes);
        buf[len++] = ' '; buf[len++] = 'B';
    }
    write_ralign(fd, buf, len, width);
}


/*
 * record_alloc() -- Record a new allocation in our tracking tables.
 *
 * This is the MAIN TRACKING FUNCTION. Called from every malloc/new
 * interceptor after the real allocation succeeds. It:
 *
 *   1. Updates global counters (g_cnt, g_bytes, g_dump_cnt)
 *   2. Inserts the pointer into the pointer map (for free() lookup)
 *   3. Updates the caller's stats (alloc_count, live_count, live_bytes)
 *   4. Every cfg_dump_interval calls, writes a snapshot to disk
 *
 * The snapshot writing is the most complex part. It:
 *   a) Reads elapsed time and VmData from the kernel
 *   b) Sorts callers by delta (biggest leaker first)
 *   c) Computes health check counters (leak/suspect/growing/stable)
 *   d) Writes the snapshot to BOTH the log file and latest file
 *   e) Saves current stats as "previous" for next delta calculation
 *
 * @param caller  The code address that called malloc/new
 * @param ptr     The allocated pointer (returned by real_malloc)
 * @param sz      The allocation size in bytes
 */
static void record_alloc(unsigned long caller, unsigned long ptr, size_t sz)
{
    pthread_mutex_lock(&g_mtx);

    /* Step 1: Update global counters */
    g_cnt++;          /* Total malloc calls ever */
    g_bytes += sz;    /* Total bytes allocated ever */
    g_dump_cnt++;     /* Counts toward next snapshot */

    /* Step 2: Insert into pointer map (so free() can find the caller later) */
    pmap_insert(ptr, caller, sz);

    /* Step 3: Update per-caller statistics */
    int idx = find_or_add_caller(caller);
    if (idx >= 0) {
        g_tab[idx].alloc_count++;
        g_tab[idx].alloc_bytes += sz;
        g_tab[idx].live_count++;
        g_tab[idx].live_bytes += sz;
    }

    /*
     * Step 4: Time for a snapshot?
     * We take a snapshot every cfg_dump_interval allocations.
     * With the default 500K, and Eagle_Main doing ~80K allocs/minute,
     * that's about one snapshot every ~6 minutes.
     */
    if (g_dump_cnt >= cfg_dump_interval) {
        g_dump_cnt = 0;
        g_snap_num++;

        /* Save /proc/self/maps on first snapshot (for address resolution) */
        capture_maps_lazy();

        /* Measure elapsed time since tracking started */
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        unsigned long now_sec = (unsigned long)ts.tv_sec;
        if (g_start_sec == 0) g_start_sec = now_sec;
        unsigned long elapsed = now_sec - g_start_sec;

        /*
         * Read VmData from /proc/self/status.
         * VmData = total virtual memory used for data (heap, etc.).
         * This is the overall memory footprint. If it keeps growing,
         * there's a leak somewhere.
         */
        unsigned long vmdata_kb = 0;
        {
            int sfd = open("/proc/self/status", O_RDONLY);
            if (sfd >= 0) {
                char sbuf[4096];
                ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
                close(sfd);
                if (sn > 0) {
                    sbuf[sn] = 0;
                    char *vp = strstr(sbuf, "VmData:");
                    if (vp) {
                        vp += 7;  /* Skip past "VmData:" */
                        while (*vp == ' ' || *vp == '\t') vp++;
                        vmdata_kb = 0;
                        while (*vp >= '0' && *vp <= '9') {
                            vmdata_kb = vmdata_kb * 10 + (*vp - '0');
                            vp++;
                        }
                    }
                }
            }
        }

        /*
         * Sort the caller table by delta_live_bytes DESCENDING.
         * This puts the biggest leaker at position 0 (top of output).
         * Uses simple bubble sort -- fine for 512 entries max.
         */
        int a, b;
        for (a = 0; a < g_n - 1; a++) {
            for (b = a + 1; b < g_n; b++) {
                long da = (long)(g_tab[a].live_bytes - g_tab[a].prev_live_bytes);
                long db = (long)(g_tab[b].live_bytes - g_tab[b].prev_live_bytes);
                if (db > da) {
                    entry_t t = g_tab[a];
                    g_tab[a] = g_tab[b];
                    g_tab[b] = t;
                }
            }
        }

        /*
         * Output macros -- write numbers/strings to a file descriptor
         * using only the write() syscall. These CANNOT use printf/sprintf
         * because those call malloc(), which would re-enter our interceptor.
         *
         * WRITE_STR(fd, "hello") -- write a string literal
         * NUM_W(fd, 42)          -- write an unsigned long as decimal
         * SNUM_W(fd, -5)         -- write a signed long with +/- prefix
         * HEX_W(fd, 0xDEAD)     -- write as "0x0000dead"
         * PAD_W(fd, 3)           -- write 3 spaces (for column alignment)
         */
        #define WRITE_STR(fd, s) do { const char *_s = (s); \
            (void)write(fd, _s, strlen(_s)); } while(0)
        #define NUM_W(fd, v) do { \
            char _nb[24]; int _p = 23; unsigned long _v = (v); _nb[_p] = 0; \
            if (_v == 0) _nb[--_p] = '0'; \
            else while (_v > 0) { _nb[--_p] = '0' + (_v % 10); _v /= 10; } \
            (void)write(fd, _nb + _p, 23 - _p); \
        } while(0)
        #define SNUM_W(fd, v) do { \
            long _sv = (long)(v); \
            if (_sv < 0) { (void)write(fd, "-", 1); _sv = -_sv; } \
            else { (void)write(fd, "+", 1); } \
            NUM_W(fd, (unsigned long)_sv); \
        } while(0)
        #define HEX_W(fd, v) do { \
            char _hb[12] = "0x00000000"; unsigned long _v = (v); int _i; \
            for (_i = 9; _i >= 2; _i--) { \
                int _d = _v & 0xF; \
                _hb[_i] = _d < 10 ? '0'+_d : 'a'+_d-10; _v >>= 4; \
            } \
            (void)write(fd, _hb, 10); \
        } while(0)
        #define PAD_W(fd, n) do { \
            const char *_sp = "                "; \
            int _n = (n); while (_n > 16) { (void)write(fd, _sp, 16); _n -= 16; } \
            if (_n > 0) (void)write(fd, _sp, _n); \
        } while(0)

        /*
         * Write snapshot to TWO files:
         *   fds[0] = DUMP_FILE (append) -- keeps ALL snapshots as history
         *   fds[1] = LATEST_FILE (overwrite) -- only the latest snapshot
         *
         * The "latest" file is convenient for quick checks:
         *   cat /tmp/malloc_track_dump.txt
         * The "log" file is for trend analysis across all snapshots.
         */
        int fds[2], fi;
        fds[0] = open(DUMP_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
        fds[1] = open(LATEST_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);

        /*
         * v11: Pre-compute health check counters.
         * Walk all callers and classify each one:
         *   *** LEAK ***   = delta_live_bytes > 100 KB  (definite leak)
         *   * suspect *    = delta_live_bytes > 10 KB   (probably leaking)
         *   ~ growing ~    = delta > 0 with count > 0   (might be a slow leak)
         *   ok / stable    = no growth                   (healthy)
         * Only meaningful after snapshot 2 (need deltas).
         */
        int leak_cnt = 0, suspect_cnt = 0, growing_cnt = 0, stable_cnt = 0;
        unsigned long total_leak_bytes_delta = 0;
        if (g_snap_num > 2) {
            int ci;
            for (ci = 0; ci < g_n; ci++) {
                long dlb = (long)(g_tab[ci].live_bytes - g_tab[ci].prev_live_bytes);
                long dlc = (long)(g_tab[ci].live_count - g_tab[ci].prev_live_count);
                if (dlb > 100000) { leak_cnt++; total_leak_bytes_delta += dlb; }
                else if (dlb > 10000) { suspect_cnt++; total_leak_bytes_delta += dlb; }
                else if (dlb > 0 && dlc > 0) { growing_cnt++; total_leak_bytes_delta += dlb; }
                else { stable_cnt++; }
            }
        }

        /* Write the snapshot to both files */
        for (fi = 0; fi < 2; fi++) {
            int fd = fds[fi];
            if (fd < 0) continue;

            /* ---- Snapshot Header ---- */
            WRITE_STR(fd, "\n========================================"
                          "========================================"
                          "========================================\n");
            WRITE_STR(fd, "  malloc_track v11  |  SNAPSHOT #");
            NUM_W(fd, g_snap_num);
            WRITE_STR(fd, "  |  Uptime: ");
            NUM_W(fd, elapsed / 60);
            WRITE_STR(fd, "m ");
            NUM_W(fd, elapsed % 60);
            WRITE_STR(fd, "s  |  VmData: ");
            write_size(fd, vmdata_kb * 1024, 0);
            WRITE_STR(fd, "\n  ----------------------------------------"
                          "----------------------------------------\n");
            WRITE_STR(fd, "  Allocs: ");
            write_rnum(fd, g_cnt, 0);
            WRITE_STR(fd, "  |  Frees: ");
            write_rnum(fd, g_free_cnt, 0);
            WRITE_STR(fd, " (");
            write_pct(fd, g_free_cnt, g_cnt, 0);
            WRITE_STR(fd, ")  |  Live ptrs: ");
            write_rnum(fd, g_pmap_used, 0);
            WRITE_STR(fd, "  |  Evictions: ");
            write_rnum(fd, g_pmap_collisions, 0);
            WRITE_STR(fd, "\n");

            /* ---- v11: Health Check Summary ---- */
            if (g_snap_num > 2) {
                WRITE_STR(fd, "  ----------------------------------------"
                              "----------------------------------------\n");
                WRITE_STR(fd, "  HEALTH CHECK:  ");
                if (leak_cnt == 0 && suspect_cnt == 0 && growing_cnt == 0) {
                    WRITE_STR(fd, "HEALTHY -- No leaks detected. All callers stable.\n");
                } else {
                    WRITE_STR(fd, "ATTENTION NEEDED\n");
                    if (leak_cnt > 0) {
                        WRITE_STR(fd, "    *** LEAK:    "); NUM_W(fd, (unsigned long)leak_cnt);
                        WRITE_STR(fd, " caller(s) growing >100 KB/snapshot\n");
                    }
                    if (suspect_cnt > 0) {
                        WRITE_STR(fd, "    *   SUSPECT: "); NUM_W(fd, (unsigned long)suspect_cnt);
                        WRITE_STR(fd, " caller(s) growing >10 KB/snapshot\n");
                    }
                    if (growing_cnt > 0) {
                        WRITE_STR(fd, "    ~   GROWING: "); NUM_W(fd, (unsigned long)growing_cnt);
                        WRITE_STR(fd, " caller(s) slowly increasing\n");
                    }
                    WRITE_STR(fd, "    OK  STABLE:  "); NUM_W(fd, (unsigned long)stable_cnt);
                    WRITE_STR(fd, " caller(s)\n");
                }

                /* ---- v11: Leak Rate Estimation ---- */
                if (elapsed > 0 && total_leak_bytes_delta > 0) {
                    unsigned long interval_sec = elapsed / g_snap_num;
                    if (interval_sec > 0) {
                        unsigned long bytes_per_min = (total_leak_bytes_delta * 60) / interval_sec;
                        unsigned long kb_per_hour = (bytes_per_min * 60) / 1024;
                        WRITE_STR(fd, "  ESTIMATED LEAK RATE: ~");
                        NUM_W(fd, bytes_per_min / 1024);
                        WRITE_STR(fd, " KB/min  (~");
                        NUM_W(fd, kb_per_hour / 1024);
                        WRITE_STR(fd, ".");
                        NUM_W(fd, ((kb_per_hour % 1024) * 10) / 1024);
                        WRITE_STR(fd, " MB/hour)\n");

                        /* Time-to-OOM projection */
                        if (vmdata_kb > 0 && cfg_oom_ceiling_kb > vmdata_kb) {
                            unsigned long remaining_kb = cfg_oom_ceiling_kb - vmdata_kb;
                            unsigned long hours_to_oom = (remaining_kb * 1024) / (bytes_per_min * 60);
                            if (hours_to_oom > 0) {
                                WRITE_STR(fd, "  TIME TO OOM (");
                                NUM_W(fd, cfg_oom_ceiling_kb / 1024);
                                WRITE_STR(fd, " MB ceiling): ~");
                                NUM_W(fd, hours_to_oom);
                                WRITE_STR(fd, " hours\n");
                            }
                        }
                    }
                }
            }

            /* ---- Baseline note for early snapshots ---- */
            if (g_snap_num <= 2) {
                WRITE_STR(fd, "  ----------------------------------------"
                              "----------------------------------------\n");
                WRITE_STR(fd, "  NOTE: Snapshot #");
                NUM_W(fd, g_snap_num);
                WRITE_STR(fd, " is ");
                WRITE_STR(fd, g_snap_num == 1 ? "the baseline" : "building delta history");
                WRITE_STR(fd, ". Delta columns show \"--\" until\n");
                WRITE_STR(fd, "        Snapshot #3, when meaningful comparisons begin."
                              " All rows marked \"baseline\".\n");
            }

            WRITE_STR(fd, "========================================"
                          "========================================"
                          "========================================\n\n");

            /*
             * ---- Column Headers ----
             * Written programmatically using the same field widths as
             * the data rows below, guaranteeing perfect alignment.
             *
             * Column layout (all numeric columns right-aligned):
             *   #(4)  Caller(10)  Module(16)  LiveCnt(9)  D.Cnt(8)
             *   LiveSize(10)  D.Size(10)  Allocs(9)  Frees(9)
             *   Free%(5)  AvgSz(7)  Status(left)
             */
            write_ralign(fd, "#", 1, 4);       WRITE_STR(fd, "  ");
            write_lalign(fd, "Caller", 10);    WRITE_STR(fd, "  ");
            write_lalign(fd, "Module", 16);    WRITE_STR(fd, "  ");
            write_ralign(fd, "Live Cnt", 8, 9);  WRITE_STR(fd, "  ");
            write_ralign(fd, "D.Cnt", 5, 8);     WRITE_STR(fd, "  ");
            write_ralign(fd, "Live Size", 9, 10); WRITE_STR(fd, "  ");
            write_ralign(fd, "D.Size", 6, 10);    WRITE_STR(fd, "  ");
            write_ralign(fd, "Allocs", 6, 9);  WRITE_STR(fd, "  ");
            write_ralign(fd, "Frees", 5, 9);   WRITE_STR(fd, "  ");
            write_ralign(fd, "Free%", 5, 5);   WRITE_STR(fd, "  ");
            write_ralign(fd, "AvgSz", 5, 7);   WRITE_STR(fd, "  ");
            WRITE_STR(fd, "Status\n");

            /* Separator line */
            WRITE_STR(fd, "  ----  ----------  ----------------"
                          "  ---------  --------  ----------  ----------"
                          "  ---------  ---------  -----  -------"
                          "  ------------\n");

            /* ---- Per-Caller Rows ---- */
            int top = g_n < 40 ? g_n : 40;
            int i, row_num = 0;
            for (i = 0; i < top; i++) {
                long dlc = (long)(g_tab[i].live_count - g_tab[i].prev_live_count);
                long dlb = (long)(g_tab[i].live_bytes - g_tab[i].prev_live_bytes);

                /* After snapshot 2, hide callers with zero delta */
                if (g_snap_num > 2 && dlc == 0 && dlb == 0) continue;

                row_num++;
                unsigned long avg_sz = g_tab[i].alloc_count > 0
                    ? g_tab[i].alloc_bytes / g_tab[i].alloc_count : 0;

                /* Resolve caller to module name */
                unsigned long mod_offset;
                const char *mod_name = resolve_map_addr(g_tab[i].caller, &mod_offset);

                /* Row# */
                write_rnum(fd, (unsigned long)row_num, 4);
                WRITE_STR(fd, "  ");
                /* Caller address */
                HEX_W(fd, g_tab[i].caller);
                WRITE_STR(fd, "  ");
                /* Module name */
                write_lalign(fd, mod_name, 16);
                WRITE_STR(fd, "  ");
                /* Live count */
                write_rnum(fd, g_tab[i].live_count, 9);
                WRITE_STR(fd, "  ");
                /* Delta live count */
                if (g_snap_num <= 2) write_dashes(fd, 8);
                else write_rdelta(fd, dlc, 8);
                WRITE_STR(fd, "  ");
                /* Live size (bytes -> KB/MB) */
                write_size(fd, g_tab[i].live_bytes, 10);
                WRITE_STR(fd, "  ");
                /* Delta live size */
                if (g_snap_num <= 2) write_dashes(fd, 10);
                else write_size_delta(fd, dlb, 10);
                WRITE_STR(fd, "  ");
                /* Total allocs */
                write_rnum(fd, g_tab[i].alloc_count, 9);
                WRITE_STR(fd, "  ");
                /* Total frees */
                write_rnum(fd, g_tab[i].free_count, 9);
                WRITE_STR(fd, "  ");
                /* Free % */
                write_pct(fd, g_tab[i].free_count, g_tab[i].alloc_count, 5);
                WRITE_STR(fd, "  ");
                /* Average size */
                write_avg_sz(fd, avg_sz, 7);

                /* Status flag */
                if (g_snap_num <= 2) {
                    WRITE_STR(fd, "  baseline");
                } else if (dlb > 100000) {
                    WRITE_STR(fd, "  *** LEAK ***");
                } else if (dlb > 10000) {
                    WRITE_STR(fd, "  * suspect *");
                } else if (dlb > 0 && dlc > 0) {
                    WRITE_STR(fd, "  ~ growing ~");
                } else {
                    WRITE_STR(fd, "  ok");
                }
                WRITE_STR(fd, "\n");
            }

            /* ---- Actionable Hints for the Top Leaker ---- */
            if (g_n > 0) {
                unsigned long top_caller = g_tab[0].caller;
                long top_dlb = (long)(g_tab[0].live_bytes - g_tab[0].prev_live_bytes);
                if (top_dlb > 0) {
                    unsigned long top_off;
                    const char *top_mod = resolve_map_addr(top_caller, &top_off);
                    WRITE_STR(fd, "\n  [RESOLVE] Top leaker: ");
                    HEX_W(fd, top_caller);
                    WRITE_STR(fd, " (");
                    WRITE_STR(fd, top_mod);
                    WRITE_STR(fd, "+");
                    HEX_W(fd, top_off);
                    WRITE_STR(fd, ")\n");
                    WRITE_STR(fd, "    addr2line:  arm-fslc-linux-gnueabi-addr2line -e Eagle_Main_unstripped -f -C ");
                    HEX_W(fd, top_caller);
                    WRITE_STR(fd, "\n");

                    if (g_tab[0].evict_count > 0) {
                        WRITE_STR(fd, "    WARNING: ");
                        NUM_W(fd, g_tab[0].evict_count);
                        WRITE_STR(fd, " evictions for this caller (live_count may be inflated)\n");
                    }

                    WRITE_STR(fd, "  [TARGET] Deep trace:  MALLOC_TRACK_TARGET=");
                    HEX_W(fd, top_caller);
                    WRITE_STR(fd, " LD_PRELOAD=/tmp/malloc_track.so <app>\n");
                }
            }

            /*
             * v11: Embedded how-to guide (first snapshot only, latest file only).
             */
            if (g_snap_num == 1 && fi == 1) {
                WRITE_STR(fd, "\n  ================================================================\n");
                WRITE_STR(fd, "  HOW TO INVESTIGATE A MEMORY LEAK\n");
                WRITE_STR(fd, "  ================================================================\n");
                WRITE_STR(fd, "  1. Wait for 3+ snapshots (each is ~");
                NUM_W(fd, cfg_dump_interval / 1000);
                WRITE_STR(fd, "K allocs apart).\n");
                WRITE_STR(fd, "  2. Look at the D.Size column: consistent growth = likely leak.\n");
                WRITE_STR(fd, "  3. Status flags:\n");
                WRITE_STR(fd, "       *** LEAK ***  = >100 KB growth/snapshot (urgent)\n");
                WRITE_STR(fd, "       * suspect *   = >10 KB growth (investigate)\n");
                WRITE_STR(fd, "       ~ growing ~   = small growth (watch)\n");
                WRITE_STR(fd, "       ok            = stable (no action needed)\n");
                WRITE_STR(fd, "  4. Copy the Caller address (0x...) from the top row.\n");
                WRITE_STR(fd, "  5. Resolve it:\n");
                WRITE_STR(fd, "       arm-fslc-linux-gnueabi-addr2line -e Eagle_Main_unstripped -f -C 0x<addr>\n");
                WRITE_STR(fd, "     (For PIE binaries, subtract PIE base from malloc_track_maps.txt)\n");
                WRITE_STR(fd, "  6. For full call stacks: ./resolve_leaks.sh or use MALLOC_TRACK_TARGET\n");
                WRITE_STR(fd, "  7. Output files:\n");
                WRITE_STR(fd, "       /tmp/malloc_track_log.txt      -- All snapshots (append)\n");
                WRITE_STR(fd, "       /tmp/malloc_track_dump.txt     -- Latest snapshot only\n");
                WRITE_STR(fd, "       /tmp/malloc_track_btrace.txt   -- Sampled backtraces\n");
                WRITE_STR(fd, "       /tmp/malloc_track_maps.txt     -- Process memory map\n");
                WRITE_STR(fd, "       /tmp/malloc_track_summary.txt  -- Final verdict (on exit)\n");
                WRITE_STR(fd, "  ================================================================\n");
            }

            close(fd);
        }

        /*
         * Save current live stats as "previous" for next delta calculation.
         * Next snapshot's delta = then_live_bytes - now_live_bytes.
         */
        for (a = 0; a < g_n; a++) {
            g_tab[a].prev_live_count = g_tab[a].live_count;
            g_tab[a].prev_live_bytes = g_tab[a].live_bytes;
        }
    }

    pthread_mutex_unlock(&g_mtx);
}

/*
 * record_free() -- Record a free() and credit it to the original caller.
 *
 * When free(ptr) is called:
 *   1. Look up ptr in the pointer map to find: who allocated it? how big?
 *   2. If found: increment that caller's free_count, decrement live_count
 *   3. Clear the pointer map entry (slot is available for reuse)
 *
 * If the pointer isn't found in the map, it was either:
 *   - Evicted by a hash collision (we lost tracking for it)
 *   - From the bootstrap buffer (never tracked)
 *   - Allocated before our .so was loaded
 * In these cases, we silently skip (no stats update).
 *
 * @param ptr  The pointer being freed (cast to unsigned long)
 */
static void record_free(unsigned long ptr)
{
    unsigned long caller, sz;

    pthread_mutex_lock(&g_mtx);

    if (pmap_remove(ptr, &caller, &sz)) {
        /* Found the original allocation -- credit the free */
        g_free_cnt++;
        int idx = find_or_add_caller(caller);
        if (idx >= 0) {
            g_tab[idx].free_count++;
            g_tab[idx].free_bytes += sz;
            if (g_tab[idx].live_count > 0) g_tab[idx].live_count--;
            if (g_tab[idx].live_bytes >= sz) g_tab[idx].live_bytes -= sz;
            else g_tab[idx].live_bytes = 0;  /* Underflow guard */
        }
    }
    /* Not found in pmap = evicted, bootstrap, or pre-tracking -- skip */

    pthread_mutex_unlock(&g_mtx);
}


/* =====================================================================
 * SECTION 18: INTERCEPTORS (the heart of the tool)
 * =====================================================================
 *
 * These functions REPLACE the standard C library's malloc/free/etc.
 * Because our .so is loaded via LD_PRELOAD, the dynamic linker finds
 * OUR definitions first and uses them instead of libc's.
 *
 * Each interceptor follows the same pattern:
 *   1. Make sure we have the real function (resolve() if needed)
 *   2. Call the REAL function to do the actual allocation
 *   3. If tracking is ok (g_in == 0), record the allocation
 *   4. Optionally sample a backtrace
 *   5. Optionally do targeted deep-trace
 *   6. Return the pointer to the caller (they never know we intercepted!)
 *
 * __builtin_return_address(0) is a GCC builtin that gives us the
 * address of whoever called THIS function. That's our "caller" --
 * the specific code location in Eagle_Main that did the malloc/new.
 */

/*
 * malloc() interceptor -- replaces libc's malloc().
 *
 * Every time any code calls malloc(size), this function runs instead.
 * It calls the REAL malloc, then records who asked for the memory.
 */
void *malloc(size_t size)
{
    resolve();
    if (!real_malloc) {
        /* Haven't found real malloc yet -- use bootstrap buffer */
        return boot_alloc(size);
    }
    void *p = real_malloc(size);  /* Do the REAL allocation */
    if (p && !g_in) {
        g_in = 1;  /* Set re-entrancy guard */
        unsigned long caller = (unsigned long)__builtin_return_address(0);
        record_alloc(caller, (unsigned long)p, size);
        /* Periodic backtrace sampling (every Nth call) */
        if (g_cnt % cfg_bt_sample_rate == 0 && g_bt_samples < BT_MAX_SAMPLES) {
            sample_backtrace(caller, size);
        }
        /* Targeted deep-trace (only if target mode is active) */
        if (g_target_caller && caller == g_target_caller
            && g_target_bt_count < TARGET_BT_MAX) {
            targeted_backtrace(caller, size);
        }
        g_in = 0;  /* Clear re-entrancy guard */
    }
    return p;
}

/*
 * free() interceptor -- replaces libc's free().
 *
 * Credits the freed memory back to the original allocator by looking
 * up the pointer in our pointer map.
 */
void free(void *ptr)
{
    if (!ptr) return;              /* free(NULL) is a no-op per C standard */
    if (is_boot_ptr(ptr)) return;  /* Don't free bootstrap memory! */
    resolve();
    if (!g_in) {
        g_in = 1;
        record_free((unsigned long)ptr);
        g_in = 0;
    }
    if (real_free) real_free(ptr);  /* Call the REAL free */
}

/*
 * calloc() interceptor -- replaces libc's calloc().
 *
 * calloc(n, sz) = malloc(n * sz) + memset to zero.
 * Special case: dlsym() calls calloc() during resolve(), before
 * real_calloc is available. We handle this with boot_alloc().
 */
void *calloc(size_t n, size_t sz)
{
    if (!real_calloc) {
        resolve();
        if (!real_calloc) {
            /* dlsym is still resolving -- use bootstrap buffer */
            size_t total = n * sz;
            void *p = boot_alloc(total);
            if (p) memset(p, 0, total);  /* calloc must return zeroed memory */
            return p;
        }
    }
    void *p = real_calloc(n, sz);
    if (p && !g_in) {
        g_in = 1;
        unsigned long caller = (unsigned long)__builtin_return_address(0);
        record_alloc(caller, (unsigned long)p, n * sz);
        if (g_cnt % cfg_bt_sample_rate == 0 && g_bt_samples < BT_MAX_SAMPLES) {
            sample_backtrace(caller, n * sz);
        }
        if (g_target_caller && caller == g_target_caller
            && g_target_bt_count < TARGET_BT_MAX) {
            targeted_backtrace(caller, n * sz);
        }
        g_in = 0;
    }
    return p;
}

/*
 * realloc() interceptor -- replaces libc's realloc().
 *
 * realloc(ptr, new_size) = may move the allocation to a new address.
 * We treat it as: free(old_ptr) + malloc(new_size).
 * This correctly credits the old allocation's free and tracks the new one.
 *
 * Special case: if ptr is a bootstrap pointer, we can't realloc it
 * through libc. Instead, we malloc a new block and copy data.
 */
void *realloc(void *ptr, size_t size)
{
    if (is_boot_ptr(ptr)) {
        /* Can't realloc bootstrap memory -- allocate fresh + copy */
        resolve();
        if (real_malloc) {
            void *p = real_malloc(size);
            if (p) memcpy(p, ptr, size);
            return p;
        }
        return boot_alloc(size);
    }
    resolve();
    if (!real_realloc) return boot_alloc(size);

    /* Record the free of the OLD pointer BEFORE realloc moves it */
    if (ptr && !g_in) {
        g_in = 1;
        record_free((unsigned long)ptr);
        g_in = 0;
    }
    void *p = real_realloc(ptr, size);
    if (p && !g_in) {
        g_in = 1;
        unsigned long caller = (unsigned long)__builtin_return_address(0);
        record_alloc(caller, (unsigned long)p, size);
        if (g_cnt % cfg_bt_sample_rate == 0 && g_bt_samples < BT_MAX_SAMPLES) {
            sample_backtrace(caller, size);
        }
        if (g_target_caller && caller == g_target_caller
            && g_target_bt_count < TARGET_BT_MAX) {
            targeted_backtrace(caller, size);
        }
        g_in = 0;
    }
    return p;
}

/*
 * =====================================================================
 * SECTION 19: C++ operator new / new[] INTERCEPTORS
 * =====================================================================
 *
 * In C++, "new MyObject" calls operator new(size_t), which the compiler
 * "mangles" (encodes) into a symbol name. On ARM 32-bit:
 *   - size_t = unsigned int, mangled as 'j'
 *   - operator new(size_t)   -> symbol _Znwj
 *   - operator new[](size_t) -> symbol _Znaj
 *
 * By defining these functions in our .so, we intercept C++ new/new[].
 * The key benefit: __builtin_return_address(0) gives us the Eagle_Main
 * code that called "new", NOT libstdc++ internals. This makes the
 * caller address directly useful for pinpointing the leak source.
 *
 * Under the hood, operator new just calls malloc, so we route through
 * real_malloc and apply the same tracking logic.
 */

/*
 * _Znwj() -- Intercepts "operator new(size_t)" on ARM 32-bit.
 *   Called by: new MyObject, new int, etc.
 */
void *_Znwj(unsigned int size)
{
    resolve();
    if (!real_malloc) return boot_alloc(size);
    void *p = real_malloc(size);
    if (p && !g_in) {
        g_in = 1;
        unsigned long caller = (unsigned long)__builtin_return_address(0);
        record_alloc(caller, (unsigned long)p, size);
        if (g_cnt % cfg_bt_sample_rate == 0 && g_bt_samples < BT_MAX_SAMPLES) {
            sample_backtrace(caller, size);
        }
        if (g_target_caller && caller == g_target_caller
            && g_target_bt_count < TARGET_BT_MAX) {
            targeted_backtrace(caller, size);
        }
        g_in = 0;
    }
    return p;
}

/*
 * _Znaj() -- Intercepts "operator new[](size_t)" on ARM 32-bit.
 *   Called by: new int[100], new MyObject[n], etc.
 */
void *_Znaj(unsigned int size)
{
    resolve();
    if (!real_malloc) return boot_alloc(size);
    void *p = real_malloc(size);
    if (p && !g_in) {
        g_in = 1;
        unsigned long caller = (unsigned long)__builtin_return_address(0);
        record_alloc(caller, (unsigned long)p, size);
        if (g_cnt % cfg_bt_sample_rate == 0 && g_bt_samples < BT_MAX_SAMPLES) {
            sample_backtrace(caller, size);
        }
        if (g_target_caller && caller == g_target_caller
            && g_target_bt_count < TARGET_BT_MAX) {
            targeted_backtrace(caller, size);
        }
        g_in = 0;
    }
    return p;
}


/* =====================================================================
 * SECTION 20: DESTRUCTOR -- runs automatically when process exits
 * =====================================================================
 *
 * __attribute__((destructor)) tells the compiler/linker:
 *   "Call this function AUTOMATICALLY when the shared library is unloaded
 *    or the process exits."
 *
 * This gives us a chance to write a FINAL SUMMARY showing:
 *   - How long the process ran
 *   - How many allocations/frees occurred
 *   - VERDICT: "CLEAN" or "LEAKS DETECTED" with a list of leakers
 *
 * The summary is written to /tmp/malloc_track_summary.txt.
 * This is the single most important file -- it tells you immediately
 * whether there's a leak without reading through snapshot history.
 *
 * NOTE: If the process is killed with SIGKILL (kill -9), the destructor
 * does NOT run. Use SIGTERM (kill) or normal exit for the summary.
 */
__attribute__((destructor))
static void malloc_track_fini(void)
{
    /* Prevent re-entrancy during teardown (some cleanup code calls free) */
    if (g_in) return;
    g_in = 1;

    /* Calculate total run duration */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long now_sec = (unsigned long)ts.tv_sec;
    unsigned long elapsed = (g_start_sec > 0) ? (now_sec - g_start_sec) : 0;

    int fd = open(SUMMARY_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { g_in = 0; return; }

    /*
     * Helper macros for the destructor.
     * Same approach as snapshot macros: raw write() only, no printf.
     * Defined with different names (S_WRITE, S_NUM, S_HEX) to avoid
     * macro redefinition warnings.
     */
    #define S_WRITE(s) do { const char *_s = (s); (void)write(fd, _s, strlen(_s)); } while(0)
    #define S_NUM(v) do { \
        char _nb[24]; int _p = 23; unsigned long _v = (v); _nb[_p] = 0; \
        if (_v == 0) _nb[--_p] = '0'; \
        else while (_v > 0) { _nb[--_p] = '0' + (_v % 10); _v /= 10; } \
        (void)write(fd, _nb + _p, 23 - _p); \
    } while(0)
    #define S_HEX(v) do { \
        char _hb[12] = "0x00000000"; unsigned long _v = (v); int _i; \
        for (_i = 9; _i >= 2; _i--) { \
            int _d = _v & 0xF; \
            _hb[_i] = _d < 10 ? '0'+_d : 'a'+_d-10; _v >>= 4; \
        } \
        (void)write(fd, _hb, 10); \
    } while(0)

    /* ---- Summary Header ---- */
    S_WRITE("================================================================\n");
    S_WRITE("  malloc_track v11 -- FINAL SUMMARY\n");
    S_WRITE("================================================================\n");
    S_WRITE("  Run duration:        ");
    S_NUM(elapsed / 60); S_WRITE("m "); S_NUM(elapsed % 60); S_WRITE("s\n");
    S_WRITE("  Total snapshots:     "); write_rnum(fd, g_snap_num, 0); S_WRITE("\n");
    S_WRITE("  Total malloc calls:  "); write_rnum(fd, g_cnt, 0); S_WRITE("\n");
    S_WRITE("  Total frees tracked: "); write_rnum(fd, g_free_cnt, 0);
    S_WRITE(" ("); write_pct(fd, g_free_cnt, g_cnt, 0); S_WRITE(")\n");
    S_WRITE("  BT samples taken:    "); write_rnum(fd, g_bt_samples, 0); S_WRITE("\n");
    if (g_target_caller) {
        S_WRITE("  Targeted BTs:        "); write_rnum(fd, g_target_bt_count, 0); S_WRITE("\n");
    }
    S_WRITE("  PtrMap occupancy:    "); write_rnum(fd, g_pmap_used, 0);
    S_WRITE("/"); S_NUM((unsigned long)PTR_MAP_SIZE);
    S_WRITE("  ("); S_NUM(g_pmap_used * 100 / PTR_MAP_SIZE); S_WRITE("%)\n");
    S_WRITE("  PtrMap evictions:   "); S_NUM(g_pmap_collisions); S_WRITE("\n");
    S_WRITE("================================================================\n\n");

    /*
     * Sort by live_bytes descending for the final ranking.
     * At exit, the callers holding the most memory are the most
     * suspicious for leaks (though some may be intentional long-lived
     * allocations like singletons or caches).
     */
    {
        int a, b;
        for (a = 0; a < g_n - 1; a++) {
            for (b = a + 1; b < g_n; b++) {
                if (g_tab[b].live_bytes > g_tab[a].live_bytes) {
                    entry_t t = g_tab[a];
                    g_tab[a] = g_tab[b];
                    g_tab[b] = t;
                }
            }
        }
    }

    /*
     * Count "significant" leakers: callers still holding >100 allocations
     * AND >1 KB at exit. This filters out small one-time allocations
     * (singletons, config objects) that are normal.
     */
    int leaker_count = 0;
    unsigned long total_leaked_bytes = 0;
    {
        int i;
        for (i = 0; i < g_n; i++) {
            if (g_tab[i].live_count > 100 && g_tab[i].live_bytes > 1024) {
                leaker_count++;
                total_leaked_bytes += g_tab[i].live_bytes;
            }
        }
    }

    /* ---- The Verdict ---- */
    if (leaker_count == 0) {
        S_WRITE("  VERDICT: CLEAN -- No significant leaks at exit.\n");
        S_WRITE("  All allocated memory was accounted for.\n\n");
    } else {
        S_WRITE("  VERDICT: LEAKS DETECTED -- ");
        S_NUM((unsigned long)leaker_count);
        S_WRITE(" caller(s) hold ");
        write_size(fd, total_leaked_bytes, 0);
        S_WRITE(" at exit.\n\n");

        /* Show the top leakers */
        S_WRITE("  TOP LEAKERS AT EXIT (sorted by live bytes, descending):\n");
        write_ralign(fd, "#", 1, 4);       S_WRITE("  ");
        write_lalign(fd, "Caller", 10);    S_WRITE("  ");
        write_lalign(fd, "Module", 16);    S_WRITE("  ");
        write_ralign(fd, "Live Cnt", 8, 9);  S_WRITE("  ");
        write_ralign(fd, "Live Size", 9, 10); S_WRITE("  ");
        write_ralign(fd, "Allocs", 6, 9);  S_WRITE("  ");
        write_ralign(fd, "Frees", 5, 9);   S_WRITE("  ");
        write_ralign(fd, "Free%", 5, 5);   S_WRITE("  ");
        write_ralign(fd, "Evicts", 6, 7);  S_WRITE("\n");
        S_WRITE("  ----  ----------  ----------------"
                "  ---------  ----------  ---------  ---------"
                "  -----  -------\n");

        int shown = 0;
        int i;
        for (i = 0; i < g_n && shown < 20; i++) {
            /* Skip tiny allocations (likely singletons / one-time inits) */
            if (g_tab[i].live_count < 10 && g_tab[i].live_bytes < 512) continue;

            shown++;
            unsigned long mod_offset;
            const char *mod_name = resolve_map_addr(g_tab[i].caller, &mod_offset);

            write_rnum(fd, (unsigned long)shown, 4);
            S_WRITE("  "); S_HEX(g_tab[i].caller);
            S_WRITE("  "); write_lalign(fd, mod_name, 16);
            S_WRITE("  "); write_rnum(fd, g_tab[i].live_count, 9);
            S_WRITE("  "); write_size(fd, g_tab[i].live_bytes, 10);
            S_WRITE("  "); write_rnum(fd, g_tab[i].alloc_count, 9);
            S_WRITE("  "); write_rnum(fd, g_tab[i].free_count, 9);
            S_WRITE("  "); write_pct(fd, g_tab[i].free_count, g_tab[i].alloc_count, 5);
            S_WRITE("  "); write_rnum(fd, g_tab[i].evict_count, 7);
            S_WRITE("\n");
        }

        /* Show what to do next */
        S_WRITE("\n  To resolve addresses to source code:\n");
        S_WRITE("    ./resolve_leaks.sh Eagle_Main_unstripped\n");
        S_WRITE("  Or manually:\n");
        S_WRITE("    arm-fslc-linux-gnueabi-addr2line -e Eagle_Main_unstripped -f -C 0x<addr>\n");
        S_WRITE("    (For PIE: subtract base address from malloc_track_maps.txt first)\n");
    }

    /* ---- Output File Reference ---- */
    S_WRITE("\n================================================================\n");
    S_WRITE("  Output files produced during this run:\n");
    S_WRITE("    /tmp/malloc_track_log.txt      -- Snapshot history (all)\n");
    S_WRITE("    /tmp/malloc_track_dump.txt     -- Latest snapshot\n");
    S_WRITE("    /tmp/malloc_track_btrace.txt   -- Sampled backtraces\n");
    S_WRITE("    /tmp/malloc_track_maps.txt     -- Process memory map\n");
    S_WRITE("    /tmp/malloc_track_summary.txt  -- This file (final verdict)\n");
    if (g_target_caller) {
        S_WRITE("    /tmp/malloc_track_target_bt.txt -- Targeted backtraces\n");
    }
    S_WRITE("================================================================\n");

    #undef S_WRITE
    #undef S_NUM
    #undef S_HEX

    close(fd);
    g_in = 0;
}
