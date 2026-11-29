// PEANUTS(plus): the memory line's and the cold-page pager's pure parts (dm/gfx/vk_android/vka_memtrim.h): maps and smaps lines by kind, what the pager may ask of a
// map (never placed memory, executable, stack or private file maps), /proc/meminfo, PSI and status fields, the pressure level, a chunk's learning, the hints' inner pages
#include <stdio.h>
#include "../../gfx/vk_android/vka_memtrim.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define MIB VKMT_MIB
#define GIB (1024 * MIB)
#define GLO 0x4000000000ull
#define GHI (GLO + 0x468000000ull)
#define SLO (GLO + 0x210000000ull)
#define SHI (SLO + 0x10000000ull)

static int line(const char *s, vkmt_line *l) { return vkmt_parse_line(s, s + strlen(s), l); }
static int kind_of(const char *s) { vkmt_line l; return line(s, &l) ? vkmt_kind(&l, GLO, GHI) : -1; }
static int page_of(const char *s) { vkmt_line l; if (!line(s, &l)) return -1; return vkmt_pageable(&l, vkmt_kind(&l, GLO, GHI), SLO, SHI); }

int main(void) {
    vkmt_line l;
    // Lines
    CHECK(line("4010000000-4010200000 rw-p 00000000 00:00 0                                [anon:nxnative guest]", &l) && l.lo == 0x4010000000ull && l.hi == 0x4010200000ull
          && !strcmp(l.perms, "rw-p") && l.nlen == strlen("[anon:nxnative guest]"), "a guest line");
    CHECK(line("7f00000000-7f00001000 r--p 00000000 fd:01 123   /system/lib64/libc.so", &l) && l.nlen == strlen("/system/lib64/libc.so"), "a library line");
    CHECK(line("7f00000000-7f00001000 ---p 00000000 00:00 0 ", &l) && l.nlen == 0, "an unnamed line");
    CHECK(!line("Rss:                 123 kB", &l) && !line("VmFlags: rd wr mr", &l) && !line("", &l), "field lines are not maps");
    // Kinds
    CHECK(kind_of("4010000000-4010200000 rw-p 00000000 00:00 0   [anon:nxnative guest]") == VKMT_G_ANON, "guest anonymous");
    CHECK(kind_of("4010000000-4010200000 rw-p 00000000 00:00 0 ") == VKMT_G_ANON, "guest unnamed");
    CHECK(kind_of("4010000000-4010200000 rw-s 1a000 00:0e 456   /dev/kgsl-3d0") == VKMT_G_PLACED, "placed");
    CHECK(kind_of("4010000000-4010200000 rw-s 00000000 fd:20 789   /data/user/0/x/cache/#789 (deleted)") == VKMT_G_FILE, "file-backed pool");
    CHECK(kind_of("7a00000000-7a00200000 rw-s 1a000 00:0e 456   /dev/kgsl-3d0") == VKMT_KGSL, "driver kgsl");
    CHECK(kind_of("7a00000000-7a00200000 rw-p 00000000 00:00 0   [anon:scudo:primary]") == VKMT_MALLOC, "scudo");
    CHECK(kind_of("7a00000000-7a00200000 rw-p 00000000 00:00 0   [anon:libc_malloc]") == VKMT_MALLOC, "libc_malloc");
    CHECK(kind_of("7a00000000-7a00200000 rw-p 00000000 00:00 0   [anon:dalvik-main space]") == VKMT_ANON, "ART");
    CHECK(kind_of("7a00000000-7a00200000 rw-s 00000000 00:0c 1   /dmabuf:") == VKMT_DEV, "dmabuf");
    CHECK(kind_of("7a00000000-7a00200000 r--p 00000000 fd:01 1   /storage/emulated/0/ROMs/game.nup") == VKMT_FILE, "a file");
    CHECK(kind_of("3fff000000-4000200000 rw-p 00000000 00:00 0 ") == VKMT_G_ANON, "a map across the block's start counts as the block's");
    // What the pager may ask
    CHECK(page_of("4010000000-4010200000 rw-p 00000000 00:00 0   [anon:nxnative guest]") == 1, "guest anonymous: pageout");
    CHECK(page_of("4010000000-4010200000 r--p 00000000 00:00 0   [anon:nxnative guest]") == 1, "write-protected (dirty tracker): pageout");
    CHECK(page_of("4010000000-4010200000 ---p 00000000 00:00 0   [anon:nxnative guest]") == 0, "no access (given back): nothing");
    CHECK(page_of("4010000000-4010200000 r-xp 00000000 00:00 0   [anon:nxnative guest]") == 0, "code: never");
    CHECK(page_of("4210000000-4210200000 rw-p 00000000 00:00 0   [anon:nxnative guest]") == 0, "the stack region: never");
    CHECK(page_of("420ff00000-4210100000 rw-p 00000000 00:00 0   [anon:nxnative guest]") == 0, "a map reaching into the stack region: never");
    CHECK(page_of("4010000000-4010200000 rw-s 1a000 00:0e 456   /dev/kgsl-3d0") == 0, "placed memory: never");
    CHECK(page_of("4010000000-4010200000 rw-s 00000000 fd:20 789   /data/user/0/x/cache/#789 (deleted)") == 1, "file-backed pool: pageout");
    CHECK(page_of("4010000000-4010200000 rw-s 00000000 00:01 789   /memfd:x (deleted)") == 0, "a memfd: never");
    CHECK(page_of("4010000000-4010200000 rw-p 00000000 fd:20 789   /data/user/0/x/cache/#789 (deleted)") == 0, "a private file map: never");
    CHECK(page_of("4010000000-4010200000 rw-s 00000000 fd:20 789   /data/app/x/base.apk") == 0, "a shared file map that is not the unlinked file: never");
    CHECK(page_of("7a00000000-7a00200000 rw-p 00000000 00:00 0   [anon:scudo:primary]") == 0, "outside the guest block: never");
    // smaps by kind
    {
        const char *t =
            "4010000000-4010200000 rw-p 00000000 00:00 0   [anon:nxnative guest]\nSize: 2048 kB\nRss:  1024 kB\nPss: 1024 kB\nSwap:  512 kB\nSwapPss: 512 kB\nVmFlags: rd wr mr mw me ac\n"
            "4010200000-4010400000 rw-s 1a000 00:0e 456   /dev/kgsl-3d0\nRss: 2048 kB\nSwap: 0 kB\n"
            "7a00000000-7a00200000 rw-p 00000000 00:00 0   [anon:scudo:primary]\nRss: 300 kB\nSwap: 100 kB\n";
        vkmt_acc a; vkmt_acc_init(&a);
        for (const char *s = t, *e; (e = strchr(s, '\n')); s = e + 1) vkmt_acc_line(&a, s, e, GLO, GHI);
        CHECK(a.maps == 3, "maps %ld", a.maps);
        CHECK(a.rss[VKMT_G_ANON] == 1024 << 10 && a.swap[VKMT_G_ANON] == 512 << 10, "guest anon %llu/%llu", (unsigned long long)a.rss[VKMT_G_ANON], (unsigned long long)a.swap[VKMT_G_ANON]);
        CHECK(a.rss[VKMT_G_PLACED] == 2048 << 10 && a.rss[VKMT_MALLOC] == 300 << 10 && a.swap[VKMT_MALLOC] == 100 << 10, "placed and malloc");
        CHECK(!memcmp(vkmt_kind_name[VKMT_KGSL], "kgsl", 4), "names");
    }
    // The system's numbers
    {
        const char *mi = "MemTotal:       15620912 kB\nMemFree:          471040 kB\nMemAvailable:    4683776 kB\nBuffers: 1 kB\nSwapTotal:       4194300 kB\nSwapFree:        3145728 kB\n";
        vkmt_sys s; memset(&s, 0, sizeof s);
        vkmt_meminfo(mi, strlen(mi), &s);
        CHECK(s.mem_total == 15620912ull << 10 && s.mem_free == 471040ull << 10 && s.mem_avail == 4683776ull << 10 && s.swap_total == 4194300ull << 10 && s.swap_free == 3145728ull << 10, "meminfo");
        const char *ps = "some avg10=12.50 avg60=3.10 avg300=0.80 total=123456\nfull avg10=4.25 avg60=1.00 avg300=0.20 total=6543\n";
        vkmt_psi(ps, strlen(ps), &s);
        CHECK(s.psi_some10 > 12.49 && s.psi_some10 < 12.51 && s.psi_full10 > 4.24 && s.psi_full10 < 4.26, "psi %f %f", s.psi_some10, s.psi_full10);
        CHECK(vkmt_avg10("", 0, "some") < 0, "no psi");
        CHECK(s.psi_full_us == 6543 && vkmt_psi_total(ps, strlen(ps), "some") == 123456 && vkmt_psi_total("", 0, "full") == 0, "psi totals %llu", (unsigned long long)s.psi_full_us);
        const char *st = "Name:\tx\nVmRSS:\t 7700000 kB\nRssAnon:\t 5000000 kB\nRssFile:\t 2600000 kB\nRssShmem:\t 100000 kB\nVmSwap:\t 0 kB\n";
        vkmt_status(st, strlen(st), &s);
        CHECK(s.rss == 7700000ull << 10 && s.rss_anon == 5000000ull << 10 && s.rss_file == 2600000ull << 10 && s.rss_shmem == 100000ull << 10 && s.vm_swap == 0, "status");
        CHECK(vkmt_field("XMemTotal: 5 kB\n", 16, "MemTotal:") == 0, "a key only at a line start");
    }
    // The level: the AYN Thor (15.2 GiB; target 30 %, 4.5 GiB)
    {
        uint64_t tot = 15255 * MIB; vkmt_cfg c = vkmt_cfg_default(tot); c.size_avail_pct = 0;   // (the size rules whatever MemAvailable: the plus27-plus60 rule)
        CHECK(c.rss_target == tot / 100 * 30, "target %llu", (unsigned long long)c.rss_target);
        vkmt_sys s = {.mem_total = tot, .mem_avail = 10 * GIB, .swap_total = 4 * GIB, .swap_free = 3 * GIB, .psi_some10 = 0, .psi_full10 = 0, .rss = 3 * GIB};
        CHECK(vkmt_level(&s, &c, 0) == VKMT_NONE, "the title screen at 3.0 GiB: idle");
        CHECK(vkmt_level(&s, &c, 1) == VKMT_NONE, "a burst under 3/4 of the target: idle");
        s.rss = 3738 * MIB; CHECK(vkmt_level(&s, &c, 0) == VKMT_GENTLE, "3.7 GiB (over 3/4): gentle");
        CHECK(vkmt_level(&s, &c, 1) == VKMT_URGENT, "3.7 GiB in a burst (Ocarina of Time's New Game, plus26): urgent");
        s.rss = 5599 * MIB; s.mem_avail = 6043 * MIB; CHECK(vkmt_level(&s, &c, 0) == VKMT_URGENT, "over the target with 6 GiB available: urgent");
        s.rss = 3 * GIB; s.mem_avail = 4574 * MIB; CHECK(vkmt_level(&s, &c, 0) == VKMT_GENTLE, "4.5 GiB available: gentle");
        s.psi_some10 = 15; CHECK(vkmt_level(&s, &c, 0) == VKMT_URGENT, "and stalling: urgent");
        s.psi_some10 = 0; s.mem_avail = 2500 * MIB; CHECK(vkmt_level(&s, &c, 0) == VKMT_URGENT, "2.5 GiB available: urgent");
        s.mem_avail = 8 * GIB; s.psi_some10 = 50; CHECK(vkmt_level(&s, &c, 0) == VKMT_NONE, "a stall alone with RAM free does not start it");
        s.mem_total = 0; CHECK(vkmt_level(&s, &c, 1) == VKMT_NONE, "MemTotal not known: idle");
        s.mem_total = tot; s.swap_free = 1 * GIB / 2; CHECK(!vkmt_swap_ok(&s, &c), "an eighth of swap free: no anonymous pageout");
        s.swap_free = 2 * GIB; CHECK(vkmt_swap_ok(&s, &c), "half free: ok");
        s.swap_total = 0; s.swap_free = 0; CHECK(!vkmt_swap_ok(&s, &c), "no swap");
        // The burst
        CHECK(vkmt_burst(3738 * MIB, 5599 * MIB, 0, 0, 192 * MIB, 128 * MIB), "the resident set up 1.8 GiB");
        CHECK(vkmt_burst(3 * GIB, 3 * GIB, 1 * GIB, 1 * GIB + 200 * MIB, 192 * MIB, 128 * MIB), "the alias region up 200 MiB");
        CHECK(!vkmt_burst(3 * GIB, 3 * GIB + 100 * MIB, 1 * GIB, 1 * GIB + 64 * MIB, 192 * MIB, 128 * MIB), "small growth: none");
        CHECK(!vkmt_burst(5 * GIB, 3 * GIB, 2 * GIB, 1 * GIB, 192 * MIB, 128 * MIB), "shrinking: none");
    }
    // plus61: the size rules only under 45 % of MemTotal available (Star Fox's cinematic: urgent with 9.4 GiB available)
    {
        uint64_t tot = 15255 * MIB; vkmt_cfg c = vkmt_cfg_default(tot);
        CHECK(c.size_avail_pct == 45, "default %d", c.size_avail_pct);
        vkmt_sys s = {.mem_total = tot, .mem_avail = 9400 * MIB, .swap_total = 8 * GIB, .swap_free = 7 * GIB, .rss = 3800 * MIB};
        CHECK(vkmt_level(&s, &c, 1) == VKMT_NONE, "3.8 GiB in a burst with 9.4 GiB available: idle");
        s.rss = 5000 * MIB; CHECK(vkmt_level(&s, &c, 0) == VKMT_NONE, "over the target with 9.4 GiB available: idle");
        s.mem_avail = 6000 * MIB; CHECK(vkmt_level(&s, &c, 0) == VKMT_URGENT, "over the target with 6 GiB (39 %%) available: urgent");
        s.rss = 3800 * MIB; CHECK(vkmt_level(&s, &c, 1) == VKMT_URGENT && vkmt_level(&s, &c, 0) == VKMT_GENTLE, "3.8 GiB with 6 GiB available: urgent in a burst, else gentle");
        s.mem_avail = 2500 * MIB; s.rss = 2 * GIB; CHECK(vkmt_level(&s, &c, 0) == VKMT_URGENT, "2.5 GiB available: urgent whatever the size");
    }
    // A chunk's learning (urgent: any chunk)
    {
        vkmt_chunk c; memset(&c, 0, sizeof c); uint32_t back;
        CHECK(vkmt_visit(&c, 512, 64, 0, 0, 0, &back) == VKMT_PAGE && !back, "a full chunk: paged");
        vkmt_paged(&c, 512, 0, 0);
        CHECK(c.out == 512 && c.base == 0 && c.heat == 0 && c.seen == 1, "out %u base %u seen %u", c.out, c.base, c.seen);
        CHECK(vkmt_visit(&c, 10, 64, 1, 0, 0, &back) == VKMT_SKIP && back == 10 && c.heat == 0, "stayed out (10 pages back): cold, under the minimum: skipped");
        CHECK(vkmt_visit(&c, 300, 64, 2, 0, 0, &back) == VKMT_PAGE && !back, "grown again later (not since a pageout): paged");
        vkmt_paged(&c, 300, 0, 2);
        CHECK(vkmt_visit(&c, 200, 64, 3, 0, 0, &back) == VKMT_SKIP && back == 200 && c.heat == 1 && c.until == 5, "came back: hot, left alone 2 passes (until %u heat %u)", c.until, c.heat);
        CHECK(vkmt_visit(&c, 200, 64, 4, 0, 0, &back) == VKMT_SKIP, "still cooling");
        CHECK(vkmt_visit(&c, 200, 64, 5, 0, 0, &back) == VKMT_PAGE, "tried again");
        vkmt_paged(&c, 200, 0, 5);
        CHECK(vkmt_visit(&c, 200, 64, 6, 0, 0, &back) == VKMT_SKIP && c.heat == 2 && c.until == 10, "back again: twice as long (until %u)", c.until);
        for (int i = 0; i < 20; i++) { c.until = 0; vkmt_paged(&c, 200, 0, 0); vkmt_visit(&c, 200, 64, 100, 0, 0, &back); }
        CHECK(c.heat == VKMT_HEAT_MAX && c.until == 100 + (1u << VKMT_HEAT_MAX), "heat capped at %d (until %u)", VKMT_HEAT_MAX, c.until);
        vkmt_chunk p; memset(&p, 0, sizeof p);
        vkmt_paged(&p, 400, 400, 7);
        CHECK(p.out == 0 && p.heat == 1 && p.until == 9, "nothing moved (pinned): left alone as if it came back");
        CHECK(vkmt_visit(&p, 400, 64, 8, 0, 0, &back) == VKMT_SKIP && vkmt_visit(&p, 400, 64, 9, 0, 0, &back) == VKMT_PAGE, "until it cooled");
    }
    // Gentle takes the same chunks as urgent (plus27): a chunk just filled by a load is paged at its first visit
    {
        vkmt_chunk c; memset(&c, 0, sizeof c); uint32_t back;
        CHECK(vkmt_visit(&c, 512, 64, 0, 0, 0, &back) == VKMT_PAGE && c.seen == 513, "never seen: paged");
        vkmt_paged(&c, 512, 0, 0);
        CHECK(vkmt_visit(&c, 0, 64, 1, 0, 0, &back) == VKMT_SKIP && !back && c.heat == 0, "stayed out: nothing left to page");
        CHECK(vkmt_visit(&c, 300, 64, 2, 0, 0, &back) == VKMT_PAGE, "filled again later: paged again");
    }
    // plus60: a chunk is taken only once it stopped growing for `quiet` tenths of a second (what a load fills now it reads next)
    {
        vkmt_chunk c; memset(&c, 0, sizeof c); uint32_t back;
        CHECK(vkmt_visit(&c, 512, 64, 0, 100, 80, &back) == VKMT_SKIP && c.calm == 100, "first seen at 10.0 s: calm from then, not taken");
        CHECK(vkmt_visit(&c, 512, 64, 1, 150, 80, &back) == VKMT_SKIP, "5 s later, not grown: still too fresh");
        CHECK(vkmt_visit(&c, 512, 64, 2, 181, 80, &back) == VKMT_PAGE, "8.1 s quiet: taken");
        vkmt_chunk d; memset(&d, 0, sizeof d);
        vkmt_visit(&d, 100, 64, 0, 0, 80, &back);
        CHECK(vkmt_visit(&d, 300, 64, 1, 90, 80, &back) == VKMT_SKIP && d.calm == 90, "grew (a load writing there): calm starts again");
        CHECK(vkmt_visit(&d, 304, 64, 2, 171, 80, &back) == VKMT_PAGE, "4 pages more is noise: quiet since 9.0 s, taken at 17.1 s");
        vkmt_chunk e; memset(&e, 0, sizeof e);
        CHECK(vkmt_visit(&e, 512, 64, 0, 0, 0, &back) == VKMT_PAGE, "quiet 0: the plus27 rule, taken at once");
    }
    // The hints' inner pages
    {
        vkmt_range r;
        CHECK(vkmt_inner(0x1000, 0x5000, 4096, &r) && r.lo == 0x1000 && r.hi == 0x5000, "aligned");
        CHECK(vkmt_inner(0x1010, 0x5010, 4096, &r) && r.lo == 0x2000 && r.hi == 0x5000, "partial pages left out");
        CHECK(!vkmt_inner(0x1010, 0x1ff0, 4096, &r), "inside one page: nothing");
    }
    if (!fails) printf("t_android_memtrim: ok\n");
    return fails != 0;
}
