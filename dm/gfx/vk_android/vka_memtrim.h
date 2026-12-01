// PEANUTS(plus): the process's memory by kind and the cold-page pager (vka_memtrim.c), the parts free of Vulkan and of the system so the host's unit test
// (dm/host/tests/t_android_memtrim.c) checks them: /proc/self/maps and smaps lines by kind, /proc/meminfo, /proc/pressure/memory and /proc/self/status,
// the pager's pressure level and its per-chunk learning.
// Why a pager. Android's lmkd ends the foreground game when the system stalls on memory (PSI) at a scene load, while compressed swap (zram, about 3:1 for a game's
// data) sits mostly unused: the kernel moves anonymous pages there only under reclaim, and reclaim is what stalls. The pager moves guest pages nobody touched lately
// to zram before that, a few MiB at a time, while MemAvailable is low or the process is large. Nothing tells a process which of its pages are cold (no pagemap or
// idle page tracking for apps), so it learns: a 2 MiB chunk it paged out that comes back (mincore) between two visits is hot and left alone for twice as long each
// time. MADV_PAGEOUT never loses a byte (a touched page is read back from zram); only placed memory (kgsl), executable and stack ranges are never asked.
#ifndef VKA_MEMTRIM_H
#define VKA_MEMTRIM_H
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define VKMT_MIB (1ull << 20)
#define VKMT_CHUNK (2ull << 20)   // the pager's unit: 2 MiB of guest addresses

// ---------- Memory maps by kind ----------
enum {
    VKMT_G_ANON,     // the guest block's anonymous memory (guest RAM the CPU holds: heap, alias region, unplaced pools, stacks)
    VKMT_G_PLACED,   // the guest block's placed Vulkan memory (kgsl maps at the pools' addresses)
    VKMT_G_FILE,     // the guest block's file-backed pools (DM_MEM_FILEBACK: a shared map of an unlinked file) and any other file map there
    VKMT_KGSL,       // outside the guest block: the GPU driver's maps (images, shader code, command memory the CPU maps)
    VKMT_MALLOC,     // malloc's heap (scudo, libc_malloc, [heap]): the driver's objects (its shader parts cache), the host's
    VKMT_ANON,       // other anonymous memory (thread stacks, ART, other named maps)
    VKMT_DEV,        // other device maps (/dev/*, dmabuf)
    VKMT_FILE,       // file maps (libraries, the RomFS, a NUP's temporary file)
    VKMT_N
};
static const char *const vkmt_kind_name[VKMT_N] = {"guest anon", "guest placed", "guest file", "kgsl", "malloc", "anon", "dev", "files"};

typedef struct { uint64_t lo, hi; char perms[5]; const char *name; size_t nlen; } vkmt_line;

