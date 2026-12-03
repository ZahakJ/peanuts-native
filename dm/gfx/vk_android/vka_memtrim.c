// PEANUTS(plus): the process's memory by kind ([mem] line) and the cold-page pager (vka_memtrim.h says why and how it learns). One thread, "dm-memtrim":
//   every DM_MEM_TRIM_MS (250 ms; twice that while idle) /proc/meminfo, /proc/pressure/memory and /proc/self/status (no page walk), the burst (the resident set up
//   DM_MEM_TRIM_BURST_MB (192) or the alias region up 128 MiB over the last 16 passes) and the pager's level (vka_memtrim.h vkmt_level: the resident set against
//   DM_MEM_TRIM_RSS_MB, default 30 % of MemTotal);
//   every DM_MEM_STAT_S (60 s), when the resident set moved by DM_MEM_STAT_STEP_MB (384) since the last line (at most every 5 s) and when the pager turns urgent (at
//   most every 10 s): /proc/self/smaps summed by kind, one "[mem] process" line (DM_MEM_STAT=0: none);
//   while the level is gentle or urgent: the texture cache's upload hints first, then 2 MiB chunks of the guest block in turn, at most DM_MEM_TRIM_MB (32) or
//   DM_MEM_TRIM_URGENT_MB (192) MiB a pass; at the urgent mark (every 10 s at most; DM_MEM_TRIM_EXTRAS=0 not) the data file maps marked cold and malloc purged.
//   A "[mem] pager" line every 10 s while it works and when it turns urgent.
// DM_MEM_TRIM: unset = on for Switch 2 titles (program ID 04…: 9 GB games on 12-16 GB phones), off for the rest; 1 on; 0 off. The other thresholds: DM_MEM_TRIM_AVAIL_PCT
// (30), DM_MEM_TRIM_URGENT_PCT (20), DM_MEM_TRIM_SWAP_PCT (25), DM_MEM_TRIM_HINTS (1: the upload hints)
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_memtrim.h"
#include "../../host/dm.h"
#include "game_profile.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <malloc.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>   // PEANUTS(plus): setpriority
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#ifndef MADV_COLD
#define MADV_COLD 20
#endif

void svc_guest_range(uint8_t **base, size_t *size);                                                   // hle_svc.c
void svc_guest_regions(uint8_t **stack, size_t *stack_size, size_t *heap_open, uint64_t *alias_mapped); // hle_svc.c
uint64_t vka_fileback_bytes(void);                                                                     // vka_mem.c
uint64_t vka_fileback_flush(uintptr_t lo, uintptr_t hi);                                              // vka_mem.c
void vka_tex_mem_ceiling(uint64_t bytes);                                                             // vka_tex.c

_Atomic int vka_memtrim_level_pub;   // PEANUTS(plus): the pager's level for the stats page (vka_perf.c vka_pace_pub)
static _Atomic int g_on;   // the pager runs (hints are taken only then)
static pthread_mutex_t g_hmu = PTHREAD_MUTEX_INITIALIZER;
static vkmt_range g_hint[VKMT_HINTS]; static uint32_t g_hint_w, g_hint_n; static uint64_t g_hint_lo, g_hint_hi;   // the ring; the guest block (hints outside it are dropped)
static _Atomic uint64_t g_hint_bytes;   // hinted bytes (taken or not)

// The texture cache after it read a texture's storage (vka_tex.c upload)
void vka_memtrim_hint(const void *p, size_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!atomic_load_explicit(&g_on, memory_order_relaxed) || n < (64u << 10) || a < g_hint_lo || a + n > g_hint_hi) return;
    pthread_mutex_lock(&g_hmu);
    g_hint[g_hint_w] = (vkmt_range){a, a + n}; g_hint_w = (g_hint_w + 1) % VKMT_HINTS; if (g_hint_n < VKMT_HINTS) g_hint_n++;
    pthread_mutex_unlock(&g_hmu);
    atomic_fetch_add_explicit(&g_hint_bytes, n, memory_order_relaxed);
}

static uint64_t mt_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static size_t mt_slurp(const char *path, char *b, size_t n) {   // a small /proc file into b (terminated); 0 = not read
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    size_t o = 0; ssize_t k;
    while (o + 1 < n && (k = read(fd, b + o, n - 1 - o)) > 0) o += (size_t)k;
    close(fd); b[o] = 0; return o;
}
static void mt_sys(vkmt_sys *s) {
    char b[4096]; size_t n;
    memset(s, 0, sizeof *s); s->psi_some10 = s->psi_full10 = -1;
    if ((n = mt_slurp("/proc/meminfo", b, sizeof b))) vkmt_meminfo(b, n, s);
    if ((n = mt_slurp("/proc/pressure/memory", b, sizeof b))) vkmt_psi(b, n, s);
    if ((n = mt_slurp("/proc/self/status", b, sizeof b))) vkmt_status(b, n, s);
}
// A /proc text file line by line, through a fixed buffer (smaps of 27,000 maps is ~20 MB of text: never whole in memory). 64 KiB a read: the kernel holds the
// process's map lock for one read at most
typedef void (*mt_line_fn)(void *ctx, const char *s, const char *e);
static int mt_lines(const char *path, mt_line_fn fn, void *ctx) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    static char buf[(64 << 10) + 8192]; size_t have = 0; ssize_t k;
    while ((k = read(fd, buf + have, 64 << 10)) > 0) {
        size_t end = have + (size_t)k, st = 0;
        for (size_t i = have; i < end; i++) if (buf[i] == '\n') { fn(ctx, buf + st, buf + i); st = i + 1; }
        have = end - st; if (have > 8192) have = 0;   // (a line longer than 8 KiB: dropped)
        memmove(buf, buf + st, have);
    }
    close(fd);
    return k == 0;
}


// PEANUTS(plus): DM_MEM_CENSUS=<s> (live; 0 = off): every that many seconds, with the periodic memory line, the live heap blocks by size (bionic's malloc_iterate over the
// scudo regions, malloc_disable around it, nothing allocated meanwhile): the sizes holding the most bytes and the sizes that grew most since the census before. A leak of
// one kind of block shows as one size growing (an idle game's host heap grew 4-43 MB a minute until scudo ran out of room; heapprofd lost the client after one dump)
#include <dlfcn.h>
typedef int (*mt_iter_fn)(uintptr_t, size_t, void (*)(uintptr_t, size_t, void *), void *);
enum { MTC_SLOTS = 8192, MTC_RANGES = 16384 };
static struct { uint32_t size; uint32_t n; uint64_t bytes; } g_mtc[MTC_SLOTS], g_mtc_prev[MTC_SLOTS];
static int g_mtc_over;
static void mtc_cb(uintptr_t base, size_t size, void *arg) {
    (void)base; (void)arg; uint32_t sz = size > 0xffffffffu ? 0xffffffffu : (uint32_t)size, h = (sz * 2654435761u) & (MTC_SLOTS - 1);
    for (int k = 0; k < 64; k++, h = (h + 1) & (MTC_SLOTS - 1)) {
        if (!g_mtc[h].n) { g_mtc[h].size = sz; g_mtc[h].n = 1; g_mtc[h].bytes = size; return; }
        if (g_mtc[h].size == sz) { g_mtc[h].n++; g_mtc[h].bytes += size; return; }
    }
    g_mtc_over++;
}
static uint64_t mtc_prev_bytes(uint32_t sz, uint32_t *n) {
    uint32_t h = (sz * 2654435761u) & (MTC_SLOTS - 1);
    for (int k = 0; k < 64; k++, h = (h + 1) & (MTC_SLOTS - 1)) { if (!g_mtc_prev[h].n) break; if (g_mtc_prev[h].size == sz) { *n = g_mtc_prev[h].n; return g_mtc_prev[h].bytes; } }
    *n = 0; return 0;
}
static void mt_census(void) {
    static mt_iter_fn it; static void (*dis)(void), (*en)(void); static int tried;
    if (!tried) { tried = 1; it = (mt_iter_fn)dlsym(RTLD_DEFAULT, "malloc_iterate"); dis = (void (*)(void))dlsym(RTLD_DEFAULT, "malloc_disable"); en = (void (*)(void))dlsym(RTLD_DEFAULT, "malloc_enable");
                  if (!it || !dis || !en) LOG("[RED] [mem] census: malloc_iterate / malloc_disable / malloc_enable not found: no census"); }
    if (!it || !dis || !en) return;
    static char buf[4 << 20]; static uintptr_t rlo[MTC_RANGES], rhi[MTC_RANGES]; int nr = 0;
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC); if (fd < 0) return;
    size_t got = 0; ssize_t r; while (got < sizeof buf - 1 && (r = read(fd, buf + got, sizeof buf - 1 - got)) > 0) got += (size_t)r; close(fd); buf[got] = 0;
    for (char *l = buf; l && *l && nr < MTC_RANGES; ) { char *e = strchr(l, '\n'); if (e) *e = 0;
        if (strstr(l, "[anon:scudo:") || strstr(l, "[anon:libc_malloc]")) { unsigned long long a, b; if (sscanf(l, "%llx-%llx", &a, &b) == 2) { rlo[nr] = (uintptr_t)a; rhi[nr] = (uintptr_t)b; nr++; } }
        l = e ? e + 1 : NULL; }
    memcpy(g_mtc_prev, g_mtc, sizeof g_mtc);
    static int runs; int have_prev = runs++ > 0;
    memset(g_mtc, 0, sizeof g_mtc); g_mtc_over = 0;
    uint64_t t0 = mt_now();
    dis(); for (int i = 0; i < nr; i++) it(rlo[i], rhi[i] - rlo[i], mtc_cb, NULL); en();
    double ms = (mt_now() - t0) / 1e6;
    uint64_t tot = 0, cnt = 0; for (int i = 0; i < MTC_SLOTS; i++) { tot += g_mtc[i].bytes; cnt += g_mtc[i].n; }
    // the top sizes by bytes, then by growth since the last census (selection over the table: 12 rows each, no allocation)
    char top[1400], grow[1400]; size_t to = 0, go = 0; top[0] = grow[0] = 0;
    static uint8_t used[MTC_SLOTS];
    memset(used, 0, sizeof used);
    for (int row = 0; row < 12; row++) { int best = -1; for (int i = 0; i < MTC_SLOTS; i++) if (g_mtc[i].n && !used[i] && (best < 0 || g_mtc[i].bytes > g_mtc[best].bytes)) best = i;
        if (best < 0) break; used[best] = 1; to += (size_t)snprintf(top + to, to < sizeof top ? sizeof top - to : 0, " %u B x%u %.1f MiB;", g_mtc[best].size, g_mtc[best].n, g_mtc[best].bytes / 1048576.0); if (to >= sizeof top) to = sizeof top - 1; }
    if (have_prev) { memset(used, 0, sizeof used);
        for (int row = 0; row < 12; row++) { int best = -1; int64_t bd = 0;
            for (int i = 0; i < MTC_SLOTS; i++) if (g_mtc[i].n && !used[i]) { uint32_t pn; int64_t d = (int64_t)g_mtc[i].bytes - (int64_t)mtc_prev_bytes(g_mtc[i].size, &pn); if (d > bd) { bd = d; best = i; } }
            if (best < 0) break; used[best] = 1; uint32_t pn; mtc_prev_bytes(g_mtc[best].size, &pn);
            go += (size_t)snprintf(grow + go, go < sizeof grow ? sizeof grow - go : 0, " %u B %+d (%+.2f MiB);", g_mtc[best].size, (int)g_mtc[best].n - (int)pn, bd / 1048576.0); if (go >= sizeof grow) go = sizeof grow - 1; } }
    uint32_t zn = 0; for (int i = 0; i < MTC_SLOTS; i++) if (g_mtc[i].n && !g_mtc[i].size) zn = g_mtc[i].n;
    LOG("[mem] census: %llu live heap blocks (%u of them zero-size: malloc(0)), %.1f MiB in %d scudo ranges (%.0f ms with the heap held%s); most bytes:%s", (unsigned long long)cnt, zn, tot / 1048576.0, nr, ms,
        g_mtc_over ? ", some sizes not counted: table full" : "", top);
    if (have_prev) LOG("[mem] census: grew most since the census before:%s", grow);
}

