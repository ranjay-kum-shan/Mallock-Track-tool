#ifndef MALLOC_TRACK_INTERNAL_H
#define MALLOC_TRACK_INTERNAL_H

#define _GNU_SOURCE

#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/*
 * Shared internal header for the malloc_track interposer.
 *
 * Reading order for newcomers:
 *   1. malloc_track.c           -- entrypoints, globals, lifecycle
 *   2. malloc_track_runtime.c   -- bootstrap allocation, dlsym, maps
 *   3. malloc_track_tracking.c  -- pointer tracking, backtraces, reports
 */

#define DUMP_INTERVAL  500000

#ifndef MAX_CALLERS
#define MAX_CALLERS    512
#endif

#define DEFAULT_OUTPUT_DIR "/tmp"

#define DUMP_FILE_NAME      "malloc_track_log.txt"
#define LATEST_FILE_NAME    "malloc_track_dump.txt"
#define MAPS_FILE_NAME      "malloc_track_maps.txt"
#define SUMMARY_FILE_NAME   "malloc_track_summary.txt"

#define BT_FILE_NAME        "malloc_track_btrace.txt"
#define BT_SAMPLE_RATE 10000
#define BT_MAX_SAMPLES 5000
#define BT_DEPTH       12

#define TARGET_BT_FILE_NAME "malloc_track_target_bt.txt"
#define TARGET_BT_MAX  50000

#ifndef PTR_MAP_BITS
#define PTR_MAP_BITS   21
#endif

#define PTR_MAP_SIZE   (1UL << PTR_MAP_BITS)
#define PTR_MAP_MASK   (PTR_MAP_SIZE - 1)
#define MAX_MAP_ENTRIES 256
#define BOOT_BUF_SIZE 8192
#define HEX_CHARS      ((int)(2 + (sizeof(unsigned long) * 2)))
#define HEX_BUF_SIZE   (HEX_CHARS + 1)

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

extern char g_output_dir[PATH_MAX];
extern char g_dump_file[PATH_MAX];
extern char g_latest_file[PATH_MAX];
extern char g_maps_file[PATH_MAX];
extern char g_summary_file[PATH_MAX];
extern char g_bt_file[PATH_MAX];
extern char g_target_bt_file[PATH_MAX];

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
void malloc_track_init_output_paths(void);
void parse_maps_table(void);
const char *resolve_map_addr(unsigned long addr, unsigned long *out_offset);
int is_boot_ptr(void *p);
void *boot_alloc(size_t total);
void resolve(void);
void capture_maps_lazy(void);
void write_hex_fd(int fd, unsigned long v);

void sample_backtrace(unsigned long caller, size_t sz);
void targeted_backtrace(unsigned long caller, size_t sz);
void record_alloc(unsigned long caller, unsigned long ptr, size_t sz);
void record_free(unsigned long ptr);
void malloc_track_write_final_summary(void);

#endif