static inline int vkmt_hex(const char **p, const char *e, uint64_t *v) {
    uint64_t x = 0; const char *s = *p;
    while (s < e) { char c = *s; int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; if (d < 0) break; x = x << 4 | (uint64_t)d; s++; }
    if (s == *p) return 0;
    *p = s; *v = x; return 1;
}
// One line of /proc/self/maps (or a header line of smaps), [s, e) without the newline: "lo-hi perms offset dev inode   name". 0 = not such a line
static inline int vkmt_parse_line(const char *s, const char *e, vkmt_line *l) {
    const char *p = s;
    if (!vkmt_hex(&p, e, &l->lo) || p >= e || *p != '-') return 0;
    p++; if (!vkmt_hex(&p, e, &l->hi) || p >= e || *p != ' ') return 0;
    p++; if (e - p < 4) return 0;
    memcpy(l->perms, p, 4); l->perms[4] = 0; p += 4;
    for (int f = 0; f < 3; f++) {   // offset, dev, inode
        while (p < e && *p == ' ') p++;
        while (p < e && *p != ' ') p++;
    }
    while (p < e && *p == ' ') p++;
    l->name = p; l->nlen = (size_t)(e - p);
    return l->hi > l->lo;
}
static inline int vkmt_has(const vkmt_line *l, const char *w) { size_t n = strlen(w); if (l->nlen < n) return 0; for (size_t i = 0; i + n <= l->nlen; i++) if (!memcmp(l->name + i, w, n)) return 1; return 0; }
static inline int vkmt_starts(const vkmt_line *l, const char *w) { size_t n = strlen(w); return l->nlen >= n && !memcmp(l->name, w, n); }
// The kind of a map; [g_lo, g_hi) the guest block
static inline int vkmt_kind(const vkmt_line *l, uint64_t g_lo, uint64_t g_hi) {
    int in = l->lo < g_hi && l->hi > g_lo;
    if (in) {
        if (vkmt_has(l, "kgsl")) return VKMT_G_PLACED;
        if (!l->nlen || l->name[0] == '[') return VKMT_G_ANON;
        return l->name[0] == '/' ? VKMT_G_FILE : VKMT_G_PLACED;   // (another device's map there: never the CPU's to page out)
    }
    if (vkmt_has(l, "kgsl")) return VKMT_KGSL;
    if (vkmt_starts(l, "[anon:scudo") || vkmt_starts(l, "[anon:libc_malloc") || vkmt_starts(l, "[heap]") || vkmt_starts(l, "[anon:GWP-ASan")) return VKMT_MALLOC;
    if (vkmt_starts(l, "/dev/") || vkmt_has(l, "dmabuf") || vkmt_starts(l, "anon_inode:")) return VKMT_DEV;
    if (l->nlen && l->name[0] == '/') return VKMT_FILE;
    return VKMT_ANON;
}
// Whether the pager may ask MADV_PAGEOUT of a map in the guest block (outside [s_lo, s_hi), the stack region): 1 for its private anonymous memory and the file-backed
// pools' shared map of their unlinked file (its clean pages leave the page cache, the dirty ones stay); 0 for placed memory, no access, executable, a private file map.
// Only MADV_PAGEOUT, never MADV_DONTNEED: the runs are read from /proc/self/maps up to a few seconds before they are asked, and a file-backed piece can be anonymous
// memory again by then (vka_mem.c fb_gone), where DONTNEED would zero the guest's bytes. PAGEOUT never changes a byte of any map
static inline int vkmt_pageable(const vkmt_line *l, int kind, uint64_t s_lo, uint64_t s_hi) {
    if (l->perms[0] != 'r' || l->perms[2] == 'x') return 0;
    if (l->lo < s_hi && l->hi > s_lo) return 0;
    if (kind == VKMT_G_ANON) return l->perms[3] == 'p' ? 1 : 0;
    if (kind == VKMT_G_FILE) return l->perms[3] == 's' && !vkmt_starts(l, "/dev/") && !vkmt_starts(l, "/memfd:") && vkmt_has(l, "(deleted)");   // (the file-backed pools' unlinked file)
    return 0;
}

// smaps: Rss and Swap by kind (kB summed into bytes). Fed line by line; a header line sets the kind of the lines after it
typedef struct { uint64_t rss[VKMT_N], swap[VKMT_N]; long maps; int cur; } vkmt_acc;
static inline void vkmt_acc_init(vkmt_acc *a) { memset(a, 0, sizeof *a); a->cur = -1; }
static inline uint64_t vkmt_kb(const char *p, const char *e) { while (p < e && (*p == ' ' || *p == '\t')) p++; uint64_t v = 0; while (p < e && *p >= '0' && *p <= '9') v = v * 10 + (uint64_t)(*p++ - '0'); return v << 10; }
static inline void vkmt_acc_line(vkmt_acc *a, const char *s, const char *e, uint64_t g_lo, uint64_t g_hi) {
    if (e - s > 4 && !memcmp(s, "Rss:", 4)) { if (a->cur >= 0) a->rss[a->cur] += vkmt_kb(s + 4, e); return; }
    if (e - s > 5 && !memcmp(s, "Swap:", 5)) { if (a->cur >= 0) a->swap[a->cur] += vkmt_kb(s + 5, e); return; }
    if (s < e && *s >= 'A' && *s <= 'Z') return;   // another field (field names start upper case; addresses are lower case hex)
    vkmt_line l; if (vkmt_parse_line(s, e, &l)) { a->cur = vkmt_kind(&l, g_lo, g_hi); a->maps++; }
}