// PEANUTS(plus): DM_MEM_ZTRACE=1 (read at the pager thread's start): zero-size allocations counted by caller. malloc(0) and calloc with a zero count return a real
// block (scudo's smallest chunk) that malloc_iterate reports as 0 bytes, so the census above saw a game's idle heap grow by ~100,000 blocks a minute at 0 MiB while
// mallinfo grew 3.4 MiB a minute. The GOT slots of malloc / calloc / realloc in every loaded library but libc and the linker are pointed at counting wrappers;
// each census then names the top callers (dladdr)
#include <link.h>
#include <elf.h>
static void *(*z_real_malloc)(size_t), *(*z_real_calloc)(size_t, size_t), *(*z_real_realloc)(void *, size_t);
enum { ZT_N = 512 };
static _Atomic uintptr_t g_zt_pc[ZT_N]; static _Atomic uint64_t g_zt_n[ZT_N], g_zt_prev[ZT_N]; static _Atomic uint64_t g_zt_drop;
static void zt_note(uintptr_t pc) {
    uint32_t h = (uint32_t)((pc >> 2) * 2654435761u) & (ZT_N - 1);
    for (int k = 0; k < 32; k++, h = (h + 1) & (ZT_N - 1)) {
        uintptr_t c = atomic_load_explicit(&g_zt_pc[h], memory_order_relaxed);
        if (c == pc) { atomic_fetch_add_explicit(&g_zt_n[h], 1, memory_order_relaxed); return; }
        if (!c) { uintptr_t z0 = 0; if (atomic_compare_exchange_strong(&g_zt_pc[h], &z0, pc) || z0 == pc) { atomic_fetch_add_explicit(&g_zt_n[h], 1, memory_order_relaxed); return; } }
    }
    atomic_fetch_add_explicit(&g_zt_drop, 1, memory_order_relaxed);
}
static void *zt_malloc(size_t n) { void *p = z_real_malloc(n); if (!n) zt_note((uintptr_t)__builtin_return_address(0)); return p; }
static void *zt_calloc(size_t a, size_t b) { void *p = z_real_calloc(a, b); if (!a || !b) zt_note((uintptr_t)__builtin_return_address(0)); return p; }
static void *zt_realloc(void *o, size_t n) { void *p = z_real_realloc(o, n); if (!n && p) zt_note((uintptr_t)__builtin_return_address(0)); return p; }
static int zt_patched;
static int zt_phdr(struct dl_phdr_info *in, size_t sz, void *arg) {
    (void)sz; (void)arg; const char *nm = in->dlpi_name ? in->dlpi_name : "";
    if (strstr(nm, "/libc.so") || strstr(nm, "linker") || strstr(nm, "/libdl.so") || !*nm) return 0;
    const ElfW(Dyn) *dyn = NULL; for (int i = 0; i < in->dlpi_phnum; i++) if (in->dlpi_phdr[i].p_type == PT_DYNAMIC) dyn = (const ElfW(Dyn) *)(in->dlpi_addr + in->dlpi_phdr[i].p_vaddr);
    if (!dyn) return 0;
    uintptr_t b = in->dlpi_addr, jmprel = 0, rela = 0, symtab = 0, strtab = 0; size_t jsz = 0, rsz = 0;
    for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
        uintptr_t v = d->d_un.d_ptr; uintptr_t a = v < b ? b + v : v;
        switch (d->d_tag) { case DT_JMPREL: jmprel = a; break; case DT_PLTRELSZ: jsz = d->d_un.d_val; break; case DT_RELA: rela = a; break; case DT_RELASZ: rsz = d->d_un.d_val; break;
                            case DT_SYMTAB: symtab = a; break; case DT_STRTAB: strtab = a; break; }
    }
    if (!symtab || !strtab) return 0;
    const ElfW(Sym) *sy = (const ElfW(Sym) *)symtab; const char *st = (const char *)strtab;
    for (int pass = 0; pass < 2; pass++) {
        const ElfW(Rela) *r = (const ElfW(Rela) *)(pass ? rela : jmprel); size_t n = (pass ? rsz : jsz) / sizeof *r; if (!r) continue;
        for (size_t i = 0; i < n; i++) {
            uint32_t t = (uint32_t)ELF64_R_TYPE(r[i].r_info); if (t != R_AARCH64_JUMP_SLOT && t != R_AARCH64_GLOB_DAT) continue;
            const char *sn = st + sy[ELF64_R_SYM(r[i].r_info)].st_name; void *w = NULL;
            if (!strcmp(sn, "malloc")) w = (void *)zt_malloc; else if (!strcmp(sn, "calloc")) w = (void *)zt_calloc; else if (!strcmp(sn, "realloc")) w = (void *)zt_realloc; else continue;
            uintptr_t slot = b + r[i].r_offset, pg = slot & ~(uintptr_t)4095;
            if (mprotect((void *)pg, 8192, PROT_READ | PROT_WRITE)) continue;
            *(void **)slot = w; zt_patched++;
        }
    }
    return 0;
}
static void zt_install(void) {
    if (!VKA_ENV("DM_MEM_ZTRACE", 0)) return;
    z_real_malloc = (void *(*)(size_t))dlsym(RTLD_DEFAULT, "malloc"); z_real_calloc = (void *(*)(size_t, size_t))dlsym(RTLD_DEFAULT, "calloc"); z_real_realloc = (void *(*)(void *, size_t))dlsym(RTLD_DEFAULT, "realloc");
    if (!z_real_malloc || !z_real_calloc || !z_real_realloc) return;
    dl_iterate_phdr(zt_phdr, NULL);
    LOG("[mem] zero-size allocations: %d GOT slots of malloc / calloc / realloc counted (DM_MEM_ZTRACE)", zt_patched);
}
static void zt_report(void) {
    if (!zt_patched) return;
    char out[1600]; size_t o = 0; out[0] = 0; static uint8_t used[ZT_N]; memset(used, 0, sizeof used); uint64_t tot = 0;
    for (int i = 0; i < ZT_N; i++) tot += atomic_load(&g_zt_n[i]) - atomic_load(&g_zt_prev[i]);
    for (int row = 0; row < 8; row++) { int best = -1; uint64_t bd = 0;
        for (int i = 0; i < ZT_N; i++) { uint64_t d = atomic_load(&g_zt_n[i]) - atomic_load(&g_zt_prev[i]); if (!used[i] && d > bd) { bd = d; best = i; } }
        if (best < 0) break; used[best] = 1; uintptr_t pc = atomic_load(&g_zt_pc[best]); Dl_info di; const char *lib = "?", *fn = "?"; uintptr_t off = pc;
        if (dladdr((void *)pc, &di)) { if (di.dli_fname) { lib = strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname; off = pc - (uintptr_t)di.dli_fbase; } if (di.dli_sname) fn = di.dli_sname; }
        o += (size_t)snprintf(out + o, o < sizeof out ? sizeof out - o : 0, " %s+%#lx (%s) %llu;", lib, (unsigned long)off, fn, (unsigned long long)bd); if (o >= sizeof out) o = sizeof out - 1; }
    for (int i = 0; i < ZT_N; i++) atomic_store(&g_zt_prev[i], atomic_load(&g_zt_n[i]));
    LOG("[mem] zero-size allocations since the census before: %llu (%llu callers not kept); most:%s", (unsigned long long)tot, (unsigned long long)atomic_load(&g_zt_drop), out);
}
// ---------- The memory line ----------
typedef struct { vkmt_acc a; uint64_t lo, hi; } mt_sctx;
static void mt_smaps_line(void *c, const char *s, const char *e) { mt_sctx *x = c; vkmt_acc_line(&x->a, s, e, x->lo, x->hi); }
static uint64_t mt_kgsl_file(const char *what) {   // /sys/class/kgsl/kgsl/proc/<pid>/<what> (bytes; the GPU memory the CPU does not map is in no resident set); UINT64_MAX = not readable
    char p[96], b[64]; snprintf(p, sizeof p, "/sys/class/kgsl/kgsl/proc/%d/%s", (int)getpid(), what);
    size_t n = mt_slurp(p, b, sizeof b); return n ? strtoull(b, NULL, 10) : UINT64_MAX;
}
typedef struct { uint64_t out, back, hint_out, pass_ns, chunks, hot, noswap, prefetch; } mt_stat;
static mt_stat g_st, g_st_line;   // totals; at the last pager line
static void mt_line(const vkmt_sys *s, int level, const char *why) {
    double pg = (double)getpagesize();
    uint8_t *gb; size_t gs; svc_guest_range(&gb, &gs);
    mt_sctx x; vkmt_acc_init(&x.a); x.lo = (uint64_t)(uintptr_t)gb; x.hi = x.lo + gs;
    uint64_t t0 = mt_now(); int ok = mt_lines("/proc/self/smaps", mt_smaps_line, &x); double ms = (mt_now() - t0) / 1e6;
    char kinds[512]; size_t o = 0;
    for (int k = 0; k < VKMT_N && o < sizeof kinds; k++)
        o += (size_t)snprintf(kinds + o, sizeof kinds - o, "%s%s %.0f", k ? ", " : "", vkmt_kind_name[k], x.a.rss[k] / (double)VKMT_MIB);
    uint64_t gsw = x.a.swap[VKMT_G_ANON], osw = 0; for (int k = 0; k < VKMT_N; k++) if (k != VKMT_G_ANON) osw += x.a.swap[k];
    uint8_t *st; size_t ss, heap; uint64_t alias; svc_guest_regions(&st, &ss, &heap, &alias);
    int ni = 0; uint32_t nsb = 0; uint64_t img = vka_tex_mem_nolock(&ni), pl = vka_mem_placed_nolock(), scr = vka_scratch_bytes(&nsb), sp = vks_bytes_nolock(), fb = vka_fileback_bytes();
    static int kg = -1; uint64_t ku = kg ? mt_kgsl_file("gpumem_unmapped") : UINT64_MAX, km = kg ? mt_kgsl_file("gpumem_mapped") : UINT64_MAX;
    if (kg < 0) kg = ku != UINT64_MAX;
    struct mallinfo mi = mallinfo();   // PEANUTS(plus): the heap's own count of the bytes in live blocks, against the scudo regions' resident pages ("malloc" above)
    char kgl[160] = ""; size_t kgo = (size_t)snprintf(kgl, sizeof kgl, "; malloc in use %.0f MiB (mallinfo)", (double)mi.uordblks / VKMT_MIB); if (ku != UINT64_MAX) snprintf(kgl + kgo, sizeof kgl - kgo, "; kgsl GPU memory %.0f mapped, %.0f not mapped (in no resident set)", km / (double)VKMT_MIB, ku / (double)VKMT_MIB);
    static const char *lv[] = {"idle", "gentle", "urgent"};
    LOG("[mem] process (%s): %.0f MiB resident (anon %.0f, file %.0f, shmem %.0f), %.0f swapped; by kind (MiB resident): %s; swapped: guest %.0f, other %.0f (%ld maps, %.0f ms%s)%s; "
        "guest heap %.2f GiB open, alias %.2f GiB mapped; vk images %.0f MiB (%d), placed pools %.0f, scratch %.0f, sparse %.0f, file-backed pools %.0f; "
        "system MemAvailable %.0f of %.0f MiB, MemFree %.0f, swap free %.0f of %.0f, PSI some %.1f full %.1f; pager %s: %.0f MiB out (%.0f by upload hints), %.0f back, %llu hot chunks",
        why, s->rss / (double)VKMT_MIB, s->rss_anon / (double)VKMT_MIB, s->rss_file / (double)VKMT_MIB, s->rss_shmem / (double)VKMT_MIB, s->vm_swap / (double)VKMT_MIB,
        kinds, gsw / (double)VKMT_MIB, osw / (double)VKMT_MIB, x.a.maps, ms, ok ? "" : ", smaps not read whole", kgl,
        heap / 1073741824.0, alias / 1073741824.0, img / (double)VKMT_MIB, ni, pl / (double)VKMT_MIB, scr / (double)VKMT_MIB, sp / (double)VKMT_MIB, fb / (double)VKMT_MIB,
        s->mem_avail / (double)VKMT_MIB, s->mem_total / (double)VKMT_MIB, s->mem_free / (double)VKMT_MIB, s->swap_free / (double)VKMT_MIB, s->swap_total / (double)VKMT_MIB,
        s->psi_some10, s->psi_full10, atomic_load(&g_on) ? lv[level] : "off", (g_st.out + g_st.hint_out) * pg / VKMT_MIB, g_st.hint_out * pg / VKMT_MIB, g_st.back * pg / VKMT_MIB,
        (unsigned long long)g_st.hot);
}

