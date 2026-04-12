#include "malloc_track_internal.h"

/*
 * Runtime/bootstrap support for the malloc interposer.
 *
 * This file answers:
 *   - How do we find the real malloc/free without recursing?
 *   - How do we survive allocations that happen during dlsym()?
 *   - How do we resolve raw addresses to module+offset form?
 */

/*
 * Simple, manually implemented hex string parser.
 * We cannot use standard functions like `strtoul` or `sscanf` here easily because 
 * standard string functions sometimes allocate memory internally depending on the system, 
 * which could recursively call our intercepted malloc.
 * EXAMPLE: Given the string "0x7ffff7a0b000", this function manually shifts bits 
 * to return the numerical unsigned long value 140737347891200.
 */
unsigned long parse_hex_str(const char *s)
{
    unsigned long r = 0;
    if (!s) return 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2; // Skip "0x" prefix
    while (*s) {
        int c = *s++;
        if (c >= '0' && c <= '9')      r = (r << 4) | (unsigned long)(c - '0');
        else if (c >= 'a' && c <= 'f') r = (r << 4) | (unsigned long)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') r = (r << 4) | (unsigned long)(c - 'A' + 10);
        else break;
    }
    return r;
}

/*
 * Reads the Linux Memory Map from `/proc/self/maps`.
 * This gives us the starting and ending addresses of the executable and all loaded shared libraries.
 * We need this to convert a raw memory address (e.g., 0x401050) into something humans can map
 * back to source code (e.g., my_program + 0x1050).
 * 
 * IMPORTANT: It uses low-level `open()` and `read()` instead of `fopen()` because `fopen()` calls `malloc()`.
 * EXAMPLE: Reads a line like "7ffff7a0d000-7ffff7b95000 r-xp 00000000 /usr/lib/libc.so" and 
 * stores a record that `libc.so` spans from 0x7ffff7a0d000 to 0x7ffff7b95000.
 */
void parse_maps_table(void)
{
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return;
    char buf[8192];
    ssize_t n;
    char linebuf[512];
    int lpos = 0;
    g_maps_n = 0;

    // Read the file chunk by chunk
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        ssize_t i;
        for (i = 0; i < n && g_maps_n < MAX_MAP_ENTRIES; i++) {
            // Wait until a full line is assembled
            if (buf[i] == '\n' || lpos >= (int)sizeof(linebuf) - 1) {
                linebuf[lpos] = 0;
                
                // We only care about executable regions (marked with 'r-xp') where code runs
                if (lpos > 20 && strstr(linebuf, "r-xp")) {
                    unsigned long start = parse_hex_str(linebuf);
                    char *dash = strchr(linebuf, '-');
                    unsigned long end = dash ? parse_hex_str(dash + 1) : 0;
                    char *name = NULL;
                    char *p = linebuf + lpos - 1;
                    
                    // Parse the end of the line which contains the file path (e.g. /usr/lib/libc.so)
                    while (p > linebuf && *p != ' ' && *p != '\t') p--;
                    if (p > linebuf && *(p + 1) == '/') name = p + 1;

                    if (start && end && name) {
                        g_maps_tab[g_maps_n].start = start;
                        g_maps_tab[g_maps_n].end = end;

                        // Only take the base file name (strip folders) for cleaner logs
                        char *slash = name;
                        char *s;
                        for (s = name; *s; s++) {
                            if (*s == '/') slash = s + 1;
                        }

                        {
                            int nlen = 0;
                            for (s = slash; *s && nlen < 79; s++) {
                                g_maps_tab[g_maps_n].name[nlen++] = *s;
                            }
                            g_maps_tab[g_maps_n].name[nlen] = 0;
                        }
                        g_maps_n++;
                    }
                }
                lpos = 0; // Reset for next line
            } else {
                linebuf[lpos++] = buf[i];
            }
        }
    }
    close(fd);
}