// ---------- The system's numbers ----------
typedef struct {
    uint64_t mem_total, mem_free, mem_avail, swap_total, swap_free;   // /proc/meminfo, bytes (0 = not known)
    double psi_some10, psi_full10;                                     // /proc/pressure/memory avg10, percent (< 0 = not known)
    uint64_t psi_full_us;                                              // PEANUTS(plus): its "full" total, microseconds stalled since boot (0 = not known)
    uint64_t psi_some_us;                                              // PEANUTS(plus) plus115: its "some" total, the same way
    uint64_t rss, rss_anon, rss_file, rss_shmem, vm_swap;              // /proc/self/status, bytes
} vkmt_sys;
static inline uint64_t vkmt_field(const char *t, size_t n, const char *key) {   // "Key:   123 kB" anywhere at a line start of t → bytes; 0 = absent
    size_t k = strlen(key);
    for (size_t i = 0; i + k <= n; i++) if ((i == 0 || t[i - 1] == '\n') && !memcmp(t + i, key, k)) {
        size_t j = i + k; const char *e = t + n; const char *nl = memchr(t + j, '\n', n - j); return vkmt_kb(t + j, nl ? nl : e);
    }
    return 0;
}
static inline void vkmt_meminfo(const char *t, size_t n, vkmt_sys *s) {
    s->mem_total = vkmt_field(t, n, "MemTotal:"); s->mem_free = vkmt_field(t, n, "MemFree:"); s->mem_avail = vkmt_field(t, n, "MemAvailable:");
    s->swap_total = vkmt_field(t, n, "SwapTotal:"); s->swap_free = vkmt_field(t, n, "SwapFree:");
}
static inline void vkmt_status(const char *t, size_t n, vkmt_sys *s) {
    s->rss = vkmt_field(t, n, "VmRSS:"); s->rss_anon = vkmt_field(t, n, "RssAnon:"); s->rss_file = vkmt_field(t, n, "RssFile:"); s->rss_shmem = vkmt_field(t, n, "RssShmem:"); s->vm_swap = vkmt_field(t, n, "VmSwap:");
}
static inline double vkmt_avg10(const char *t, size_t n, const char *which) {   // "some avg10=1.23 ..." / "full avg10=..." → 1.23; -1 = absent
    size_t k = strlen(which);
    for (size_t i = 0; i + k + 7 <= n; i++) if ((i == 0 || t[i - 1] == '\n') && !memcmp(t + i, which, k) && !memcmp(t + i + k, " avg10=", 7)) {
        const char *p = t + i + k + 7, *e = t + n; double v = 0, f = 0.1; int any = 0;
        while (p < e && *p >= '0' && *p <= '9') { v = v * 10 + (*p++ - '0'); any = 1; }
        if (p < e && *p == '.') for (p++; p < e && *p >= '0' && *p <= '9'; p++, f /= 10) { v += (*p - '0') * f; any = 1; }
        return any ? v : -1;
    }
    return -1;
}
static inline uint64_t vkmt_psi_total(const char *t, size_t n, const char *which) {   // "<which> ... total=N" → N; 0 = absent
    size_t k = strlen(which);
    for (size_t i = 0; i + k < n; i++) if ((i == 0 || t[i - 1] == '\n') && !memcmp(t + i, which, k)) {
        const char *e = memchr(t + i, '\n', n - i), *end = e ? e : t + n, *p = t + i;
        for (; p + 6 <= end; p++) if (!memcmp(p, "total=", 6)) { uint64_t v = 0; for (p += 6; p < end && *p >= '0' && *p <= '9'; p++) v = v * 10 + (uint64_t)(*p - '0'); return v; }
        return 0;
    }
    return 0;
}
static inline void vkmt_psi(const char *t, size_t n, vkmt_sys *s) { s->psi_some10 = vkmt_avg10(t, n, "some"); s->psi_full10 = vkmt_avg10(t, n, "full"); s->psi_full_us = vkmt_psi_total(t, n, "full"); s->psi_some_us = vkmt_psi_total(t, n, "some"); }