// ---------- The pager ----------
typedef struct { uint64_t lo, hi; int how; } mt_run;   // a pageable range (vkmt_pageable)
static mt_run *g_run; static int g_nrun, g_caprun;
typedef struct { uint64_t g_lo, g_hi, s_lo, s_hi; } mt_mctx;
static void mt_maps_line(void *c, const char *s, const char *e) {
    mt_mctx *x = c; vkmt_line l;
    if (!vkmt_parse_line(s, e, &l) || l.hi <= x->g_lo || l.lo >= x->g_hi) return;
    int how = vkmt_pageable(&l, vkmt_kind(&l, x->g_lo, x->g_hi), x->s_lo, x->s_hi); if (!how) return;
    if (l.lo < x->g_lo) l.lo = x->g_lo;
    if (l.hi > x->g_hi) l.hi = x->g_hi;
    if (g_nrun && g_run[g_nrun - 1].hi == l.lo && g_run[g_nrun - 1].how == how) { g_run[g_nrun - 1].hi = l.hi; return; }
    if (g_nrun == g_caprun) { int c2 = g_caprun ? 2 * g_caprun : 1024; mt_run *r = realloc(g_run, (size_t)c2 * sizeof *r); if (!r) return; g_run = r; g_caprun = c2; }
    g_run[g_nrun++] = (mt_run){l.lo, l.hi, how};
}
static int mt_runs(uint64_t g_lo, uint64_t g_hi, uint64_t s_lo, uint64_t s_hi) {
    mt_mctx x = {g_lo, g_hi, s_lo, s_hi}; g_nrun = 0;
    return mt_lines("/proc/self/maps", mt_maps_line, &x);
}
static int mt_first_run(uint64_t a) {   // the first run with hi > a, or g_nrun
    int lo = 0, hi = g_nrun;
    while (lo < hi) { int m = (lo + hi) / 2; if (g_run[m].hi <= a) lo = m + 1; else hi = m; }
    return lo;
}
static uint32_t mt_resident(uint64_t a, uint64_t e) {   // pages of [a, e) resident (mincore; 0 on an error: the range changed under it)
    static unsigned char v[VKMT_CHUNK / 4096];
    size_t pg = (size_t)getpagesize(), n = (size_t)((e - a) / pg); if (!n || n > sizeof v) return 0;
    if (mincore((void *)(uintptr_t)a, e - a, v)) return 0;
    uint32_t r = 0; for (size_t i = 0; i < n; i++) r += v[i] & 1;
    return r;
}
static _Atomic int g_einval, g_madv_ok;
static int mt_advise(uint64_t a, uint64_t e) {   // 1 = asked; 0 = the kernel refused (the map changed: the runs are read again)
    if (!madvise((void *)(uintptr_t)a, e - a, MADV_PAGEOUT)) { atomic_fetch_add(&g_madv_ok, 1); return 1; }
    if (errno == EINVAL || errno == ENOSYS) atomic_fetch_add(&g_einval, 1);
    return 0;
}
static vkmt_chunk *g_ch; static size_t g_nch;
static uint64_t g_cur;      // the next chunk's address
static int g_stale = 1;     // the runs are read again before the next chunk walk

