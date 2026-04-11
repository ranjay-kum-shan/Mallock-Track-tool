#include "malloc_track_internal.h"

/*
 * Runtime/bootstrap support for the malloc interposer.
 *
 * This file answers:
 *   - How do we find the real malloc/free without recursing?
 *   - How do we survive allocations that happen during dlsym()?
 *   - How do we resolve raw addresses to module+offset form?
 */

unsigned long parse_hex_str(const char *s)
{
    unsigned long r = 0;
    if (!s) return 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        int c = *s++;
        if (c >= '0' && c <= '9')      r = (r << 4) | (unsigned long)(c - '0');
        else if (c >= 'a' && c <= 'f') r = (r << 4) | (unsigned long)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') r = (r << 4) | (unsigned long)(c - 'A' + 10);
        else break;
    }
    return r;
}

void parse_maps_table(void)
{
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return;
    char buf[8192];
    ssize_t n;
    char linebuf[512];
    int lpos = 0;
    g_maps_n = 0;

    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        ssize_t i;
        for (i = 0; i < n && g_maps_n < MAX_MAP_ENTRIES; i++) {
            if (buf[i] == '\n' || lpos >= (int)sizeof(linebuf) - 1) {
                linebuf[lpos] = 0;
                if (lpos > 20 && strstr(linebuf, "r-xp")) {
                    unsigned long start = parse_hex_str(linebuf);
                    char *dash = strchr(linebuf, '-');
                    unsigned long end = dash ? parse_hex_str(dash + 1) : 0;
                    char *name = NULL;
                    char *p = linebuf + lpos - 1;
                    while (p > linebuf && *p != ' ' && *p != '\t') p--;
                    if (p > linebuf && *(p + 1) == '/') name = p + 1;

                    if (start && end && name) {
                        g_maps_tab[g_maps_n].start = start;
                        g_maps_tab[g_maps_n].end = end;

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
                lpos = 0;
            } else {
                linebuf[lpos++] = buf[i];
            }
        }
    }
    close(fd);
}

const char *resolve_map_addr(unsigned long addr, unsigned long *out_offset)
{
    int i;
    for (i = 0; i < g_maps_n; i++) {
        if (addr >= g_maps_tab[i].start && addr < g_maps_tab[i].end) {
            *out_offset = addr - g_maps_tab[i].start;
            return g_maps_tab[i].name;
        }
    }
    *out_offset = addr;
    return "???";
}

int is_boot_ptr(void *p)
{
    return (char *)p >= g_boot && (char *)p < g_boot + sizeof(g_boot);
}

void *boot_alloc(size_t total)
{
    size_t off = g_boot_off;
    total = (total + 7) & ~(size_t)7;
    if (off + total <= sizeof(g_boot)) {
        g_boot_off = off + total;
        return g_boot + off;
    }
    return NULL;
}

void resolve(void)
{
    if (real_malloc) return;
    if (g_resolving) return;
    g_resolving = 1;
    real_malloc = dlsym(RTLD_NEXT, "malloc");
    real_free = dlsym(RTLD_NEXT, "free");
    real_calloc = dlsym(RTLD_NEXT, "calloc");
    real_realloc = dlsym(RTLD_NEXT, "realloc");
    g_resolving = 0;
}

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