// ---------- The pager's level ----------
// The resident set is the measure: lmkd ends the heaviest process when free memory falls under the watermarks, and in the phone runs that came with PSI at 0 and
// MemAvailable still 4.5 GiB (Ocarina of Time, plus26: killed at 6.17 GB resident, 134 MB of swap used). target = the resident set to hold (rss_target)
//   urgent  over target; or a burst (the resident set or the alias region growing fast, vkmt_burst) over 3/4 of it; or MemAvailable under urgent_pct; or under
//           avail_pct while the system stalls (PSI some avg10 at psi_some or full at psi_full): urgent_mb a pass
//   gentle  over 3/4 of target, or MemAvailable under avail_pct: gentle_mb a pass
//   none    otherwise, and for anonymous memory while swap is off or SwapFree is under swap_keep_pct of SwapTotal (lmkd counts low swap as a reason to kill)
// The stall alone never starts it: the pager's own mistakes (a hot chunk read back) stall too, and would feed it
typedef struct { int avail_pct, urgent_pct, swap_keep_pct; uint64_t rss_target; double psi_some, psi_full; uint32_t gentle_mb, urgent_mb; int comfort_pct, size_avail_pct; } vkmt_cfg;   // PEANUTS(plus): comfort_pct, size_avail_pct (vkmt_level)
static inline vkmt_cfg vkmt_cfg_default(uint64_t mem_total) {
    vkmt_cfg c = {30, 20, 25, mem_total / 100 * 30, 10.0, 3.0, 32, 192, 0, 45};   // (30 %: 4.5 GiB on the 15.2 GiB AYN Thor)
    return c;
}
enum { VKMT_NONE, VKMT_GENTLE, VKMT_URGENT };
static inline int vkmt_level(const vkmt_sys *s, const vkmt_cfg *c, int burst) {
    if (!s->mem_total) return VKMT_NONE;
    uint64_t gentle = s->mem_total / 100 * (uint64_t)c->avail_pct, urgent = s->mem_total / 100 * (uint64_t)c->urgent_pct, t = c->rss_target, t3 = t / 4 * 3;
    int low = s->mem_avail && s->mem_avail < gentle;
    // PEANUTS(plus): comfort_pct (DM_VK_MEM_TRIM_COMFORT_PCT, 0 = off): with MemAvailable at or above that share of MemTotal nothing is paged, whatever the process's size: Ocarina
    // of Time on a 16 GB AYN Thor turned urgent at 3.5 GB resident with 8.6 GB available (the size target), paged 962 MiB out while loading and took it back as major faults
    // (27,525 in one 404 ms frame) on entering the forest
    if (c->comfort_pct > 0 && s->mem_avail && s->mem_avail >= s->mem_total / 100 * (uint64_t)c->comfort_pct) return VKMT_NONE;
    // plus61: the size rules (over the target, or over 3/4 of it in a burst) only while MemAvailable is under size_avail_pct (45 %) of MemTotal (DM_VK_MEM_TRIM_SIZE_AVAIL_PCT, the profile's vk_tune may set it; 0 =
    // always, as before): Star Fox'"'"'s cinematic turned urgent 9 times with 9.4 GiB available and paged 1.5 GiB in 10 s, and took it back as 1,000-1,466 major faults a frame
    // in 180-318 ms frames. With that much memory free paging costs frames and buys nothing; the MemAvailable and stall rules below still act
    int sized = !c->size_avail_pct || (s->mem_avail && s->mem_avail < s->mem_total / 100 * (uint64_t)c->size_avail_pct);
    if (sized && t && s->rss > t) return VKMT_URGENT;
    if (sized && t && burst && s->rss > t3) return VKMT_URGENT;
    if (s->mem_avail && s->mem_avail < urgent) return VKMT_URGENT;
    if (low && (s->psi_some10 >= c->psi_some || s->psi_full10 >= c->psi_full)) return VKMT_URGENT;
    if (low || (sized && t && s->rss > t3)) return VKMT_GENTLE;
    return VKMT_NONE;
}
// A burst: over the last `window` of samples (oldest first: resident set and alias region mapped bytes), the resident set grew by rss_step or the alias region by
// alias_step. Ocarina of Time's New Game: 3.7 → 5.6 GB resident and 1.05 → 2.05 GiB mapped within one 5 s line
static inline int vkmt_burst(uint64_t rss_old, uint64_t rss_now, uint64_t alias_old, uint64_t alias_now, uint64_t rss_step, uint64_t alias_step) {
    return (rss_now > rss_old && rss_now - rss_old >= rss_step) || (alias_now > alias_old && alias_now - alias_old >= alias_step);
}
// Swap room for anonymous pages: swap on and SwapFree at least swap_keep_pct of it
static inline int vkmt_swap_ok(const vkmt_sys *s, const vkmt_cfg *c) { return s->swap_total && s->swap_free >= s->swap_total / 100 * (uint64_t)c->swap_keep_pct; }

