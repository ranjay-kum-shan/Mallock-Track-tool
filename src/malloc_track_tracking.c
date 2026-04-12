#include "malloc_track_internal.h"

/*
 * Tracking and reporting logic for malloc_track.
 *
 * This file owns the data-path after an allocation reaches the tracker:
 *   pointer map -> caller stats -> optional backtrace -> periodic snapshot
 */

/*
 * A fast, simple hash function for memory pointers.
 * Pointers are usually aligned to 8 or 16 bytes, so we discard the lowest 3 bits.
 * The XORs and multiplication help scramble the bits so that even sequential 
 * allocations distribute evenly across the hash map.
 * EXAMPLE: `ptr_hash(0x7fff4010)` might predictably map to array index slot `48,512`. 
 * Later, `free(0x7fff4010)` will run this hash again, instantly checking slot `48,512` 
 * to find the data instead of scanning linearly through 2 million items.
 */
static inline unsigned long ptr_hash(unsigned long p)
{
    p >>= 3;
    p ^= (p >> 16);
    p *= 0x45d9f3b; // Magic prime multiplier for hashing
    p ^= (p >> 16);
    return p & PTR_MAP_MASK;
}

/*
 * Inserts a new allocation into our global tracking Hash Map.
 * Uses 'linear probing' to handle collisions (if two pointers hash to the same slot,
 * look at the next slot, and the next, up to 4 times).
 * EXAMPLE: We want to track `0xABCD`. `ptr_hash(0xABCD)` spits out slot 10. If slot 10 
 * is empty, we store it. If slot 10 is occupied by an older unfreed pointer, we check 11, 
 * then 12, then 13. If all 4 are occupied by active pointers (a severe collision), we 
 * forcefully evict slot 10's old pointer out of our system to make room for `0xABCD`.
 */
static void pmap_insert(unsigned long ptr, unsigned long caller, unsigned long sz)
{
    unsigned long idx = ptr_hash(ptr);
    int probe;
    for (probe = 0; probe < 4; probe++) {
        unsigned long slot = (idx + probe) & PTR_MAP_MASK;
        // If slot is empty (ptr == 0) or we are somehow replacing the exact same pointer:
        if (g_pmap[slot].ptr == 0 || g_pmap[slot].ptr == ptr) {
            if (g_pmap[slot].ptr == 0) g_pmap_used++;
            g_pmap[slot].ptr = ptr;
            g_pmap[slot].caller = caller;
            g_pmap[slot].size = sz;
            return;
        }
    }

    // Hash map slot and the next 3 neighbors are full (collision!).
    // We forcibly evict the oldest entry in this slot to make room for the new one.
    g_pmap_collisions++;
    {
        unsigned long slot = idx;
        unsigned long evicted_caller = g_pmap[slot].caller;
        int ei;
        
        // Find the caller who owned the evicted pointer and increment their evict_count
        for (ei = 0; ei < g_n; ei++) {
            if (g_tab[ei].caller == evicted_caller) {
                g_tab[ei].evict_count++;
                break;
            }
        }
        
        // Overwrite with the new data
        g_pmap[slot].ptr = ptr;
        g_pmap[slot].caller = caller;
        g_pmap[slot].size = sz;
    }
}

/*
 * Removes a pointer from the Hash Map (called when memory is freed).
 * Returns 1 if the pointer was found and successfully removed, 0 otherwise.
 * EXAMPLE: `free(0xABCD)` is called. `ptr_hash` points us straight to slot 10. We see 
 * `0xABCD` sitting there, extract who originally allocated it (so we can update their 
 * individual stats), clear the array slot to `0`, and return `1` for success.
 */