// The hints: page aligned inside, only where the runs say pageable. Returns the pages moved
static uint64_t mt_hints(uint64_t *budget, size_t pg) {
    vkmt_range h[VKMT_HINTS]; uint32_t n;
    pthread_mutex_lock(&g_hmu); n = g_hint_n; for (uint32_t i = 0; i < n; i++) h[i] = g_hint[(g_hint_w + VKMT_HINTS - n + i) % VKMT_HINTS]; g_hint_n = 0; pthread_mutex_unlock(&g_hmu);
    uint64_t moved = 0;
    for (uint32_t i = n; i-- > 0 && *budget;) {   // newest first: what the scene loads now
        vkmt_range r; if (!vkmt_inner(h[i].lo, h[i].hi, pg, &r)) continue;
        vka_fileback_flush((uintptr_t)r.lo, (uintptr_t)r.hi);   // (RAM saver: the storage's dirty file pages to flash now, so a later pageout drops them)
        for (int k = mt_first_run(r.lo); k < g_nrun && g_run[k].lo < r.hi && *budget; k++) {
            uint64_t a = r.lo > g_run[k].lo ? r.lo : g_run[k].lo, e = r.hi < g_run[k].hi ? r.hi : g_run[k].hi;
            uint32_t before = 0; for (uint64_t c = a; c < e; c += VKMT_CHUNK) before += mt_resident(c, c + VKMT_CHUNK < e ? c + VKMT_CHUNK : e);
            if (!before) continue;
            if (!mt_advise(a, e)) { g_stale = 1; continue; }
            uint32_t after = 0; for (uint64_t c = a; c < e; c += VKMT_CHUNK) after += mt_resident(c, c + VKMT_CHUNK < e ? c + VKMT_CHUNK : e);
            uint64_t d = before > after ? before - after : 0; moved += d; *budget = *budget > d ? *budget - d : 0;
        }
    }
    return moved;
}
// The pageable pages of chunk [clo, clo + VKMT_CHUNK) resident (runs from k on), and with ask set its pageout first
static uint32_t mt_chunk(int k, uint64_t clo, int ask) {
    uint64_t chi = clo + VKMT_CHUNK; uint32_t r = 0;
    for (int j = k; j < g_nrun && g_run[j].lo < chi; j++) {
        uint64_t a = clo > g_run[j].lo ? clo : g_run[j].lo, e = chi < g_run[j].hi ? chi : g_run[j].hi; if (e <= a) continue;
        if (ask && !mt_advise(a, e)) g_stale = 1;
        r += mt_resident(a, e);
    }
    return r;
}
// The chunks in turn from g_cur, until the budget (pages) or `visits` chunks are used
// (observe: the chunks only looked at, so a chunk's calm time is known before the pager is needed; nothing is paged)
static void mt_walk(uint64_t g_lo, uint64_t *budget, uint32_t pass, size_t pg, int visits, int urgent, uint32_t now, uint32_t quiet, int observe) {
    (void)urgent;
    uint32_t minp = (uint32_t)((256u << 10) / pg);   // fewer than 256 KiB resident: not worth a visit's pageout
    int wraps = 0;
    while ((*budget || observe) && visits-- > 0 && g_nrun) {
        int k = mt_first_run(g_cur);
        if (k >= g_nrun) { g_cur = g_lo; if (++wraps > 1) break; continue; }
        uint64_t clo = (g_cur > g_run[k].lo ? g_cur : g_run[k].lo) & ~(VKMT_CHUNK - 1);
        size_t ci = (size_t)((clo - g_lo) / VKMT_CHUNK); g_cur = clo + VKMT_CHUNK;
        if (ci >= g_nch) continue;
        vkmt_chunk *c = &g_ch[ci];
        if (!c->out && c->until > pass) continue;   // cooling, nothing to learn: not even looked at
        while (k > 0 && g_run[k - 1].hi > clo) k--;
        uint32_t res = mt_chunk(k, clo, 0), back = 0;
        int d = vkmt_visit(c, res, minp, pass, now, quiet, &back);
        // pages coming back: the rest of what was moved read in ahead (MADV_WILLNEED starts the swap-in) instead of one major fault at a time on the game's threads
        if (back >= 16 && !observe && VKA_ENV("DM_MEM_TRIM_PREFETCH", 1)) { uint64_t chi = clo + VKMT_CHUNK; for (int j = k; j < g_nrun && g_run[j].lo < chi; j++) {
            uint64_t a = clo > g_run[j].lo ? clo : g_run[j].lo, e = chi < g_run[j].hi ? chi : g_run[j].hi; if (e > a && !madvise((void *)(uintptr_t)a, e - a, MADV_WILLNEED)) g_st.prefetch++; } }
        g_st.back += back;
        if (d != VKMT_PAGE || observe) continue;
        uint32_t after = mt_chunk(k, clo, 1);
        int was_hot = c->heat >= 3; vkmt_paged(c, res, after, pass);
        g_st.hot += (c->heat >= 3) - was_hot;
        uint64_t moved = res > after ? res - after : 0; g_st.out += moved; g_st.chunks++;
        *budget = *budget > moved ? *budget - moved : 0;
    }
}
int vka_memtrim_sw2(void) { return (DM_GAME_PROGRAM_ID >> 56) == 0x04; }
static int mt_default_on(void) {
    const char *e = getenv("DM_MEM_TRIM");
    if (e && *e) return atoi(e) > 0;
    return (DM_GAME_PROGRAM_ID >> 56) == 0x04;   // a Switch 2 title
}
// At the urgent mark (at most every 10 s): the file maps outside the guest block that are not code nor an app's or the system's own (the RomFS, a NUP's temporary
// file, caches) to the inactive list (MADV_COLD: nothing is dropped now, the kernel takes them first when it reclaims), and malloc's free pages back (M_PURGE)
typedef struct { uint64_t g_lo, g_hi, bytes; int n, advice; } mt_cctx;   // advice: MADV_COLD (0 = it), or MADV_PAGEOUT for a room request (plus66)
static void mt_cold_line(void *c, const char *s, const char *e) {
    mt_cctx *x = c; vkmt_line l;
    if (!vkmt_parse_line(s, e, &l) || vkmt_kind(&l, x->g_lo, x->g_hi) != VKMT_FILE || l.perms[0] != 'r' || l.perms[1] == 'w' || l.perms[2] == 'x') return;
    if (vkmt_starts(&l, "/system/") || vkmt_starts(&l, "/apex/") || vkmt_starts(&l, "/vendor/") || vkmt_starts(&l, "/product/") || vkmt_starts(&l, "/data/app/") || vkmt_has(&l, ".so")) return;
    if (!madvise((void *)(uintptr_t)l.lo, l.hi - l.lo, x->advice ? x->advice : MADV_COLD)) { x->bytes += l.hi - l.lo; x->n++; }
}
#ifndef M_PURGE
#define M_PURGE (-101)
#endif
// PEANUTS(plus) plus65: room before a large allocation. The driver commits a VkDeviceMemory when it is allocated (KGSL takes and clears its pages then), so a 299 MiB image
// (Ocarina of Time's 12288x12288 shadow target) asks the kernel for 299 MiB at once; with MemFree at 400-600 MiB it reclaims inside that call, the whole system stalls, and
// lmkd's critical-pressure rule ended the game there in five runs while MemAvailable was 7-8 GiB. The image allocator (vka_imgmem.c dedicated) calls this first for any
// image of DM_MEM_ROOM_MB (128) MiB or more: when MemFree is under its size and 256 MiB, the pager pages about 1.5 times its size of quiet guest memory out to swap at once
// and the caller waits for it, at most DM_MEM_ROOM_MS (800) ms; one line each time (MemFree before and after)
static pthread_mutex_t g_rmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_rcv = PTHREAD_COND_INITIALIZER, g_rdone = PTHREAD_COND_INITIALIZER;
static uint64_t g_room_need, g_room_seq, g_room_done_seq, g_room_moved, g_room_file;

