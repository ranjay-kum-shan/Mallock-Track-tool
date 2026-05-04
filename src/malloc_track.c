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

char g_output_dir[PATH_MAX] = DEFAULT_OUTPUT_DIR;
char g_dump_file[PATH_MAX] = DEFAULT_OUTPUT_DIR "/" DUMP_FILE_NAME;
char g_latest_file[PATH_MAX] = DEFAULT_OUTPUT_DIR "/" LATEST_FILE_NAME;
char g_maps_file[PATH_MAX] = DEFAULT_OUTPUT_DIR "/" MAPS_FILE_NAME;
char g_summary_file[PATH_MAX] = DEFAULT_OUTPUT_DIR "/" SUMMARY_FILE_NAME;
char g_bt_file[PATH_MAX] = DEFAULT_OUTPUT_DIR "/" BT_FILE_NAME;
char g_target_bt_file[PATH_MAX] = DEFAULT_OUTPUT_DIR "/" TARGET_BT_FILE_NAME;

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

static void track_allocation_if_needed(unsigned long caller, void *ptr, size_t size)
{
    if (!ptr || g_in) return;

    g_in = 1;
    record_alloc(caller, (unsigned long)ptr, size);
    if (g_cnt % cfg_bt_sample_rate == 0 && g_bt_samples < BT_MAX_SAMPLES) {
        sample_backtrace(caller, size);
    }
    if (g_target_caller && caller == g_target_caller && g_target_bt_count < TARGET_BT_MAX) {
        targeted_backtrace(caller, size);
    }
    g_in = 0;
}

static void track_free_if_needed(void *ptr)
{
    if (g_in) return;
    g_in = 1;
    record_free((unsigned long)ptr);
    g_in = 0;
}

__attribute__((constructor))
static void malloc_track_init(void)
{
    malloc_track_init_output_paths();

    const char *env_interval = getenv("MALLOC_TRACK_INTERVAL");
    if (env_interval) {
        unsigned long v = 0;
        const char *p = env_interval;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
        if (v >= 10000) cfg_dump_interval = v;
    }

    {
        const char *env_rate = getenv("MALLOC_TRACK_SAMPLE_RATE");
        if (env_rate) {
            unsigned long v = 0;
            const char *p = env_rate;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (v >= 100) cfg_bt_sample_rate = v;
        }
    }

    {
        const char *env_depth = getenv("MALLOC_TRACK_BT_DEPTH");
        if (env_depth) {
            int v = 0;
            const char *p = env_depth;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (v >= 4 && v <= 32) cfg_bt_depth = v;
        }
    }

    {
        const char *env_ceiling = getenv("MALLOC_TRACK_OOM_CEILING_KB");
        if (env_ceiling) {
            unsigned long v = 0;
            const char *p = env_ceiling;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (v > 0) cfg_oom_ceiling_kb = v;
        }
    }

    {
        const char *tgt = getenv("MALLOC_TRACK_TARGET");
        if (tgt) {
            g_target_caller = parse_hex_str(tgt);
        }
    }

    parse_maps_table();

    if (g_target_caller) {
        int fd = open(g_target_bt_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            const char *hdr = "=== TARGETED BACKTRACE MODE ===\nTarget caller: ";
            (void)write(fd, hdr, strlen(hdr));
            write_hex_fd(fd, g_target_caller);
            (void)write(fd, "\n\n", 2);
            close(fd);
        }
    }
}

void *malloc(size_t size)
{
    void *p;
    resolve();
    if (!real_malloc) {
        return boot_alloc(size);
    }
    p = real_malloc(size);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

void free(void *ptr)
{
    if (!ptr) return;
    if (is_boot_ptr(ptr)) return;
    resolve();
    track_free_if_needed(ptr);
    if (real_free) real_free(ptr);
}

void *calloc(size_t n, size_t sz)
{
    void *p;
    size_t total = n * sz;

    if (!real_calloc) {
        resolve();
        if (!real_calloc) {
            p = boot_alloc(total);
            if (p) memset(p, 0, total);
            return p;
        }
    }

    p = real_calloc(n, sz);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, total);
    return p;
}

void *realloc(void *ptr, size_t size)
{
    void *p;
    if (is_boot_ptr(ptr)) {
        resolve();
        if (real_malloc) {
            p = real_malloc(size);
            if (p) memcpy(p, ptr, size);
            return p;
        }
        return boot_alloc(size);
    }

    resolve();
    if (!real_realloc) return boot_alloc(size);

    if (ptr) {
        track_free_if_needed(ptr);
    }
    p = real_realloc(ptr, size);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

void *_Znwj(unsigned int size)
{
    void *p;
    resolve();
    if (!real_malloc) return boot_alloc(size);
    p = real_malloc(size);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

void *_Znaj(unsigned int size)
{
    void *p;
    resolve();
    if (!real_malloc) return boot_alloc(size);
    p = real_malloc(size);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

void *_Znwm(size_t size)
{
    void *p;
    resolve();
    if (!real_malloc) return boot_alloc(size);
    p = real_malloc(size);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

void *_Znam(size_t size)
{
    void *p;
    resolve();
    if (!real_malloc) return boot_alloc(size);
    p = real_malloc(size);
    track_allocation_if_needed((unsigned long)__builtin_return_address(0), p, size);
    return p;
}

__attribute__((destructor))
static void malloc_track_fini(void)
{
    if (g_in) return;
    g_in = 1;
    malloc_track_write_final_summary();
    g_in = 0;
}