static int pmap_remove(unsigned long ptr, unsigned long *out_caller, unsigned long *out_sz)
{
    unsigned long idx = ptr_hash(ptr);
    int probe;
    for (probe = 0; probe < 4; probe++) {
        unsigned long slot = (idx + probe) & PTR_MAP_MASK;
        if (g_pmap[slot].ptr == ptr) {
            // Found it! Pass the caller and size back out so we can update statistics.
            *out_caller = g_pmap[slot].caller;
            *out_sz = g_pmap[slot].size;
            
            // Clear the slot
            g_pmap[slot].ptr = 0;
            g_pmap[slot].caller = 0;
            g_pmap[slot].size = 0;
            g_pmap_used--;
            return 1;
        }
        // If we hit an empty slot, there's no point checking further.
        if (g_pmap[slot].ptr == 0) break;
    }
    // Pointer not found (might have been evicted earlier due to collisions)
    return 0;
}

/*
 * --------------------------------------------------------------------------
 * The following functions (bt_write_hex, bt_write_dec, write_ralign, etc.) 
 * are custom string formatters.
 * We CANNOT use standard `printf`, `sprintf`, or `<iostream>` functions 
 * because they often call `malloc` deep inside libc to allocate string buffers.
 * Since we are currently INTERCEPTING malloc, calling printf here would cause 
 * an infinite recursive loop and crash the program. 
 * Therefore, we write raw text directly to file descriptors (fd) using `write`.
 * --------------------------------------------------------------------------
 */

static void bt_write_hex(int fd, unsigned long v)
{
    char hb[12] = "0x00000000";
    int i;
    for (i = 9; i >= 2; i--) {
        int d = v & 0xF;
        hb[i] = d < 10 ? '0' + d : 'a' + d - 10;
        v >>= 4;
    }
    (void)write(fd, hb, 10);
}

static void bt_write_dec(int fd, unsigned long v)
{
    char nb[24];
    int p = 23;
    nb[p] = 0;
    if (v == 0) nb[--p] = '0';
    else while (v > 0) { nb[--p] = '0' + (v % 10); v /= 10; }
    (void)write(fd, nb + p, 23 - p);
}

static void bt_write_frames(int fd, void **bt, int n,
                            unsigned long caller, size_t sz,
                            unsigned long sample_num, const char *prefix)
{
    (void)write(fd, prefix, strlen(prefix));
    bt_write_dec(fd, sample_num);
    (void)write(fd, " alloc#", 7);
    bt_write_dec(fd, g_cnt);
    (void)write(fd, " caller=", 8);
    bt_write_hex(fd, caller);

    {
        unsigned long coff;
        const char *cmod = resolve_map_addr(caller, &coff);
        (void)write(fd, " (", 2);
        (void)write(fd, cmod, strlen(cmod));
        (void)write(fd, "+", 1);
        bt_write_hex(fd, coff);
        (void)write(fd, ")", 1);
    }
    (void)write(fd, " sz=", 4);
    bt_write_dec(fd, sz);
    (void)write(fd, " depth=", 7);
    bt_write_dec(fd, (unsigned long)n);
    (void)write(fd, "\n", 1);

    {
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
    }
    (void)write(fd, "\n", 1);
}

/*
 * Captures a full stack backtrace periodically to help debug where memory is allocated.
 * `backtrace()` is a libc function that walks up the current call stack.
 * EXAMPLE: If allocation #10,000 matches our sample interval, `backtrace()` halts execution 
 * momentarily, inspects CPU registers, and figures out we are sitting in `malloc`, which 
 * was called by `InitSystem()`, which was called by `main()`. It then dumps this text to disk.
 */
void sample_backtrace(unsigned long caller, size_t sz)
{
    if (g_bt_samples >= BT_MAX_SAMPLES) return;

    {
        void *bt[BT_DEPTH];
        int depth = cfg_bt_depth < BT_DEPTH ? cfg_bt_depth : BT_DEPTH;
        // Collect the call stack into `bt`
        int n = backtrace(bt, depth);
        int fd;
        if (n < 3) return; // Ignore very short/broken stacks

        g_bt_samples++;
        fd = open(BT_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0) return;
        bt_write_frames(fd, bt, n, caller, sz, g_bt_samples, "BT#");
        close(fd);
    }
}