// PEANUTS(plus) plus113: a reserve of GPU memory for the area load (DM_VK_MEM_RESERVE_MB, 0 = none; Ocarina of Time's profile sets it). The owner's 09:19 session died
// 2 s after the first area load: the load ends with ~1.8 GB of new images (KGSL commits and clears the pages at the allocation) on top of the guest's growth, MemFree
// (400-700 MiB, the kernel's normal slack) was gone at once, the kernel reclaimed inside the allocations and our room passes paged 0.7-0.9 GB of guest memory in 2 s
// (dm-memtrim the busiest thread, frames of 1-2 s), and lmkd's critical-pressure rule killed 25 processes in 2 s and then the game (adj 50). The reserve moves that
// reclaim to the title screen: 64 MiB VkDeviceMemory blocks taken while the process is calm and MemAvailable is ample (the kernel reclaims cold page cache for them
// at its own pace), never used, and given back at once when a large image asks for room, before an allocation that finds MemFree under DM_VK_MEM_RESERVE_LOW_MB (300; plus114)
// or when the system stalls; the image burst then finds free pages (a freed block goes to KGSL's page pool: MemAvailable, not MemFree, rises). Taken again (DM_VK_MEM_RESERVE_REARM, 1) after 60 s without growth, a block every 2 s
// plus114: the MemFree floor of the room passes (DM_VK_MEM_ROOM_FLOOR_MB, else DM_MEM_ROOM_FLOOR_MB, 768; a profile sets the first)
static uint64_t mt_floor(void) { int v = VKA_ENV("DM_VK_MEM_ROOM_FLOOR_MB", 0); return (uint64_t)(v > 0 ? v : VKA_ENV("DM_MEM_ROOM_FLOOR_MB", 768)) << 20; }
#define RES_CHUNK (64ull << 20)
#define RES_MAX 64
static pthread_mutex_t g_resmu = PTHREAD_MUTEX_INITIALIZER;
static VkDeviceMemory g_res[RES_MAX]; static int g_nres, g_res_given, g_res_full_logged;
static uint64_t g_res_t_given;
static _Atomic int g_res_n_pub;   // blocks held (the watch line)
static int res_want(void) { int mb = VKA_ENV("DM_VK_MEM_RESERVE_MB", 0); if (mb <= 0) return 0; int n = (int)(((uint64_t)mb << 20) / RES_CHUNK); return n > RES_MAX ? RES_MAX : n; }
static void res_give_n(int want_n, const char *why) {   // want_n blocks back (<= 0: all)
    VkDeviceMemory d[RES_MAX]; int n, left;
    pthread_mutex_lock(&g_resmu); n = want_n <= 0 || want_n > g_nres ? g_nres : want_n; g_nres -= n; memcpy(d, g_res + g_nres, (size_t)n * sizeof *d);
    if (n) { g_res_given++; g_res_t_given = mt_now(); g_res_full_logged = 0; } left = g_nres; pthread_mutex_unlock(&g_resmu);
    if (!n) return;
    vkmt_sys a; mt_sys(&a);
    for (int i = 0; i < n; i++) vk.vkFreeMemory(V.dev, d[i], NULL);
    atomic_store(&g_res_n_pub, left);
    vkmt_sys b; mt_sys(&b); static int nl;
    if (nl++ < 40) LOG("[mem] reserve: %d MiB of GPU memory given back (%s), %d MiB still held: MemFree %.0f -> %.0f MiB, MemAvailable %.0f", (int)(n * (RES_CHUNK >> 20)), why,
                       (int)(left * (RES_CHUNK >> 20)), a.mem_free / (double)VKMT_MIB, b.mem_free / (double)VKMT_MIB, b.mem_avail / (double)VKMT_MIB);
}
static void res_give(const char *why) { res_give_n(0, why); }
static void res_take(const vkmt_sys *s, int calm, uint64_t now) {   // one block a call when the process is calm and memory ample (the pager thread)
    int want = res_want(); if (!want || !V.dev || V.local_type >= V.memp.memoryTypeCount) return;
    static uint64_t last; uint64_t gap = g_res_given ? 2000000000ull : 250000000ull;
    if (g_res_given && (!VKA_ENV("DM_VK_MEM_RESERVE_REARM", 1) || now - g_res_t_given < 60000000000ull)) return;
    if (!calm || now - last < gap || g_nres >= want) return;
    uint64_t keep = (uint64_t)VKA_ENV("DM_VK_MEM_RESERVE_AVAIL_MB", 3072) << 20;   // MemAvailable that stays beside it
    if (s->mem_avail < keep + RES_CHUNK || s->mem_free < ((uint64_t)VKA_ENV("DM_VK_MEM_RESERVE_FREE_MB", 128) << 20)) return;   // (the kernel's reclaim keeps MemFree over its watermarks: the reserve stops where that stops)
    last = now;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = RES_CHUNK, .memoryTypeIndex = V.local_type};
    VkDeviceMemory dm = VK_NULL_HANDLE; uint64_t t0 = mt_now();
    if (vk.vkAllocateMemory(V.dev, &ai, NULL, &dm) || !dm) { static int nf; if (nf++ < 4) LOG("[mem] reserve: a 64 MiB block was refused by the driver"); return; }
    pthread_mutex_lock(&g_resmu); g_res[g_nres++] = dm; int n = g_nres; pthread_mutex_unlock(&g_resmu);
    atomic_store(&g_res_n_pub, n);
    if (n == want && !g_res_full_logged) { g_res_full_logged = 1; vkmt_sys a; mt_sys(&a);
        LOG("[mem] reserve: %d MiB of GPU memory held for the next load (%s; last block %.0f ms): MemFree %.0f MiB, MemAvailable %.0f", (int)(n * (RES_CHUNK >> 20)), g_res_given ? "taken again" : "first", (mt_now() - t0) / 1e6, a.mem_free / (double)VKMT_MIB, a.mem_avail / (double)VKMT_MIB); }
}

