/*
 * malloc_track.c -- exported allocation interceptors and lifecycle.
 *
 * This is now the shortest path through the tool:
 *   1. Constructor reads runtime config and prepares address resolution.
 *   2. malloc/free/new entrypoints capture the caller and delegate tracking.
 *   3. Destructor writes the final verdict.
 *
 * For the supporting mechanics, read next:
 *   - malloc_track_runtime.c   (bootstrap, dlsym, maps)
 *   - malloc_track_tracking.c  (pointer map, snapshots, reports)
 */

#include "malloc_track_internal.h"

unsigned long cfg_dump_interval = DUMP_INTERVAL;
unsigned long cfg_bt_sample_rate = BT_SAMPLE_RATE;
int cfg_bt_depth = BT_DEPTH;
unsigned long cfg_oom_ceiling_kb = 512 * 1024;

ptr_entry_t g_pmap[PTR_MAP_SIZE];
unsigned long g_pmap_used = 0;
unsigned long g_pmap_collisions = 0;

entry_t g_tab[MAX_CALLERS];
int g_n = 0;

unsigned long g_cnt = 0;
unsigned long g_free_cnt = 0;
unsigned long g_bytes = 0;
unsigned long g_dump_cnt = 0;
unsigned long g_snap_num = 0;
unsigned long g_start_sec = 0;
pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

void *(*real_malloc)(size_t) = NULL;
void (*real_free)(void *) = NULL;
void *(*real_calloc)(size_t, size_t) = NULL;
void *(*real_realloc)(void *, size_t) = NULL;

unsigned long g_bt_samples = 0;
unsigned long g_target_caller = 0;
unsigned long g_target_bt_count = 0;

map_entry_t g_maps_tab[MAX_MAP_ENTRIES];
int g_maps_n = 0;

volatile int g_in = 0;
char g_boot[BOOT_BUF_SIZE];
volatile size_t g_boot_off = 0;
volatile int g_resolving = 0;
volatile int g_maps_done = 0;

/*
 * Helper function used by all allocation interceptors to perform actual tracking.
 * It uses the 'g_in' volatile flag as a re-entrancy / recursion guard.
 * EXAMPLE: If a program runs `malloc(1024)`, this function is called immediately after 
 * memory is grabbed. It safely records "Address 0x401050 requested 1024 bytes", and briefly 
 * flags `g_in = 1` so that if the recording process itself needs memory, it won't infinite-loop.
 */
static void track_allocation_if_needed(unsigned long caller, void *ptr, size_t size)
{
    // If the pointer is NULL or we are already executing tracking logic (recursion), do nothing.
    if (!ptr || g_in) return;

    // Set a flag: any allocations made between here and g_in = 0 will be IGNORED.
    g_in = 1;
    
    // Core tracking action
    record_alloc(caller, (unsigned long)ptr, size);
    
    // Every Nth allocation, capture a snapshot of the call stack (unless max reached)
    if (g_cnt % cfg_bt_sample_rate == 0 && g_bt_samples < BT_MAX_SAMPLES) {
        sample_backtrace(caller, size);
    }
    
    // If targeted backtracing is active for this SPECIFIC caller, capture it
    if (g_target_caller && caller == g_target_caller && g_target_bt_count < TARGET_BT_MAX) {
        targeted_backtrace(caller, size);
    }
    
    g_in = 0; // Release recursion guard
}

/*
 * Helper function for processing memory release.
 * EXAMPLE: The program calls `free(0x7ffff7b)`. This function is invoked, guards against 
 * recursion by setting `g_in = 1`, and tells the tracking engine to remove `0x7ffff7b` 
 * from the active live-pointer map.
 */
static void track_free_if_needed(void *ptr)
{
    if (g_in) return;
    g_in = 1; // Guard against recursion while tracking
    record_free((unsigned long)ptr);
    g_in = 0;
}