void targeted_backtrace(unsigned long caller, size_t sz)
{
    if (g_target_bt_count >= TARGET_BT_MAX) return;

    {
        void *bt[BT_DEPTH];
        int depth = cfg_bt_depth < BT_DEPTH ? cfg_bt_depth : BT_DEPTH;
        int n = backtrace(bt, depth);
        int fd;
        if (n < 3) return;

        g_target_bt_count++;
        fd = open(TARGET_BT_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0) return;
        bt_write_frames(fd, bt, n, caller, sz, g_target_bt_count, "TGT#");
        close(fd);
    }
}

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
    return -1;
}

static int fmt_comma(char *out, unsigned long val)
{
    if (val == 0) { out[0] = '0'; return 1; }
    {
        char tmp[28];
        int ti = 27;
        int digits = 0;
        while (val > 0) {
            if (digits > 0 && digits % 3 == 0) tmp[--ti] = ',';
            tmp[--ti] = '0' + (val % 10);
            val /= 10;
            digits++;
        }
        {
            int len = 27 - ti;
            memcpy(out, tmp + ti, len);
            return len;
        }
    }
}

static void write_ralign(int fd, const char *str, int len, int width)
{
    int pad = width - len;
    if (pad > 0) {
        const char *spaces = "                                ";
        while (pad > 32) { (void)write(fd, spaces, 32); pad -= 32; }
        if (pad > 0) (void)write(fd, spaces, pad);
    }
    (void)write(fd, str, len);
}

static void write_lalign(int fd, const char *str, int width)
{
    int len = (int)strlen(str);
    if (len <= width) {
        (void)write(fd, str, len);
        {
            int pad = width - len;
            const char *spaces = "                                ";
            while (pad > 32) { (void)write(fd, spaces, 32); pad -= 32; }
            if (pad > 0) (void)write(fd, spaces, pad);
        }
    } else {
        (void)write(fd, str, width - 2);
        (void)write(fd, "..", 2);
    }
}

static void write_rnum(int fd, unsigned long val, int width)
{
    char buf[28];
    int len = fmt_comma(buf, val);
    write_ralign(fd, buf, len, width);
}

static void write_rdelta(int fd, long val, int width)
{
    char buf[29];
    int len = 0;
    buf[len++] = (val < 0) ? '-' : '+';
    {
        unsigned long abs_val = (val < 0) ? (unsigned long)(-val) : (unsigned long)val;
        len += fmt_comma(buf + 1, abs_val);
    }
    write_ralign(fd, buf, len, width);
}

static void write_dashes(int fd, int width)
{
    write_ralign(fd, "--", 2, width);
}

static void write_size(int fd, unsigned long bytes, int width)
{
    char buf[32];
    int len;
    if (bytes >= 1048576) {
        unsigned long mb = bytes / 1048576;
        unsigned long frac = ((bytes % 1048576) * 10) / 1048576;
        len = fmt_comma(buf, mb);
        buf[len++] = '.';
        buf[len++] = '0' + (char)(frac % 10);
        buf[len++] = ' ';
        buf[len++] = 'M';
        buf[len++] = 'B';
    } else {
        unsigned long kb = bytes / 1024;
        if (kb == 0 && bytes > 0) kb = 1;
        len = fmt_comma(buf, kb);
        buf[len++] = ' ';
        buf[len++] = 'K';
        buf[len++] = 'B';
    }
    write_ralign(fd, buf, len, width);
}

static void write_size_delta(int fd, long val, int width)
{
    char buf[32];
    int len = 0;
    buf[len++] = (val < 0) ? '-' : '+';
    {
        unsigned long ab = (val < 0) ? (unsigned long)(-val) : (unsigned long)val;
        if (ab >= 1048576) {
            unsigned long mb = ab / 1048576;
            unsigned long frac = ((ab % 1048576) * 10) / 1048576;
            len += fmt_comma(buf + len, mb);
            buf[len++] = '.';
            buf[len++] = '0' + (char)(frac % 10);
            buf[len++] = ' ';
            buf[len++] = 'M';
            buf[len++] = 'B';
        } else {
            unsigned long kb = ab / 1024;
            if (kb == 0 && ab > 0) kb = 1;
            len += fmt_comma(buf + len, kb);
            buf[len++] = ' ';
            buf[len++] = 'K';
            buf[len++] = 'B';
        }
    }
    write_ralign(fd, buf, len, width);
}