// ---------- A chunk's learning ----------
// base: its resident pages just after the pager's last pageout of it; out: the pages that pageout moved (0 = not paged out since the last visit); seen: its resident pages
// at the last visit + 1 (0 = never visited); heat: how often it came back (0-VKMT_HEAT_MAX); until: the pass before which it is left alone; calm: when (in tenths of a
// second of the pager's clock) its resident pages last grew, or it was first seen
#define VKMT_HEAT_MAX 7
#define VKMT_GROW_SLACK 8   // pages: growth under this is noise, not use
typedef struct { uint16_t base, out, seen; uint8_t heat, pad; uint32_t until, calm; } vkmt_chunk;
enum { VKMT_SKIP, VKMT_PAGE };
// A visit at pass `pass`, time now (tenths of a second), that finds `resident` pages of the chunk's pageable ranges resident: whether to page it out now. min_pages: fewer
// resident than this is not worth it. A chunk whose pages came back (a quarter or more of what was moved, resident again at the next visit) is hot: heat + 1, left alone
// 2^heat passes (at most 128); one that stayed out cools down one heat step. plus60: a chunk is taken only once quiet tenths of a second passed since its pages last grew (or
// since it was first seen): what a load is filling now is what it reads next. plus27 took a chunk at its first visit, and in the plus59 runs that died while loading
// the pager moved what the load had just written, took it back as major faults (27,525 in one 404 ms frame), paused for the faults, and the stall ended the game.
// quiet 0: no such rule. *back: the pages that came back
static inline int vkmt_visit(vkmt_chunk *c, uint32_t resident, uint32_t min_pages, uint32_t pass, uint32_t now, uint32_t quiet, uint32_t *back) {
    *back = 0;
    uint32_t prev = c->seen; c->seen = (uint16_t)(resident + 1);
    if (!prev || resident > prev - 1 + VKMT_GROW_SLACK) c->calm = now;
    if (c->out) {
        uint32_t b = resident > c->base ? resident - c->base : 0; if (b > c->out) b = c->out;
        *back = b;
        if (b * 4 >= c->out) { if (c->heat < VKMT_HEAT_MAX) c->heat++; c->until = pass + (1u << c->heat); }
        else if (c->heat) c->heat--;
        c->out = 0;
    }
    if (c->until > pass || resident < min_pages) return VKMT_SKIP;
    if (quiet && now - c->calm < quiet) return VKMT_SKIP;
    return VKMT_PAGE;
}
// After the pageout at pass `pass`: resident before and after it
static inline void vkmt_paged(vkmt_chunk *c, uint32_t before, uint32_t after, uint32_t pass) {
    c->base = (uint16_t)after; c->out = (uint16_t)(before > after ? before - after : 0); c->seen = (uint16_t)(after + 1);
    if (!c->out) { if (c->heat < VKMT_HEAT_MAX) c->heat++; c->until = pass + (1u << c->heat); }   // nothing moved (pinned, or the kernel refused): as if it came back
}

// ---------- Upload hints ----------
// The texture cache reads a texture's storage to make its image and then rarely again: those guest pages are a second copy of what the image holds. The ranges come
// in a ring (the newest win when it is full) and the pager takes them first, page aligned inside (a partial page may hold other data)
#define VKMT_HINTS 1024
typedef struct { uint64_t lo, hi; } vkmt_range;
static inline int vkmt_inner(uint64_t lo, uint64_t hi, uint64_t pg, vkmt_range *r) {
    uint64_t a = (lo + pg - 1) & ~(pg - 1), b = hi & ~(pg - 1);
    if (b <= a) return 0;
    r->lo = a; r->hi = b; return 1;
}
#endif