/*
 * This function is tagged as a constructor, meaning the Operating System runs it 
 * automatically as the shared library is loaded, BEFORE main() starts.
 * It is used for setting up environment variables and initialization.
 * EXAMPLE: If the user launches the application via `MALLOC_TRACK_INTERVAL=1000 ./my_app`, 
 * this constructor wakes up, parses `1000`, and overrides the hardcoded `DUMP_INTERVAL` 
 * before `my_app` ever executes its first instruction.
 */
__attribute__((constructor))
static void malloc_track_init(void)
{
    // Parse the MALLOC_TRACK_INTERVAL setting from environment, replacing DUMP_INTERVAL
    const char *env_interval = getenv("MALLOC_TRACK_INTERVAL");
    if (env_interval) {
        unsigned long v = 0;
        const char *p = env_interval;
        // Simple manual string-to-int parser (avoiding atoi -> malloc calls)
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
        if (v >= 10000) cfg_dump_interval = v;
    }

    // Parse the backtrace sample rate
    {
        const char *env_rate = getenv("MALLOC_TRACK_SAMPLE_RATE");
        if (env_rate) {
            unsigned long v = 0;
            const char *p = env_rate;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (v >= 100) cfg_bt_sample_rate = v;
        }
    }

    // Parse the backtrace depth (how many functions deep to capture)
    {
        const char *env_depth = getenv("MALLOC_TRACK_BT_DEPTH");
        if (env_depth) {
            int v = 0;
            const char *p = env_depth;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (v >= 4 && v <= 32) cfg_bt_depth = v;
        }
    }

    // Parse Out Of Memory ceiling warning threshold (Virtual Memory Data constraint)
    {
        const char *env_ceiling = getenv("MALLOC_TRACK_OOM_CEILING_KB");
        if (env_ceiling) {
            unsigned long v = 0;
            const char *p = env_ceiling;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (v > 0) cfg_oom_ceiling_kb = v;
        }
    }

    // Target a specific memory address to watch exclusively for deeper debugging
    {
        const char *tgt = getenv("MALLOC_TRACK_TARGET");
        if (tgt) {
            g_target_caller = parse_hex_str(tgt);
        }
    }

    // Parse /proc/self/maps immediately upon startup so we know the base addresses
    parse_maps_table();

    // If targeted backtracing is enabled, initialize its output file with a header
    if (g_target_caller) {
        // Use Linux raw open()/write() system calls instead of fopen/printf to avoid triggering
        // unexpected backend memory allocations when standard I/O systems initialize.
        int fd = open(TARGET_BT_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            const char *hdr = "=== TARGETED BACKTRACE MODE ===\nTarget caller: ";
            char hb[12] = "0x00000000";
            unsigned long v = g_target_caller;
            int hi;
            (void)write(fd, hdr, strlen(hdr));
            // Convert target_caller to hex string and write it out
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

/*
 * OVERRIDE FOR malloc()
 * Any request for memory across the entire program routes through here when the library is preloaded.
 * EXAMPLE: The standard `char *x = malloc(50);` triggers this function. It fetches 50 bytes 
 * from the real OS allocator, asks `__builtin_return_address(0)` who asked for it, passes 
 * those stats to our tracker, and transparently returns the 50 bytes to the user.
 */
void *malloc(size_t size)
{
    void *p;
    resolve(); // Ensure we know where the 'real' malloc is
    
    if (!real_malloc) {
        // We are so early in the load process that dlsym hasn't found malloc yet.
        // Hand out tiny chunks of memory from our statically allocated local fallback buffer.
        return boot_alloc(size);
    }
    
    // Get real memory
    p = real_malloc(size);
    
    // __builtin_return_address(0) tells us exactly what instruction requested this memory
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

/*
 * OVERRIDE FOR free()
 * EXAMPLE: `free(x);` triggers this. If `x` was handed out during early boot (from `g_boot`), 
 * it is ignored. Otherwise, we inform our tracker the memory is released, and we pass `x` 
 * on to the real system `free()`.
 */
void free(void *ptr)
{
    if (!ptr) return;
    
    // If the pointer belongs to our bootstrap buffer, ignore it. (Our buffer cannot be freed)
    if (is_boot_ptr(ptr)) return;
    
    resolve();
    track_free_if_needed(ptr); // Mark the pointer as returned natively in our tracker
    if (real_free) real_free(ptr);
}

/*
 * OVERRIDE FOR calloc()
 * Allocates and zeroes out memory.
 * EXAMPLE: `calloc(5, 10)` asks for 5 chunks of 10 bytes (50 bytes total) filled with zeros. 
 * This processes the total math, tracks the caller, and returns the zeroed memory block.
 */
void *calloc(size_t n, size_t sz)
{
    void *p;
    size_t total = n * sz;

    if (!real_calloc) {
        resolve();
        if (!real_calloc) {
            // Still finding the real calloc, give out fallback buffer, and zero it manually.
            p = boot_alloc(total);
            if (p) memset(p, 0, total);
            return p;
        }
    }

    p = real_calloc(n, sz);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, total);
    return p;
}

/*
 * OVERRIDE FOR realloc()
 * Reallocation can resize memory block, moving the data if needed.
 * EXAMPLE: `realloc(x, 200)` expands a previous buffer `x` to 200 bytes. This triggers 
 * our tracker to register a purely conceptual `free(x)` from our logs, immediately followed 
 * by a new `malloc(200)` for the new, potentially relocated pointer.
 */
void *realloc(void *ptr, size_t size)
{
    void *p;
    
    // If we're reallocating memory given by our early fallback buffer:
    if (is_boot_ptr(ptr)) {
        resolve();
        if (real_malloc) {
            // Give them real system memory, copy data out from the fallback, and return
            p = real_malloc(size);
            if (p) memcpy(p, ptr, size);
            return p;
        }
        return boot_alloc(size);
    }

    resolve();
    if (!real_realloc) return boot_alloc(size);

    if (ptr) {
        // Technically, a successful realloc invalidates the old pointer
        track_free_if_needed(ptr);
    }
    
    p = real_realloc(ptr, size);
    
    // Track the new pointer, even if it happens to be the same address (with diff size)
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

/*
 * OVERRIDE FOR C++ 'operator new(unsigned int)'
 * Many C++ applications use new instead of malloc. Intercepting the mangled name 'Znwj'
 * allows tracking raw object instantiation.
 * EXAMPLE: Calling `new MyClass()` in C++ fundamentally calls `_Znwj` to get raw bytes 
 * before running the constructor. This catches that raw byte request exactly like a `malloc`.
 */
void *_Znwj(unsigned int size)
{
    void *p;
    resolve();
    if (!real_malloc) return boot_alloc(size);
    p = real_malloc(size);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

/*
 * OVERRIDE FOR C++ 'operator new[](unsigned int)'
 * Intercepting the mangled name 'Znaj' for new array instantiations.
 * EXAMPLE: `new int[50]` calls `_Znaj`. We track it exactly like a `malloc`.
 */
void *_Znaj(unsigned int size)
{
    void *p;
    resolve();
    if (!real_malloc) return boot_alloc(size);
    p = real_malloc(size);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

/*
 * This function handles cleanup and is triggered by the OS when the process is terminating.
 * EXAMPLE: When the user presses CTRL+C or the app finishes `main()`, this destructor fires. 
 * It forcibly takes one final, clean sweep of memory and writes out the `SUMMARY_FILE` 
 * to show exactly what leaked at exist.
 */
__attribute__((destructor))
static void malloc_track_fini(void)
{
    if (g_in) return;
    g_in = 1;
    // Summarize the final leaked allocations right before the program exists.
    malloc_track_write_final_summary();
    g_in = 0;
}