static void write_pct(int fd, unsigned long num, unsigned long den, int width)
{
    char buf[8];
    int len = 0;
    if (den == 0) {
        buf[len++] = '-';
        buf[len++] = '-';
    } else {
        unsigned long pct = (num * 100) / den;
        if (pct >= 100) {
            buf[len++] = '1';
            buf[len++] = '0';
            buf[len++] = '0';
        } else if (pct >= 10) {
            buf[len++] = '0' + (char)(pct / 10);
            buf[len++] = '0' + (char)(pct % 10);
        } else {
            buf[len++] = '0' + (char)(pct % 10);
        }
        buf[len++] = '%';
    }
    write_ralign(fd, buf, len, width);
}

static void write_avg_sz(int fd, unsigned long bytes, int width)
{
    char buf[16];
    int len;
    if (bytes >= 10240) {
        len = fmt_comma(buf, bytes / 1024);
        buf[len++] = ' ';
        buf[len++] = 'K';
        buf[len++] = 'B';
    } else {
        len = fmt_comma(buf, bytes);
        buf[len++] = ' ';
        buf[len++] = 'B';
    }
    write_ralign(fd, buf, len, width);
}

/*
 * --------------------------------------------------------------------------
 * CORE TRACKING ENGINE
 * --------------------------------------------------------------------------
 */

/*
 * Called for EVERY SINGLE memory allocation in the program.
 * EXAMPLE: When `malloc(50)` runs, this function locks multithreading, bumps total allocations 
 * +1, adds 50 bytes to global usage, tracks the pointer in the hashmap, credits the specific 
 * Caller with 50 bytes, and if we hit an interval like #500,000, triggers a massive 
 * bubble sort to write the Top Leakers table out to disk.
 */
