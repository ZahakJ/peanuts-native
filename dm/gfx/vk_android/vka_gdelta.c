// PEANUTS(plus): raw global memory loads at guest address + one delta (DM_VK_GDELTA; docs/reference/shaders.md "Raw global memory loads one block each on Turnip").
// Every raw load looks its address up in the pool table (a hint, else a 13-step search) to add its pool's delta; Turnip inlines each lookup and the shaders that make
// dozens of them (Ocarina of Time's sky, fog and foliage) spill around every one: with no lookup the probe's vertex shader ran 3x faster. Turnip refuses chosen GPU
// addresses, so instead one sparse buffer spans the whole guest block and every placed segment's memory is also bound into it at its guest offset: guest a is GPU
// B + (a - G) for any placed page, an unbound page reads 0 (strict non-resident reads, as an address in no pool reads through the table), and the load helpers become a
// range check and loads (vka_spvgmem.c vka_spv_gdelta). Stores and atomics keep the table: the probe (plus43, DM_VK_SPARSE_PROBE) read stale words when one invocation
// wrote through a segment's own address and read through the sparse one.
// The binds: whenever the segment table changed, the next submission's sparse bind batch (vka_sparse.c vks_queue_locked, which orders it after every submission before
// and every later one after it) unbinds what changed and binds what is new, all in one vkQueueBindSparse (about 9 us a bind there, 240 us a call). A segment's memory
// that is bound is freed only once the batch that unbinds it has run (vka_gdelta_free).
// G, D = B - G and the span are in the pool table's last entry (words 2-3, 4-5, and 7 in pages), which the host leaves out of the pool list.
// DM_VK_GDELTA=1 (restart; the profile's vk_tune may set it): Turnip (driver ID 18) with sparse residency buffers, placed maps unmapped with their range reserved, and a
// sparse address space over the guest block; otherwise off with one line. DM_VK_GDELTA_CHECK=<n>: every 2 s, n samples of placed memory read through the table's address
// and the delta's in one compute dispatch, and every mismatch counted ([vk] guest delta check lines)
#if defined(__ANDROID__)
#include "vka.h"
#include "game_profile.h"
#include "../nvn/dmsh_abi.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static const uint32_t vka_gdelta_check_spv[] = {
    0x07230203, 0x00010500, 0x00070000, 0x00000034, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x0000000b, 0x00020011, 0x000014e3, 0x0009000a, 0x5f565053, 0x5f52484b, 0x73796870, 0x6c616369,
    0x6f74735f, 0x65676172, 0x6675625f, 0x00726566, 0x0003000e, 0x000014e4, 0x00000001, 0x0007000f,
    0x00000005, 0x00000001, 0x6e69616d, 0x00000000, 0x00000002, 0x00000003, 0x00060010, 0x00000001,
    0x00000011, 0x00000040, 0x00000001, 0x00000001, 0x00040047, 0x00000002, 0x0000000b, 0x0000001c,
    0x00030047, 0x00000004, 0x00000002, 0x00050048, 0x00000004, 0x00000000, 0x00000023, 0x00000000,
    0x00050048, 0x00000004, 0x00000001, 0x00000023, 0x00000008, 0x00050048, 0x00000004, 0x00000002,
    0x00000023, 0x00000010, 0x00040047, 0x00000005, 0x00000006, 0x00000008, 0x00030047, 0x00000006,
    0x00000002, 0x00050048, 0x00000006, 0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x00000007,
    0x00000006, 0x00000004, 0x00030047, 0x00000008, 0x00000002, 0x00050048, 0x00000008, 0x00000000,
    0x00000023, 0x00000000, 0x00020013, 0x00000009, 0x00030021, 0x0000000a, 0x00000009, 0x00040015,
    0x0000000b, 0x00000020, 0x00000000, 0x00040015, 0x0000000c, 0x00000040, 0x00000000, 0x00020014,
    0x0000000d, 0x00040017, 0x0000000e, 0x0000000b, 0x00000003, 0x00040020, 0x0000000f, 0x00000001,
    0x0000000e, 0x0004003b, 0x0000000f, 0x00000002, 0x00000001, 0x0003001d, 0x00000007, 0x0000000b,
    0x0003001e, 0x00000008, 0x00000007, 0x00040020, 0x00000010, 0x000014e5, 0x00000008, 0x00040020,
    0x00000011, 0x000014e5, 0x0000000b, 0x0003001d, 0x00000005, 0x0000000c, 0x0003001e, 0x00000006,
    0x00000005, 0x00040020, 0x00000012, 0x000014e5, 0x00000006, 0x00040020, 0x00000013, 0x000014e5,
    0x0000000c, 0x0005001e, 0x00000004, 0x0000000c, 0x0000000c, 0x0000000b, 0x00040020, 0x00000014,
    0x00000009, 0x00000004, 0x0004003b, 0x00000014, 0x00000003, 0x00000009, 0x00040020, 0x00000015,
    0x00000009, 0x0000000c, 0x00040020, 0x00000016, 0x00000009, 0x0000000b, 0x0004002b, 0x0000000b,
    0x00000017, 0x00000000, 0x0004002b, 0x0000000b, 0x00000018, 0x00000001, 0x0004002b, 0x0000000b,
    0x00000019, 0x00000002, 0x00050036, 0x00000009, 0x00000001, 0x00000000, 0x0000000a, 0x000200f8,
    0x0000001a, 0x0004003d, 0x0000000e, 0x0000001b, 0x00000002, 0x00050051, 0x0000000b, 0x0000001c,
    0x0000001b, 0x00000000, 0x00050041, 0x00000016, 0x0000001d, 0x00000003, 0x00000019, 0x0004003d,
    0x0000000b, 0x0000001e, 0x0000001d, 0x000500b0, 0x0000000d, 0x0000001f, 0x0000001c, 0x0000001e,
    0x000300f7, 0x00000020, 0x00000000, 0x000400fa, 0x0000001f, 0x00000021, 0x00000020, 0x000200f8,
    0x00000021, 0x00050041, 0x00000015, 0x00000022, 0x00000003, 0x00000017, 0x0004003d, 0x0000000c,
    0x00000023, 0x00000022, 0x00040078, 0x00000012, 0x00000024, 0x00000023, 0x00050084, 0x0000000b,
    0x00000025, 0x0000001c, 0x00000019, 0x00050080, 0x0000000b, 0x00000026, 0x00000025, 0x00000018,
    0x00060041, 0x00000013, 0x00000027, 0x00000024, 0x00000017, 0x00000025, 0x0006003d, 0x0000000c,
    0x00000028, 0x00000027, 0x00000002, 0x00000008, 0x00060041, 0x00000013, 0x00000029, 0x00000024,
    0x00000017, 0x00000026, 0x0006003d, 0x0000000c, 0x0000002a, 0x00000029, 0x00000002, 0x00000008,
    0x00040078, 0x00000011, 0x0000002b, 0x00000028, 0x0006003d, 0x0000000b, 0x0000002c, 0x0000002b,
    0x00000002, 0x00000004, 0x00040078, 0x00000011, 0x0000002d, 0x0000002a, 0x0006003d, 0x0000000b,
    0x0000002e, 0x0000002d, 0x00000002, 0x00000004, 0x00050041, 0x00000015, 0x0000002f, 0x00000003,
    0x00000018, 0x0004003d, 0x0000000c, 0x00000030, 0x0000002f, 0x00040078, 0x00000010, 0x00000031,
    0x00000030, 0x00060041, 0x00000011, 0x00000032, 0x00000031, 0x00000017, 0x00000025, 0x0005003e,
    0x00000032, 0x0000002c, 0x00000002, 0x00000004, 0x00060041, 0x00000011, 0x00000033, 0x00000031,
    0x00000017, 0x00000026, 0x0005003e, 0x00000033, 0x0000002e, 0x00000002, 0x00000004, 0x000200f9,
    0x00000020, 0x000200f8, 0x00000020, 0x000100fd, 0x00010038,
};
void svc_guest_range(uint8_t **base, size_t *size);   // hle_svc.c
uint64_t vka_mem_gen(void);                            // vka_mem.c: bumped whenever a segment comes or goes
static struct { int on; VkBuffer buf; uint64_t B, size; } g;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static vka_gd_ent *g_app, *g_des; static int g_napp, g_ndes, g_cap;   // applied (by the last batch handed to the queue), desired (the batch being made); sorted by lo
static uint64_t g_app_gen = ~0ull, g_des_gen;
static VkSparseMemoryBind *g_b; static uint32_t g_nb, g_cb;
typedef struct { VkDeviceMemory m; uint64_t value; } pfree;   // value: the batch after which it may go (0: the next batch's)
static pfree *g_pf; static int g_npf, g_cpf;
static uint64_t g_nbatch, g_nbinds, g_nfreed;
int vka_gdelta_on(void) { return g.on; }
static uint64_t gd_span(uint64_t *base) {
    uint8_t *gb; size_t gs; svc_guest_range(&gb, &gs);
    *base = (uint64_t)(uintptr_t)gb;
    return gb ? gs : 0;
}
static void *gd_check_main(void *arg);
void vka_gdelta_init(void) {
    char b[16];
    if (!vka_env_str("DM_VK_GDELTA", b, sizeof b) || atoi(b) != 1) return;
    VkPhysicalDeviceFeatures pf; vk.vkGetPhysicalDeviceFeatures(V.pd, &pf);
    uint64_t base = 0, span = gd_span(&base); if (!span) span = DM_GAME_MEM_RESERVE;
    const char *why = V.driver_id != VK_DRIVER_ID_MESA_TURNIP ? "not Turnip" : !pf.sparseBinding || !pf.sparseResidencyBuffer ? "no sparse residency buffers" : !V.bda ? "no buffer device address" :
                      !V.unmap_reserve ? "placed maps are not unmapped with their range reserved" : !V.placed ? "no placed memory" :
                      V.props.limits.sparseAddressSpaceSize < span ? "the sparse address space is smaller than the guest block" : NULL;
    if (why) { VLOG("guest delta (DM_VK_GDELTA=1): off, %s: raw global memory looks its pools up in the table", why); return; }
    PFN_vkGetBufferDeviceAddress gba = (PFN_vkGetBufferDeviceAddress)vk.vkGetDeviceProcAddr(V.dev, "vkGetBufferDeviceAddress");
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT, .size = span,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    VkResult r = gba ? vk.vkCreateBuffer(V.dev, &ci, NULL, &g.buf) : VK_ERROR_FEATURE_NOT_PRESENT;
    if (r) { VLOG("guest delta: off, a sparse buffer of %.2f GiB: %d", span / 1073741824.0, r); g.buf = VK_NULL_HANDLE; return; }
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, g.buf, &mr);
    uint64_t pa = V.placed_align > 4096 ? V.placed_align : 4096;
    if (mr.alignment > pa || !((mr.memoryTypeBits >> V.guest_type) & 1)) {
        VLOG("guest delta: off, the sparse buffer binds by %llu KiB (placed memory by %llu KiB) or not the guest memory type (types %#x)", (unsigned long long)(mr.alignment >> 10),
             (unsigned long long)(pa >> 10), mr.memoryTypeBits);
        vk.vkDestroyBuffer(V.dev, g.buf, NULL); g.buf = VK_NULL_HANDLE; return;
    }
    VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = g.buf};
    g.B = gba(V.dev, &ai); g.size = span; g.on = 1;
    VLOG("guest delta (DM_VK_GDELTA=1): on: a sparse buffer of %.2f GiB over the guest block at device address %#llx (binds by %llu KiB); raw global memory loads at guest + delta, stores through the table",
         span / 1073741824.0, (unsigned long long)g.B, (unsigned long long)(mr.alignment >> 10));
    if (vka_env_str("DM_VK_GDELTA_CHECK", b, sizeof b) && atoi(b) > 0) { pthread_t th; if (!pthread_create(&th, NULL, gd_check_main, (void *)(uintptr_t)atoi(b))) pthread_detach(th); }
}
// The pool table's last entry (vka_draw.c gmem_map): its start stays ~0, words 2-3 G, 4-5 D, 7 the span in pages (0: everything reads as in no pool)
void vka_gdelta_table(uint8_t *table) {
    uint8_t *e = table + (size_t)(DMSH_GMEM_MAP_ENTRIES - 1) * DMSH_GMEM_MAP_ENTRY;
    uint64_t G = 0, span = g.on ? gd_span(&G) : 0; if (span > g.size) { VRED_ONCE("guest delta: the guest block (%.2f GiB) is larger than the sparse buffer (%.2f GiB): addresses past it read 0", span / 1073741824.0, g.size / 1073741824.0); span = g.size; }
    uint64_t D = g.B - G; uint32_t pages = (uint32_t)(span >> 12);
    memcpy(e + 8, &G, 8); memcpy(e + 16, &D, 8); memcpy(e + 28, &pages, 4);
}
static int cmp_lo(const void *a, const void *b) { uint64_t x = ((const vka_gd_ent *)a)->lo, y = ((const vka_gd_ent *)b)->lo; return x < y ? -1 : x > y; }
static int same(const vka_gd_ent *a, const vka_gd_ent *b) { return a->lo == b->lo && a->hi == b->hi && a->mem == b->mem && a->moff == b->moff; }
static int bpush(VkSparseMemoryBind x) {
    if (g_nb == g_cb) { uint32_t c = g_cb ? 2 * g_cb : 1024; void *p = realloc(g_b, (size_t)c * sizeof *g_b); if (!p) return 0; g_b = p; g_cb = c; }
    g_b[g_nb++] = x; return 1;
}
// Under V.qmu (vks_queue_locked): the binds the next batch needs. 1 = there are some and g_mu is held until vka_gdelta_commit or vka_gdelta_abort
int vka_gdelta_prepare(VkBuffer *buf, VkSparseMemoryBind **b, uint32_t *n) {
    *n = 0; if (!g.on) return 0;
    if (vka_mem_gen() == g_app_gen) return 0;   // (read without the lock: a change after it is seen by the next submission)
    uint64_t G = 0, span = gd_span(&G); if (!span) return 0;
    if (span > g.size) span = g.size;
    for (;;) {   // the table as it is, with g_mu held: a segment detached after this has its memory freed by vka_gdelta_free, which waits for g_mu and finds it bound
        int cap = g_cap ? g_cap : 4096, k;
        for (;;) {
            if (!g_des || g_cap < cap) { vka_gd_ent *p = realloc(g_des, (size_t)cap * sizeof *p); if (!p) return 0; g_des = p; vka_gd_ent *q = realloc(g_app, (size_t)cap * sizeof *q); if (!q) return 0; g_app = q; g_cap = cap; }
            k = vka_mem_bindset(g_des, g_cap, &g_des_gen);
            if (k >= 0) break;
            cap *= 2;
        }
        pthread_mutex_lock(&g_mu);
        if (g_des_gen == vka_mem_gen()) { g_ndes = k; break; }
        pthread_mutex_unlock(&g_mu);
    }
    int keep = 0; for (int i = 0; i < g_ndes; i++) if (g_des[i].lo >= G && g_des[i].hi <= G + span) g_des[keep++] = g_des[i];
    g_ndes = keep; qsort(g_des, (size_t)g_ndes, sizeof *g_des, cmp_lo);
    g_nb = 0; int ok = 1;
    for (int i = 0, j = 0; i < g_napp && ok; i++) {   // what goes: applied, not desired the same
        while (j < g_ndes && g_des[j].lo < g_app[i].lo) j++;
        if (!(j < g_ndes && same(&g_des[j], &g_app[i]))) ok = bpush((VkSparseMemoryBind){g_app[i].lo - G, g_app[i].hi - g_app[i].lo, VK_NULL_HANDLE, 0, 0});
    }
    for (int j = 0, i = 0; j < g_ndes && ok; j++) {   // what comes
        while (i < g_napp && g_app[i].lo < g_des[j].lo) i++;
        if (!(i < g_napp && same(&g_app[i], &g_des[j]))) ok = bpush((VkSparseMemoryBind){g_des[j].lo - G, g_des[j].hi - g_des[j].lo, g_des[j].mem, g_des[j].moff, 0});
    }
    if (!ok) { pthread_mutex_unlock(&g_mu); VRED_ONCE("guest delta: no memory for the binds: kept for the next submission"); return 0; }
    if (!g_nb) { memcpy(g_app, g_des, (size_t)g_ndes * sizeof *g_app); g_napp = g_ndes; g_app_gen = g_des_gen; pthread_mutex_unlock(&g_mu); return 0; }
    *buf = g.buf; *b = g_b; *n = g_nb;
    return 1;
}
void vka_gdelta_commit(uint64_t value) {   // the batch with these binds was handed to the queue and signals value when done
    memcpy(g_app, g_des, (size_t)g_ndes * sizeof *g_app); g_napp = g_ndes; g_app_gen = g_des_gen;
    for (int i = 0; i < g_npf; i++) if (!g_pf[i].value) g_pf[i].value = value;
    g_nbatch++; g_nbinds += g_nb;
    static uint64_t nl; if (++nl <= 8 || !(nl & (nl - 1))) VLOG("guest delta: bind batch %llu: %u binds and unbinds, %d ranges bound now (%llu batches, %llu binds, %llu memories freed after their unbind)",
                                                             (unsigned long long)value, g_nb, g_napp, (unsigned long long)g_nbatch, (unsigned long long)g_nbinds, (unsigned long long)g_nfreed);
    pthread_mutex_unlock(&g_mu);
}
void vka_gdelta_abort(void) { pthread_mutex_unlock(&g_mu); }
void vka_gdelta_reap(uint64_t done) {   // memory whose unbind has run
    if (!g.on) return;
    pthread_mutex_lock(&g_mu);
    int j = 0; for (int i = 0; i < g_npf; i++) { if (g_pf[i].value && g_pf[i].value <= done) { vk.vkFreeMemory(V.dev, g_pf[i].m, NULL); g_nfreed++; } else g_pf[j++] = g_pf[i]; }
    g_npf = j;
    pthread_mutex_unlock(&g_mu);
}
void vka_gdelta_free(VkDeviceMemory m) {
    if (!g.on) { vk.vkFreeMemory(V.dev, m, NULL); return; }
    pthread_mutex_lock(&g_mu);
    int bound = 0; for (int i = 0; i < g_napp && !bound; i++) bound = g_app[i].mem == m;
    if (bound) {
        if (g_npf == g_cpf) { int c = g_cpf ? 2 * g_cpf : 64; void *p = realloc(g_pf, (size_t)c * sizeof *g_pf); if (p) { g_pf = p; g_cpf = c; } }
        if (g_npf < g_cpf) g_pf[g_npf++] = (pfree){m, 0};
        else VRED_ONCE("guest delta: no room to keep a bound memory until its unbind: it is leaked, not freed");
    } else vk.vkFreeMemory(V.dev, m, NULL);
    pthread_mutex_unlock(&g_mu);
}
// DM_VK_GDELTA_CHECK=<n>: every 2 s, n random words of bound placed memory read through the table's address (the segment's own buffer) and the delta's, in one dispatch
static void *gd_check_main(void *arg) {
    pthread_setname_np(pthread_self(), "vk-gdcheck");
    uint32_t n = (uint32_t)(uintptr_t)arg; if (n > 4096) n = 4096;
    PFN_vkGetBufferDeviceAddress gba = (PFN_vkGetBufferDeviceAddress)vk.vkGetDeviceProcAddr(V.dev, "vkGetBufferDeviceAddress");
    VkBufferUsageFlags use = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)n * 24, .usage = use};
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; uint8_t *p = NULL;
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryRequirements mr;
    if (vk.vkCreateBuffer(V.dev, &bci, NULL, &buf)) return NULL;
    vk.vkGetBufferMemoryRequirements(V.dev, buf, &mr);
    VkMemoryAllocateInfo mi = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &af, .allocationSize = mr.size, .memoryTypeIndex = V.guest_type};
    if (vk.vkAllocateMemory(V.dev, &mi, NULL, &mem) || vk.vkBindBufferMemory(V.dev, buf, mem, 0) || vk.vkMapMemory(V.dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p)) { VRED("guest delta check: no buffer"); return NULL; }
    VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf}; uint64_t ba = gba(V.dev, &ai);
    VkShaderModule sm; VkPipelineLayout pl; VkPipeline pp; VkCommandPool cp; VkCommandBuffer cb; VkFence f;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_gdelta_check_spv, .pCode = vka_gdelta_check_spv};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 24};
    VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.vkCreateShaderModule(V.dev, &smi, NULL, &sm) || vk.vkCreatePipelineLayout(V.dev, &lci, NULL, &pl)) { VRED("guest delta check: no shader"); return NULL; }
    VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"}, .layout = pl};
    if (vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pp) || vk.vkCreateCommandPool(V.dev, &pci, NULL, &cp) || vk.vkCreateFence(V.dev, &fci, NULL, &f)) { VRED("guest delta check: no pipeline"); return NULL; }
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .commandBufferCount = 1};
    if (vk.vkAllocateCommandBuffers(V.dev, &cai, &cb)) return NULL;
    uint64_t *list = (uint64_t *)p, rnd = 0x9E3779B97F4A7C15ull, checks = 0, words = 0, bad = 0; uint32_t *res = (uint32_t *)(p + (size_t)n * 16);
    uint64_t *addr = calloc(n, sizeof *addr);
    for (;;) {
        sleep(2);
        if (vka_hung()) return NULL;
        // the waits a submission needs (the sparse binds before it), under V.qmu; then the samples from what is bound, held bound until the dispatch is done
        VkSemaphore ws[2]; uint64_t wv[2]; VkPipelineStageFlags wst[2]; uint32_t nw = 0;
        pthread_mutex_lock(&V.qmu);
        vks_queue_locked(&nw, ws, wv, wst);
        pthread_mutex_lock(&g_mu);
        uint64_t G = 0; gd_span(&G); uint32_t k = 0;
        for (uint32_t i = 0; i < n && g_napp; i++) {
            rnd ^= rnd << 13; rnd ^= rnd >> 7; rnd ^= rnd << 17;
            const vka_gd_ent *e = &g_app[rnd % (uint64_t)g_napp]; uint64_t sz = e->hi - e->lo; if (sz < 4) continue;
            uint64_t o = ((rnd >> 20) % (sz / 4)) * 4;
            list[2 * k] = e->bda + o; list[2 * k + 1] = g.B + (e->lo + o - G); addr[k] = e->lo + o; k++;
        }
        VkResult r = VK_SUCCESS;
        if (k) {
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk.vkResetFences(V.dev, 1, &f); vk.vkResetCommandBuffer(cb, 0); vk.vkBeginCommandBuffer(cb, &bi);
            vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pp);
            struct { uint64_t list, dst; uint32_t n, pad; } pc = {ba, ba + (uint64_t)n * 16, k, 0};
            vk.vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 24, &pc);
            vk.vkCmdDispatch(cb, (k + 63) / 64, 1, 1);
            VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
            vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            vk.vkEndCommandBuffer(cb);
            VkTimelineSemaphoreSubmitInfo ti = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = nw, .pWaitSemaphoreValues = wv};
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &ti, .waitSemaphoreCount = nw, .pWaitSemaphores = ws, .pWaitDstStageMask = wst, .commandBufferCount = 1, .pCommandBuffers = &cb};
            r = vk.vkQueueSubmit(V.q, 1, &si, f);
        }
        pthread_mutex_unlock(&V.qmu);
        if (k && !r) r = vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 2000000000ull);
        pthread_mutex_unlock(&g_mu);
        if (!k) continue;
        if (r) { VRED("guest delta check: submission %d: stopped", r); return NULL; }
        uint32_t nb = 0; checks++; words += k;
        for (uint32_t i = 0; i < k; i++) if (res[2 * i] != res[2 * i + 1]) {
            if (nb < 3) VRED("guest delta check: guest %#llx reads %#x through the table, %#x through the delta", (unsigned long long)addr[i], res[2 * i], res[2 * i + 1]);
            nb++;
        }
        bad += nb;
        if (nb || checks <= 3 || !(checks % 30)) VLOG("guest delta check %llu: %u words of placed memory, %u differ (%llu of %llu in all)", (unsigned long long)checks, k, nb, (unsigned long long)bad, (unsigned long long)words);
    }
    return NULL;
}
#endif