/*
 * Takes a raw runtime memory address (e.g., 0x7ffff7a0b000) and figures out 
 * which library/module it belongs to and what its offset is within that module.
 * EXAMPLE: If `libc.so` is loaded at 0x7ffff7a0d000, and a crash or malloc request 
 * came from 0x7ffff7a0d050, this function subtracts the start address to output:
 * module: "libc.so", out_offset: 0x50.
 */
const char *resolve_map_addr(unsigned long addr, unsigned long *out_offset)
{
    int i;
    for (i = 0; i < g_maps_n; i++) {
        // If the address falls within the start and end bounds of this mapped library:
        if (addr >= g_maps_tab[i].start && addr < g_maps_tab[i].end) {
            *out_offset = addr - g_maps_tab[i].start;
            return g_maps_tab[i].name;
        }
    }
    *out_offset = addr;
    return "???"; // Module not found
}

/*
 * Checks if a pointer was given out from our static boot buffer.
 * EXAMPLE: If `p` points to memory inside `g_boot`, we know it is a temporary 
 * boot allocation and MUST NOT be passed to the real system `free()`.
 */
int is_boot_ptr(void *p)
{
    return (char *)p >= g_boot && (char *)p < g_boot + sizeof(g_boot);
}

/*
 * When the program first starts, the dynamic linker triggers malloc() calls BEFORE
 * we have even finished setting up our tool. Since we intercepted malloc, we CANNOT ask the
 * OS for memory yet (we don't know where the real malloc is!). 
 * So, we answer these first few early requests from a tiny pre-allocated static byte array.
 * EXAMPLE: During early boot, the OS might request 24 bytes. This function returns a pointer 
 * to the start of `g_boot`, and advances the internal `g_boot_off` by 24 (rounded up to 32 
 * for safe 8-byte CPU alignment).
 */
void *boot_alloc(size_t total)
{
    size_t off = g_boot_off;
    total = (total + 7) & ~(size_t)7; // Align the size request to an 8-byte boundary
    if (off + total <= sizeof(g_boot)) {
        g_boot_off = off + total;
        return g_boot + off;
    }
    return NULL; // Out of boot memory!
}

/*
 * The critical function that locates the REAL `malloc` provided by the C Standard Library.
 * Uses `dlsym(RTLD_NEXT)` which basically means "find the NEXT definition of this function 
 * in the linking chain that isn't me".
 * EXAMPLE: When the app calls our completely custom `malloc()`, we eventually have to ask 
 * the real OS for memory. We use `dlsym` to grab a pointer back to `/lib/libc.so`'s internal 
 * malloc, allowing us to act as a middle-man.
 */
void resolve(void)
{
    if (real_malloc) return; // We already found them.
    if (g_resolving) return; // Prevent infinite loop if dlsym itself calls malloc internally.
    
    g_resolving = 1;
    real_malloc = dlsym(RTLD_NEXT, "malloc");
    real_free = dlsym(RTLD_NEXT, "free");
    real_calloc = dlsym(RTLD_NEXT, "calloc");
    real_realloc = dlsym(RTLD_NEXT, "realloc");
    g_resolving = 0;
}

/*
 * Copies the /proc/self/maps file to a safe location once per run.
 * Memory maps can change slightly over time, but this gives a robust snapshot.
 * We use lazy-initialization so it only triggers upon the first actual dump.
 * EXAMPLE: Once the app reaches 500,000 mallocs for the first time, this function 
 * strictly uses system calls to safely clone `/proc/self/maps` into `/tmp/malloc_track_maps.txt` 
 * without causing internal allocations. Subsequent snapshots skip this (since `g_maps_done` = 1).
 */
void capture_maps_lazy(void)
{
    if (g_maps_done) return;
    g_maps_done = 1;

    {
        int src = open("/proc/self/maps", O_RDONLY);
        if (src < 0) return;
        {
            int dst = open(MAPS_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (dst < 0) {
                close(src);
                return;
            }
            {
                // Simple buffered copy using low level read/write system calls
                char buf[1024];
                ssize_t n;
                while ((n = read(src, buf, sizeof(buf))) > 0) {
                    (void)write(dst, buf, n);
                }
            }
            close(dst);
        }
        close(src);
    }
}