void record_alloc(unsigned long caller, unsigned long ptr, size_t sz)
{
    // Use mutex locks because multi-threaded programs will call malloc simultaneously!
    pthread_mutex_lock(&g_mtx);

    // Global stats
    g_cnt++;
    g_bytes += sz;
    g_dump_cnt++;

    // Track the individual pointer so we can untrack it later during free()
    pmap_insert(ptr, caller, sz);

    // Track statistics for the specific caller (the function that asked for memory)
    {
        int idx = find_or_add_caller(caller);
        if (idx >= 0) {
            g_tab[idx].alloc_count++;
            g_tab[idx].alloc_bytes += sz;
            g_tab[idx].live_count++;
            g_tab[idx].live_bytes += sz;
        }
    }

    // Every time we hit the interval threshold (e.g. 500,000 allocations),
    // we take a snapshot of the current state of memory and log it.
    if (g_dump_cnt >= cfg_dump_interval) {
        unsigned long elapsed;
        unsigned long vmdata_kb = 0;
        int a;
        int b;

        g_dump_cnt = 0;
        g_snap_num++;
        
        // Ensure we have a copy of the OS memory maps so we can resolve addresses
        capture_maps_lazy();

        {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            {
                unsigned long now_sec = (unsigned long)ts.tv_sec;
                if (g_start_sec == 0) g_start_sec = now_sec;
                elapsed = now_sec - g_start_sec;
            }
        }

        {
            int sfd = open("/proc/self/status", O_RDONLY);
            if (sfd >= 0) {
                char sbuf[4096];
                ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
                close(sfd);
                if (sn > 0) {
                    char *vp;
                    sbuf[sn] = 0;
                    vp = strstr(sbuf, "VmData:");
                    if (vp) {
                        vp += 7;
                        while (*vp == ' ' || *vp == '\t') vp++;
                        while (*vp >= '0' && *vp <= '9') {
                            vmdata_kb = vmdata_kb * 10 + (*vp - '0');
                            vp++;
                        }
                    }
                }
            }
        }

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

        {
            #define WRITE_STR(fd, s) do { const char *_s = (s); \
                (void)write(fd, _s, strlen(_s)); } while(0)
            #define NUM_W(fd, v) do { \
                char _nb[24]; int _p = 23; unsigned long _v = (v); _nb[_p] = 0; \
                if (_v == 0) _nb[--_p] = '0'; \
                else while (_v > 0) { _nb[--_p] = '0' + (_v % 10); _v /= 10; } \
                (void)write(fd, _nb + _p, 23 - _p); \
            } while(0)
            #define HEX_W(fd, v) do { \
                char _hb[12] = "0x00000000"; unsigned long _v = (v); int _i; \
                for (_i = 9; _i >= 2; _i--) { \
                    int _d = _v & 0xF; \
                    _hb[_i] = _d < 10 ? '0'+_d : 'a'+_d-10; _v >>= 4; \
                } \
                (void)write(fd, _hb, 10); \
            } while(0)

            int fds[2];
            int fi;
            int leak_cnt = 0;
            int suspect_cnt = 0;
            int growing_cnt = 0;
            int stable_cnt = 0;
            unsigned long total_leak_bytes_delta = 0;

            fds[0] = open(DUMP_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
            fds[1] = open(LATEST_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);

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

            for (fi = 0; fi < 2; fi++) {
                int fd = fds[fi];
                if (fd < 0) continue;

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

                            if (vmdata_kb > 0 && cfg_oom_ceiling_kb > vmdata_kb && bytes_per_min > 0) {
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
                WRITE_STR(fd, "  ----  ----------  ----------------"
                              "  ---------  --------  ----------  ----------"
                              "  ---------  ---------  -----  -------"
                              "  ------------\n");

                {
                    int top = g_n < 40 ? g_n : 40;
                    int i;
                    int row_num = 0;
                    for (i = 0; i < top; i++) {
                        long dlc = (long)(g_tab[i].live_count - g_tab[i].prev_live_count);
                        long dlb = (long)(g_tab[i].live_bytes - g_tab[i].prev_live_bytes);
                        if (g_snap_num > 2 && dlc == 0 && dlb == 0) continue;

                        row_num++;
                        {
                            unsigned long avg_sz = g_tab[i].alloc_count > 0
                                ? g_tab[i].alloc_bytes / g_tab[i].alloc_count : 0;
                            unsigned long mod_offset;
                            const char *mod_name = resolve_map_addr(g_tab[i].caller, &mod_offset);
                            write_rnum(fd, (unsigned long)row_num, 4);
                            WRITE_STR(fd, "  ");
                            HEX_W(fd, g_tab[i].caller);
                            WRITE_STR(fd, "  ");
                            write_lalign(fd, mod_name, 16);
                            WRITE_STR(fd, "  ");
                            write_rnum(fd, g_tab[i].live_count, 9);
                            WRITE_STR(fd, "  ");
                            if (g_snap_num <= 2) write_dashes(fd, 8);
                            else write_rdelta(fd, dlc, 8);
                            WRITE_STR(fd, "  ");
                            write_size(fd, g_tab[i].live_bytes, 10);
                            WRITE_STR(fd, "  ");
                            if (g_snap_num <= 2) write_dashes(fd, 10);
                            else write_size_delta(fd, dlb, 10);
                            WRITE_STR(fd, "  ");
                            write_rnum(fd, g_tab[i].alloc_count, 9);
                            WRITE_STR(fd, "  ");
                            write_rnum(fd, g_tab[i].free_count, 9);
                            WRITE_STR(fd, "  ");
                            write_pct(fd, g_tab[i].free_count, g_tab[i].alloc_count, 5);
                            WRITE_STR(fd, "  ");
                            write_avg_sz(fd, avg_sz, 7);

                            if (g_snap_num <= 2) WRITE_STR(fd, "  baseline");
                            else if (dlb > 100000) WRITE_STR(fd, "  *** LEAK ***");
                            else if (dlb > 10000) WRITE_STR(fd, "  * suspect *");
                            else if (dlb > 0 && dlc > 0) WRITE_STR(fd, "  ~ growing ~");
                            else WRITE_STR(fd, "  ok");
                            WRITE_STR(fd, "\n");
                        }
                    }
                }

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

            #undef WRITE_STR
            #undef NUM_W
            #undef HEX_W
        }

        for (a = 0; a < g_n; a++) {
            g_tab[a].prev_live_count = g_tab[a].live_count;
            g_tab[a].prev_live_bytes = g_tab[a].live_bytes;
        }
    }

    pthread_mutex_unlock(&g_mtx);
}

