// PEANUTS(plus): zero-size allocations counted by caller (DM_MEM_ZTRACE; the memory thread, vka_memtrim.c). Its own file: <elf.h> and the replay's headers
// (linux/elf.h) define the ELF types twice
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

// PEANUTS(plus): DM_MEM_ZTRACE=1 (read at the pager thread's start): zero-size allocations counted by caller. malloc(0) and calloc with a zero count return a real
// block (scudo's smallest chunk) that malloc_iterate reports as 0 bytes, so the census above saw a game's idle heap grow by ~100,000 blocks a minute at 0 MiB while
// mallinfo grew 3.4 MiB a minute. The GOT slots of malloc / calloc / realloc in every loaded library but libc and the linker are pointed at counting wrappers;
// each census then names the top callers (dladdr)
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
int vka_zt_install(void) {
    z_real_malloc = (void *(*)(size_t))dlsym(RTLD_DEFAULT, "malloc"); z_real_calloc = (void *(*)(size_t, size_t))dlsym(RTLD_DEFAULT, "calloc"); z_real_realloc = (void *(*)(void *, size_t))dlsym(RTLD_DEFAULT, "realloc");
    if (!z_real_malloc || !z_real_calloc || !z_real_realloc) return 0;
    dl_iterate_phdr(zt_phdr, NULL);
    return zt_patched;
}
int vka_zt_report(char *out, size_t outn, unsigned long long *totp, unsigned long long *dropp) {
    if (!zt_patched) return 0;
    size_t o = 0; out[0] = 0; static uint8_t used[ZT_N]; memset(used, 0, sizeof used); uint64_t tot = 0;
    for (int i = 0; i < ZT_N; i++) tot += atomic_load(&g_zt_n[i]) - atomic_load(&g_zt_prev[i]);
    for (int row = 0; row < 8; row++) { int best = -1; uint64_t bd = 0;
        for (int i = 0; i < ZT_N; i++) { uint64_t d = atomic_load(&g_zt_n[i]) - atomic_load(&g_zt_prev[i]); if (!used[i] && d > bd) { bd = d; best = i; } }
        if (best < 0) break; used[best] = 1; uintptr_t pc = atomic_load(&g_zt_pc[best]); Dl_info di; const char *lib = "?", *fn = "?"; uintptr_t off = pc;
        if (dladdr((void *)pc, &di)) { if (di.dli_fname) { lib = strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname; off = pc - (uintptr_t)di.dli_fbase; } if (di.dli_sname) fn = di.dli_sname; }
        o += (size_t)snprintf(out + o, o < outn ? outn - o : 0, " %s+%#lx (%s) %llu;", lib, (unsigned long)off, fn, (unsigned long long)bd); if (o >= outn) o = outn - 1; }
    for (int i = 0; i < ZT_N; i++) atomic_store(&g_zt_prev[i], atomic_load(&g_zt_n[i]));
    *totp = tot; *dropp = atomic_load(&g_zt_drop); return 1;
}