// plus113: before every allocation that commits pages (an image block of 64 MiB, a dedicated image): while the reserve is held and MemFree is under the allocation and the
// floor (DM_MEM_ROOM_FLOOR_MB, 768), the blocks that cover it go back first, in the allocating thread (the pager thread looks only every 250-500 ms, and the load's
// images come faster: in the owner's death MemFree stayed under the kernel's watermarks for 2 s while lmkd killed 25 processes, the images taking what each kill freed)
void vka_memtrim_commit(uint64_t bytes) {
    if (!g_nres) return;
    vkmt_sys s; mt_sys(&s); uint64_t need = bytes + ((uint64_t)VKA_ENV("DM_VK_MEM_RESERVE_LOW_MB", 300) << 20);   // (plus114: an emergency only; plus113 used the floor and gave it all back at the load's first images)
    if (s.mem_free && s.mem_free < need) res_give_n((int)((need - s.mem_free + RES_CHUNK - 1) / RES_CHUNK), "an image allocation with MemFree under the floor");
}
void vka_memtrim_room(uint64_t bytes, const char *what) {
    if (!atomic_load(&g_on) || bytes < ((uint64_t)VKA_ENV("DM_MEM_ROOM_MB", 128) << 20)) return;
    if (g_nres) { char w[96]; snprintf(w, sizeof w, "room for %s of %.0f MiB", what, bytes / (double)VKMT_MIB); res_give(w); }   // PEANUTS(plus) plus113: the reserve first
    vkmt_sys s; mt_sys(&s); uint64_t t0 = mt_now();
    static _Atomic int nl;
    // plus68: the image and the floor (DM_MEM_ROOM_FLOOR_MB, 768) beside it: plus66's "size + 256 MiB" found 650 MiB enough for the 299 MiB shadow target, the load went on
    // allocating, and lmkd ended the game 15 frames later (the GPU agent's gsum run; 2 of 3 survived)
    uint64_t floor_b = mt_floor();
    if (s.mem_free >= bytes + floor_b) { if (atomic_fetch_add(&nl, 1) < 16) LOG("[mem] room for %s (%.0f MiB): MemFree %.0f MiB is enough, nothing paged", what, bytes / (double)VKMT_MIB, s.mem_free / (double)VKMT_MIB); return; }
    pthread_mutex_lock(&g_rmu);
    uint64_t want = bytes + floor_b - s.mem_free;   // (what MemFree lacks)
    uint64_t my = ++g_room_seq; g_room_need = want + want / 2; g_room_moved = 0; pthread_cond_broadcast(&g_rcv);
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); uint64_t ms = (uint64_t)VKA_ENV("DM_MEM_ROOM_MS", 800);
    dl.tv_sec += (time_t)(ms / 1000); dl.tv_nsec += (long)(ms % 1000) * 1000000L; if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    while (g_room_done_seq < my) if (pthread_cond_timedwait(&g_rdone, &g_rmu, &dl)) break;
    uint64_t moved = g_room_moved; int done = g_room_done_seq >= my;
    pthread_mutex_unlock(&g_rmu);
    vkmt_sys a; mt_sys(&a);
    if (atomic_fetch_add(&nl, 1) < 32) LOG("[mem] room for %s (%.0f MiB): MemFree %.0f -> %.0f MiB, MemAvailable %.0f, %.0f MiB of guest memory paged to swap, %.0f MiB of data file maps asked to drop, %s after %.0f ms", what, bytes / (double)VKMT_MIB,
                                           s.mem_free / (double)VKMT_MIB, a.mem_free / (double)VKMT_MIB, a.mem_avail / (double)VKMT_MIB, moved / (double)VKMT_MIB, g_room_file / (double)VKMT_MIB, done ? "done" : "not done (went on)", (mt_now() - t0) / 1e6);
}
static void mt_urgent_extras(uint64_t g_lo, uint64_t g_hi, const vkmt_sys *s) {
    mt_cctx x = {g_lo, g_hi, 0, 0, 0};
    uint64_t t0 = mt_now(); mt_lines("/proc/self/maps", mt_cold_line, &x);
    int purged = mallopt(M_PURGE, 0);
    vkmt_sys a; mt_sys(&a);
    LOG("[mem] pager urgent: %d file maps (%.0f MiB of addresses) marked cold, malloc purge %s; resident %.0f -> %.0f MiB (%.1f ms)", x.n, x.bytes / (double)VKMT_MIB,
        purged == 1 ? "done" : "not supported", s->rss / (double)VKMT_MIB, a.rss / (double)VKMT_MIB, (mt_now() - t0) / 1e6);
}
#define MT_HIST 16   // the passes the burst looks back over (with DM_MEM_TRIM_MS 250: 4 s)
static void *mt_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "dm-memtrim");
    zt_install();   // PEANUTS(plus): DM_MEM_ZTRACE
    // PEANUTS(plus): a background thread: nice 10, so its page walks and pageouts take cores the game's threads leave (it was the busiest thread in long frames
    // while loading; DM_VK_MEM_TRIM_NICE=<n>, default 0 = as before: three of four runs at nice 10 or after it were killed by the low-memory killer while loading, the pager
    // having paged 0.6-1.1 GB out instead of 1.8, so it stays at the default priority until that is understood)
    { int nv = VKA_ENV("DM_VK_MEM_TRIM_NICE", 0); if (nv > 0) setpriority(PRIO_PROCESS, (id_t)gettid(), nv); }
    int stat_on = VKA_ENV("DM_MEM_STAT", 1) != 0, pager = atomic_load(&g_on);
    size_t pg = (size_t)getpagesize();
    uint64_t last_line = 0, last_rss = 0, last_urgent_line = 0, last_pager_line = 0, last_extras = 0, burst_until = 0, t_start = mt_now(); uint32_t pass = 0, idle_n = 0; int last_level = 0, maps_age = 0, reds = 0;
    uint64_t h_rss[MT_HIST] = {0}, h_alias[MT_HIST] = {0}; unsigned hn = 0;
    uint64_t h_back[MT_HIST] = {0}, pause_until = 0, raise = 0, last_thrash = 0, last_raise_decay = 0, ceil_until = 0; int thrash_logs = 0;
    for (;;) {
        vkmt_sys s; mt_sys(&s);
        vkmt_cfg c = vkmt_cfg_default(s.mem_total);
        c.avail_pct = VKA_ENV("DM_MEM_TRIM_AVAIL_PCT", c.avail_pct); c.urgent_pct = VKA_ENV("DM_MEM_TRIM_URGENT_PCT", c.urgent_pct);
        c.swap_keep_pct = VKA_ENV("DM_MEM_TRIM_SWAP_PCT", c.swap_keep_pct);
        c.comfort_pct = VKA_ENV("DM_VK_MEM_TRIM_COMFORT_PCT", 0);   // PEANUTS(plus): vka_memtrim.h vkmt_level
        c.size_avail_pct = VKA_ENV("DM_VK_MEM_TRIM_SIZE_AVAIL_PCT", c.size_avail_pct);   // PEANUTS(plus): vka_memtrim.h vkmt_level (the profile's vk_tune may set it)
        { int r = VKA_ENV("DM_MEM_TRIM_RSS_MB", 0); if (r > 0) c.rss_target = (uint64_t)r << 20; }
        c.gentle_mb = (uint32_t)VKA_ENV("DM_MEM_TRIM_MB", (int)c.gentle_mb); c.urgent_mb = (uint32_t)VKA_ENV("DM_MEM_TRIM_URGENT_MB", (int)c.urgent_mb);
        uint64_t now = mt_now();
        uint8_t *gb; size_t gs; svc_guest_range(&gb, &gs);
        // The burst: growth over the last MT_HIST passes, held 10 s after it
        { uint8_t *st; size_t ss, heap; uint64_t alias = 0; if (gb) svc_guest_regions(&st, &ss, &heap, &alias);
          unsigned o = hn >= MT_HIST ? hn % MT_HIST : 0;
          if (hn && vkmt_burst(h_rss[o], s.rss, h_alias[o], alias, (uint64_t)VKA_ENV("DM_MEM_TRIM_BURST_MB", 192) << 20, 128 * VKMT_MIB)) burst_until = now + 10000000000ull;
          h_rss[hn % MT_HIST] = s.rss; h_alias[hn % MT_HIST] = alias; hn++; }
        int burst = now < burst_until;
        // Thrash guard: pages coming back faster than DM_MEM_TRIM_BACK_MB a second over the last passes mean the target is under the game's working set: the target goes
        // up 256 MiB (at most to 45 % of MemTotal) and the pager pauses 3 s; 10 s without, the raise goes down 64 MiB. A pager that keeps the game faulting stalls it, and the
        // stall is what lmkd's critical pressure counts
        { unsigned o = hn > MT_HIST ? (hn - 1) % MT_HIST : 0; uint64_t back_now = g_st.back, bo = hn > MT_HIST ? h_back[o] : 0; h_back[(hn - 1) % MT_HIST] = back_now;
          double secs = (double)MT_HIST * VKA_ENV("DM_MEM_TRIM_MS", 250) / 1000.0, rate = hn > MT_HIST ? (back_now - bo) * (double)pg / VKMT_MIB / secs : 0;
          if (rate >= VKA_ENV("DM_MEM_TRIM_BACK_MB", 24) && now >= pause_until) {
              pause_until = now + 3000000000ull; uint64_t cap = s.mem_total / 100 * 45; raise += 256 * VKMT_MIB; if (c.rss_target + raise > cap) raise = cap > c.rss_target ? cap - c.rss_target : 0;
              last_thrash = now; if (thrash_logs++ < 16) LOG("[mem] pager: %.0f MiB a second came back: paused 3 s, target up to %.0f MiB", rate, (c.rss_target + raise) / (double)VKMT_MIB); }
          else if (raise && now - last_thrash >= 10000000000ull && now - last_raise_decay >= 10000000000ull) { raise = raise > 64 * VKMT_MIB ? raise - 64 * VKMT_MIB : 0; last_raise_decay = now; } }
        c.rss_target += raise;
        int level = pager ? vkmt_level(&s, &c, burst) : VKMT_NONE;
        { extern _Atomic int vka_memtrim_level_pub; atomic_store_explicit(&vka_memtrim_level_pub, level, memory_order_relaxed); }   // PEANUTS(plus): the stats page
        // The image cache's ceiling (vka_tex.c): DM_MEM_TRIM_IMG_MB (1024) while urgent, twice that while gentle, held 20 s after
        if (pager) { int im = VKA_ENV("DM_MEM_TRIM_IMG_MB", 1024); uint64_t want = im <= 0 ? 0 : level == VKMT_URGENT ? (uint64_t)im << 20 : level == VKMT_GENTLE ? (uint64_t)im << 21 : 0;
          static uint64_t held; if (want && (!held || want < held || now >= ceil_until)) { held = want; ceil_until = now + 20000000000ull; vka_tex_mem_ceiling(held); }
          else if (!want && held && now >= ceil_until) { held = 0; vka_tex_mem_ceiling(0); } }
        if (stat_on && gb) {
            uint64_t d = s.rss > last_rss ? s.rss - last_rss : last_rss - s.rss, step = (uint64_t)VKA_ENV("DM_MEM_STAT_STEP_MB", 384) << 20;
            const char *why = NULL;
            if (!last_line || now - last_line >= (uint64_t)VKA_ENV("DM_MEM_STAT_S", 60) * 1000000000ull) why = "periodic";
            else if (step && d >= step && now - last_line >= 5000000000ull) why = s.rss > last_rss ? "it grew" : "it shrank";
            else if (level == VKMT_URGENT && last_level != VKMT_URGENT && now - last_urgent_line >= 10000000000ull) { why = "the pager turned urgent"; last_urgent_line = now; }
            if (why) { mt_line(&s, level, why); last_line = now; last_rss = s.rss; }
            { static uint64_t last_census; int cs = VKA_ENV("DM_MEM_CENSUS", 0);   // PEANUTS(plus): the heap census (above)
              if (cs > 0 && (!last_census || now - last_census >= (uint64_t)cs * 1000000000ull)) { last_census = now; mt_census(); zt_report(); } }
        }
        // plus60: the chunks are looked at every 2 s while the pager is idle too (DM_MEM_TRIM_OBSERVE), so each one's calm time is known when it is needed
        uint32_t now_ds = (uint32_t)((now - t_start) / 100000000ull), quiet = (uint32_t)VKA_ENV("DM_MEM_TRIM_QUIET_S", 8) * 10;
        if (pager && gb && !g_ch) { g_nch = (size_t)(gs / VKMT_CHUNK) + 1; g_ch = calloc(g_nch, sizeof *g_ch); g_cur = (uint64_t)(uintptr_t)gb; g_hint_lo = g_cur; g_hint_hi = g_cur + gs; if (!g_ch) { VRED("[mem] pager: no memory for its table: off"); atomic_store(&g_on, 0); pager = 0; continue; } }
        // plus113: the reserve: given back when MemFree runs low while the process grows or the pager works, or when the system stalls; taken while calm
        { static uint64_t pf; uint64_t full_d = s.psi_full_us && pf ? s.psi_full_us - pf : 0; pf = s.psi_full_us;
          if (g_nres && full_d >= 100000) res_give("the system stalled"); }
        { int pend; pthread_mutex_lock(&g_rmu); pend = g_room_need && g_room_done_seq < g_room_seq; pthread_mutex_unlock(&g_rmu);
          if (pager && gb) res_take(&s, !burst && level == VKMT_NONE && !pend, now); }
        // plus115: back off while the system stalls (DM_VK_MEM_PSI_BACKOFF, 0 = off; ms of PSI "some" in a pass, Ocarina of Time's profile 40): the vendor lmkd, once a
        // critical event fired, kills one process each 100 ms poll for ~2 s while the system is in reclaim or compaction or pages refault (plus113 watch + lmkd log: 25 kills
        // at MemFree 440-830 MiB, the game last). Our pageouts are reclaim and their pages refault: for 3 s after such a pass no floor pass, no regular pageout and no extras
        static uint64_t bo_until, bo_some; int backoff = 0;
        { int ms = VKA_ENV("DM_VK_MEM_PSI_BACKOFF", 0); uint64_t sd = s.psi_some_us && bo_some ? s.psi_some_us - bo_some : 0; bo_some = s.psi_some_us;
          if (ms > 0 && sd >= (uint64_t)ms * 1000) { if (now >= bo_until) { static int nb; if (nb++ < 24) LOG("[mem] backoff: %.0f ms of memory stall in the last pass: no pageouts for 3 s (MemFree %.0f MiB)", sd / 1e3, s.mem_free / (double)VKMT_MIB); } bo_until = now + 3000000000ull; }
          backoff = now < bo_until; }
        // plus68: a MemFree floor while the process grows (a burst) or the pager works: under DM_MEM_ROOM_FLOOR_MB (768) the same room pass runs for what is missing and
        // 256 MiB, at most every 2 s, with no waiter. The kills came with MemFree at 226-577 MiB in the frames after the large allocations, while the load went on
        { static uint64_t last_floor; uint64_t fl = mt_floor();
          if (pager && gb && g_ch && !backoff && s.mem_free && s.mem_free < fl && (burst || level != VKMT_NONE) && now - last_floor >= 2000000000ull && vkmt_swap_ok(&s, &c)) {
              uint64_t w = fl + (256ull << 20) - s.mem_free;
              if (g_nres) { res_give_n((int)((w + RES_CHUNK - 1) / RES_CHUNK), "MemFree under the floor"); last_floor = now - 1500000000ull; }   // plus113: the reserve before any paging (looked at again in 0.5 s)
              else {
              pthread_mutex_lock(&g_rmu); if (!(g_room_need && g_room_done_seq < g_room_seq)) { g_room_seq++; g_room_need = w + w / 2; } pthread_mutex_unlock(&g_rmu);
              last_floor = now; static int nfl; if (nfl++ < 24) LOG("[mem] floor: MemFree %.0f MiB under %.0f while %s: a room pass", s.mem_free / (double)VKMT_MIB, fl / (double)VKMT_MIB, burst ? "the process grows" : "the pager works"); } } }
        // plus65: a request for room (vka_memtrim_room): an urgent pass of its size now, whatever the level (the quiet rule holds), then the waiter is told
        { uint64_t need = 0, seq = 0; pthread_mutex_lock(&g_rmu); if (g_room_need && g_room_done_seq < g_room_seq) { need = g_room_need; seq = g_room_seq; } pthread_mutex_unlock(&g_rmu);
          if (need && pager && gb && g_ch) {
              uint64_t g_lo = (uint64_t)(uintptr_t)gb, t0r = mt_now();
              { uint8_t *st; size_t ss, heap; uint64_t alias; svc_guest_regions(&st, &ss, &heap, &alias);
                if (!mt_runs(g_lo, g_lo + gs, (uint64_t)(uintptr_t)st, (uint64_t)(uintptr_t)st + ss) && !reds++) VRED("[mem] pager: /proc/self/maps not read whole"); g_stale = 0; maps_age = 0; }
              uint64_t budget = vkmt_swap_ok(&s, &c) ? need / pg : 0, b0 = budget, o0 = g_st.out + g_st.hint_out;
              if (budget && VKA_ENV("DM_MEM_TRIM_HINTS", 1)) g_st.hint_out += mt_hints(&budget, pg);
              // plus66: plus65's room pass took only chunks quiet for 8 s and found 29 MiB of the 450 it was asked (OoT died at the 299 MiB allocation all the same): now first
              // the clean pages of the process's own data file maps (the RomFS, a NUP's temporary file: MADV_PAGEOUT drops them, the file has them), then guest chunks quiet
              // for 2 s, then any guest chunk not hot, until MemFree has the room or the walk has seen every chunk
              // plus114: DM_VK_MEM_ROOM_FILE_COLD=1 only marks them cold (the kernel drops them when it reclaims): dropped at once, the game read them back (file refaults of
              // 50-220 MiB a half second after the load in plus113's watch lines, which keep the vendor lmkd's critical-pressure kills going)
              mt_cctx fx = {g_lo, g_lo + gs, 0, 0, VKA_ENV("DM_VK_MEM_ROOM_FILE_COLD", 0) ? MADV_COLD : MADV_PAGEOUT}; mt_lines("/proc/self/maps", mt_cold_line, &fx);
              vkmt_sys s2; mt_sys(&s2); uint64_t want_free = need * 2 / 3 + (256ull << 20);
              if (budget && s2.mem_free < want_free) mt_walk(g_lo, &budget, pass, pg, 16384, 1, now_ds, quiet < 20 ? quiet : 20, 0);
              // plus114: DM_VK_MEM_ROOM_ANY=0: no second walk over chunks that are not quiet (the pages came back at once: anon refaults and the pager's 1-2 s passes)
              mt_sys(&s2); if (budget && s2.mem_free < want_free && VKA_ENV("DM_VK_MEM_ROOM_ANY", 1)) mt_walk(g_lo, &budget, pass, pg, 16384, 1, now_ds, 0, 0);
              g_room_file = fx.bytes;
              mallopt(M_PURGE, 0);
              pass++; g_st.pass_ns += mt_now() - t0r; (void)b0;
              { vkmt_sys s3; mt_sys(&s3); static int nrd; if (nrd++ < 32) LOG("[mem] room pass done: %.0f MiB of guest memory paged to swap, %.0f MiB of data file maps asked to drop, MemFree now %.0f MiB, %.0f ms", (g_st.out + g_st.hint_out - o0) * (double)pg / VKMT_MIB, g_room_file / (double)VKMT_MIB, s3.mem_free / (double)VKMT_MIB, (mt_now() - t0r) / 1e6); }   // (the waiter may have gone on: its line is written at its own time)
              pthread_mutex_lock(&g_rmu); g_room_moved = (g_st.out + g_st.hint_out - o0) * pg; g_room_done_seq = seq; g_room_need = 0; pthread_cond_broadcast(&g_rdone); pthread_mutex_unlock(&g_rmu);
          } else if (need) { pthread_mutex_lock(&g_rmu); g_room_done_seq = seq; g_room_need = 0; pthread_cond_broadcast(&g_rdone); pthread_mutex_unlock(&g_rmu); } }
        // plus65: the system's full memory stall (PSI "full" total) per pass: a line when it grew 100 ms or more since the last pass, with what the process and the pager were doing
        { static uint64_t last_full, last_t; static int nst; if (s.psi_full_us && last_full && s.psi_full_us - last_full >= 100000 && nst < 60) { nst++;
              LOG("[mem] stall: %.0f ms of full memory stall in the last %.0f ms (resident %.0f MiB, MemFree %.0f, MemAvailable %.0f, swap free %.0f MiB, pager %s)", (s.psi_full_us - last_full) / 1e3,
                  (now - last_t) / 1e6, s.rss / (double)VKMT_MIB, s.mem_free / (double)VKMT_MIB, s.mem_avail / (double)VKMT_MIB, s.swap_free / (double)VKMT_MIB, level == VKMT_URGENT ? "urgent" : level ? "gentle" : "idle"); }
          last_full = s.psi_full_us; last_t = now; }
        if (pager && gb && level == VKMT_NONE && ++idle_n % 4 == 0 && VKA_ENV("DM_MEM_TRIM_OBSERVE", 1)) {
            uint64_t g_lo = (uint64_t)(uintptr_t)gb, nob = 0;
            if (g_stale || ++maps_age >= 8) { uint8_t *st; size_t ss, heap; uint64_t alias; svc_guest_regions(&st, &ss, &heap, &alias);
                if (!mt_runs(g_lo, g_lo + gs, (uint64_t)(uintptr_t)st, (uint64_t)(uintptr_t)st + ss) && !reds++) VRED("[mem] pager: /proc/self/maps not read whole"); g_stale = 0; maps_age = 0; }
            mt_walk(g_lo, &nob, pass, pg, 4096, 0, now_ds, quiet, 1);
        }
        if (pager && gb && level != VKMT_NONE) {
            uint64_t t0 = now, g_lo = (uint64_t)(uintptr_t)gb, g_hi = g_lo + gs;
            if (!g_ch) { g_nch = (size_t)(gs / VKMT_CHUNK) + 1; g_ch = calloc(g_nch, sizeof *g_ch); g_cur = g_lo; g_hint_lo = g_lo; g_hint_hi = g_hi; if (!g_ch) { VRED("[mem] pager: no memory for its table: off"); atomic_store(&g_on, 0); pager = 0; continue; } }
            if (level == VKMT_URGENT && !backoff && now - last_extras >= 10000000000ull && VKA_ENV("DM_MEM_TRIM_EXTRAS", 1)) { mt_urgent_extras(g_lo, g_hi, &s); last_extras = now; }
            if (g_stale || ++maps_age >= 8) {
                uint8_t *st; size_t ss, heap; uint64_t alias; svc_guest_regions(&st, &ss, &heap, &alias);
                if (!mt_runs(g_lo, g_hi, (uint64_t)(uintptr_t)st, (uint64_t)(uintptr_t)st + ss) && !reds++) VRED("[mem] pager: /proc/self/maps not read whole");
                g_stale = 0; maps_age = 0;
            }
            uint64_t budget = (uint64_t)(level == VKMT_URGENT ? c.urgent_mb : c.gentle_mb) * VKMT_MIB / pg;
            if (now < pause_until || backoff) budget = 0;   // (plus115: and while backing off)
            if (!vkmt_swap_ok(&s, &c)) { g_st.noswap++; budget = 0; }   // (no room in swap: nothing; lmkd counts low swap as a reason to kill)
            if (budget && VKA_ENV("DM_MEM_TRIM_HINTS", 1)) g_st.hint_out += mt_hints(&budget, pg);
            mt_walk(g_lo, &budget, pass, pg, level == VKMT_URGENT ? 8192 : 2048, level == VKMT_URGENT, now_ds, quiet, 0);
            g_st.pass_ns += mt_now() - t0;
            if (atomic_load(&g_madv_ok) == 0 && atomic_load(&g_einval) >= 64) { VRED("[mem] pager: the kernel refuses MADV_PAGEOUT (64 times, none taken): off"); atomic_store(&g_on, 0); pager = 0; }
            if (now - last_pager_line >= 10000000000ull || (level == VKMT_URGENT && last_level != VKMT_URGENT && now - last_pager_line >= 3000000000ull)) {
                mt_stat d = g_st;
                LOG("[mem] pager %s%s%s (resident %.0f MiB, target %.0f, MemAvailable %.0f, MemFree %.0f, swap free %.0f of %.0f%s, PSI some %.1f): %.0f MiB moved to swap in the last %.1f s (%.0f by upload hints), %.0f MiB came back, %llu chunks paged, %llu hot; %.1f ms of work; in all %.0f MiB out; %llu read-aheads of chunks coming back",
                    level == VKMT_URGENT ? "urgent" : "gentle", burst ? ", burst" : "", now < pause_until ? ", paused (pages coming back)" : "", s.rss / (double)VKMT_MIB, c.rss_target / (double)VKMT_MIB, s.mem_avail / (double)VKMT_MIB,
                    s.mem_free / (double)VKMT_MIB, s.swap_free / (double)VKMT_MIB, s.swap_total / (double)VKMT_MIB,
                    d.noswap != g_st_line.noswap ? ": too little swap free, paused" : "", s.psi_some10,
                    (d.out + d.hint_out - g_st_line.out - g_st_line.hint_out) * pg / (double)VKMT_MIB, last_pager_line ? (now - last_pager_line) / 1e9 : 0.0,
                    (d.hint_out - g_st_line.hint_out) * pg / (double)VKMT_MIB, (d.back - g_st_line.back) * pg / (double)VKMT_MIB,
                    (unsigned long long)(d.chunks - g_st_line.chunks), (unsigned long long)d.hot,
                    (d.pass_ns - g_st_line.pass_ns) / 1e6, (d.out + d.hint_out) * pg / (double)VKMT_MIB, (unsigned long long)(d.prefetch - g_st_line.prefetch));
                g_st_line = d; last_pager_line = now;
            }
            pass++;
        }
        last_level = level;
        { uint64_t wait_us = (uint64_t)VKA_ENV("DM_MEM_TRIM_MS", 250) * (level != VKMT_NONE ? 1000 : 2000); struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);   // (a room request wakes it)
          dl.tv_sec += (time_t)(wait_us / 1000000); dl.tv_nsec += (long)(wait_us % 1000000) * 1000L; if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
          pthread_mutex_lock(&g_rmu); if (!(g_room_need && g_room_done_seq < g_room_seq)) pthread_cond_timedwait(&g_rcv, &g_rmu, &dl); pthread_mutex_unlock(&g_rmu); }
    }
    return NULL;
}
// PEANUTS(plus) plus113: the watch (DM_VK_MEM_WATCH=1; Ocarina of Time's profile): its own thread, so it writes while the pager thread is busy in a room pass. Every
// 250 ms; a "[mem] watch" line every 500 ms while MemFree is under 1 GiB or the system stalled, at most DM_VK_MEM_WATCH_MAX (400) lines: what the kernel did since the
// last line (PSI some/full ms, direct-reclaim stalls, compaction stalls, pages scanned and taken by kswapd / direct reclaim, swapped in/out, refaults), the file cache,
// dirty pages, anonymous pages, the process's GPU memory and the reserve. It tells which pressure lmkd saw
typedef struct { uint64_t v[12]; } mt_vm;
static const char *const mt_vm_keys[12] = {"allocstall_normal ", "allocstall_movable ", "compact_stall ", "pgscan_kswapd ", "pgscan_direct ", "pgsteal_kswapd ", "pgsteal_direct ",
                                          "pswpin ", "pswpout ", "workingset_refault_anon ", "workingset_refault_file ", "pgmajfault "};