/*
 * Called for EVERY SINGLE free() in the program.
 * EXAMPLE: When `free(0x123)` runs, we pull `0x123` from `pmap_remove()`. It tells us 
 * that function `0x444` originally asked for 50 bytes. We lookup function `0x444` in our 
 * `g_tab` stats, subtract `50` from their active live bytes, decrease their active pointer 
 * count by 1, and unlock the thread.
 */
void record_free(unsigned long ptr)
{
    unsigned long caller;
    unsigned long sz;

    pthread_mutex_lock(&g_mtx);

    // If we successfully found this pointer in our tracking map:
    if (pmap_remove(ptr, &caller, &sz)) {
        int idx;
        g_free_cnt++;
        idx = find_or_add_caller(caller); // Find the original caller who requested it
        
        // Update their statistics downwards (they owe us one less allocation!)
        if (idx >= 0) {
            g_tab[idx].free_count++;
            g_tab[idx].free_bytes += sz;
            if (g_tab[idx].live_count > 0) g_tab[idx].live_count--;
            // Prevent underflow just in case we hit odd math
            if (g_tab[idx].live_bytes >= sz) g_tab[idx].live_bytes -= sz;
            else g_tab[idx].live_bytes = 0;
        }
    }

    pthread_mutex_unlock(&g_mtx);
}

void malloc_track_write_final_summary(void)
{
    struct timespec ts;
    unsigned long elapsed;
    int fd;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    {
        unsigned long now_sec = (unsigned long)ts.tv_sec;
        elapsed = (g_start_sec > 0) ? (now_sec - g_start_sec) : 0;
    }

    fd = open(SUMMARY_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;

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

    {
        int a;
        int b;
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

    {
        int leaker_count = 0;
        unsigned long total_leaked_bytes = 0;
        int i;
        for (i = 0; i < g_n; i++) {
            if (g_tab[i].live_count > 100 && g_tab[i].live_bytes > 1024) {
                leaker_count++;
                total_leaked_bytes += g_tab[i].live_bytes;
            }
        }

        if (leaker_count == 0) {
            S_WRITE("  VERDICT: CLEAN -- No significant leaks at exit.\n");
            S_WRITE("  All allocated memory was accounted for.\n\n");
        } else {
            S_WRITE("  VERDICT: LEAKS DETECTED -- ");
            S_NUM((unsigned long)leaker_count);
            S_WRITE(" caller(s) hold ");
            write_size(fd, total_leaked_bytes, 0);
            S_WRITE(" at exit.\n\n");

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

            {
                int shown = 0;
                for (i = 0; i < g_n && shown < 20; i++) {
                    if (g_tab[i].live_count < 10 && g_tab[i].live_bytes < 512) continue;

                    shown++;
                    {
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
                }
            }

            S_WRITE("\n  To resolve addresses to source code:\n");
            S_WRITE("    ./resolve_leaks.sh Eagle_Main_unstripped\n");
            S_WRITE("  Or manually:\n");
            S_WRITE("    arm-fslc-linux-gnueabi-addr2line -e Eagle_Main_unstripped -f -C 0x<addr>\n");
            S_WRITE("    (For PIE: subtract base address from malloc_track_maps.txt first)\n");
        }
    }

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
}