static void mt_vmstat(mt_vm *m) {
    static char b[16384]; size_t n = mt_slurp("/proc/vmstat", b, sizeof b); memset(m, 0, sizeof *m); if (!n) return;
    for (int k = 0; k < 12; k++) { size_t kl = strlen(mt_vm_keys[k]); for (const char *p = b; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
        if (!strncmp(p, mt_vm_keys[k], kl)) { m->v[k] = strtoull(p + kl, NULL, 10); break; } }
}
static void *mt_watch(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "dm-memwatch");
    int maxl = VKA_ENV("DM_VK_MEM_WATCH_MAX", 400), lines = 0; double pgm = getpagesize() / (double)VKMT_MIB;
    char b[4096]; mt_vm v0; mt_vmstat(&v0); uint64_t some0 = 0, full0 = 0, t0 = mt_now(), tick = 0;
    { size_t n = mt_slurp("/proc/pressure/memory", b, sizeof b); if (n) { some0 = vkmt_psi_total(b, n, "some"); full0 = vkmt_psi_total(b, n, "full"); } }
    while (lines < maxl) {
        usleep(250000); tick++;
        size_t n = mt_slurp("/proc/meminfo", b, sizeof b); if (!n) continue;
        uint64_t fr = vkmt_field(b, n, "MemFree:"), av = vkmt_field(b, n, "MemAvailable:"), af = vkmt_field(b, n, "Active(file):"), inf = vkmt_field(b, n, "Inactive(file):"),
                 dirty = vkmt_field(b, n, "Dirty:") + vkmt_field(b, n, "Writeback:"), anon = vkmt_field(b, n, "AnonPages:"), swt = vkmt_field(b, n, "SwapTotal:"), swf = vkmt_field(b, n, "SwapFree:");
        uint64_t some = 0, full = 0; { size_t m2 = mt_slurp("/proc/pressure/memory", b, sizeof b); if (m2) { some = vkmt_psi_total(b, m2, "some"); full = vkmt_psi_total(b, m2, "full"); } }
        uint64_t fd = full > full0 ? full - full0 : 0;
        int hot = (fr && fr < (1ull << 30)) || fd >= 50000;
        if (!hot) { some0 = some; full0 = full; mt_vmstat(&v0); t0 = mt_now(); continue; }   // (calm: the next line counts from here)
        if (tick % 2 && fd < 50000) continue;                                               // (a line every 500 ms, at once on a stall)
        mt_vm v1; mt_vmstat(&v1); uint64_t d[12]; for (int k = 0; k < 12; k++) d[k] = v1.v[k] > v0.v[k] ? v1.v[k] - v0.v[k] : 0;
        uint64_t ku = mt_kgsl_file("gpumem_unmapped"), km = mt_kgsl_file("gpumem_mapped"); uint64_t kg = (ku == UINT64_MAX ? 0 : ku) + (km == UINT64_MAX ? 0 : km);
        LOG("[mem] watch (%.0f ms): MemFree %.0f MiB, MemAvailable %.0f, file cache %.0f (inactive %.0f), dirty %.0f, anon %.0f, swap used %.0f; GPU %.0f, reserve %d MiB; "
            "PSI some %.0f full %.0f ms; stalls: reclaim %llu, compaction %llu; scanned/taken MiB kswapd %.0f/%.0f, direct %.0f/%.0f; swap in/out %.0f/%.0f MiB; refaults anon %.0f file %.0f MiB; major faults %llu",
            (mt_now() - t0) / 1e6, fr / (double)VKMT_MIB, av / (double)VKMT_MIB, (af + inf) / (double)VKMT_MIB, inf / (double)VKMT_MIB, dirty / (double)VKMT_MIB, anon / (double)VKMT_MIB,
            (swt - swf) / (double)VKMT_MIB, kg / (double)VKMT_MIB, (int)(atomic_load(&g_res_n_pub) * (RES_CHUNK >> 20)), (some - some0) / 1e3, fd / 1e3,
            (unsigned long long)(d[0] + d[1]), (unsigned long long)d[2], d[3] * pgm, d[5] * pgm, d[4] * pgm, d[6] * pgm, d[7] * pgm, d[8] * pgm, d[9] * pgm, d[10] * pgm, (unsigned long long)d[11]);
        lines++; some0 = some; full0 = full; v0 = v1; t0 = mt_now();
    }
    return NULL;
}
static void mt_start_once(void) {
    int on = mt_default_on();
    atomic_store(&g_on, on);
    { uint8_t *gb; size_t gs; svc_guest_range(&gb, &gs); if (gb) { g_hint_lo = (uint64_t)(uintptr_t)gb; g_hint_hi = g_hint_lo + gs; } }
    if (!on && !VKA_ENV("DM_MEM_STAT", 1)) return;
    pthread_t th; if (pthread_create(&th, NULL, mt_main, NULL)) { VRED("[mem] the memory thread did not start"); atomic_store(&g_on, 0); return; }
    pthread_detach(th);
    if (VKA_ENV("DM_VK_MEM_WATCH", 0)) { pthread_t tw; if (!pthread_create(&tw, NULL, mt_watch, NULL)) pthread_detach(tw); }   // PEANUTS(plus) plus113
    VLOG("memory: the cold-page pager is %s (DM_MEM_TRIM%s); a [mem] process line every minute and at a change of %d MiB (DM_MEM_STAT, DM_MEM_STAT_STEP_MB)",
         on ? "on: guest pages not touched lately go to swap while MemAvailable is low or the process is large" : "off", getenv("DM_MEM_TRIM") ? "" : ", the default for this title", VKA_ENV("DM_MEM_STAT_STEP_MB", 384));
}
void vka_memtrim_start(void) { static pthread_once_t o = PTHREAD_ONCE_INIT; pthread_once(&o, mt_start_once); }
#endif
