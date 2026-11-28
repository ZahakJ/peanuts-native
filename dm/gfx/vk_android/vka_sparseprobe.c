// PEANUTS(plus): DM_VK_SPARSE_PROBE=1 (restart, diagnostic, Turnip only): whether one sparse buffer over the guest block can give raw global memory a constant
// guest -> GPU delta (the proposal in docs/reference/shaders.md "Raw global memory loads one block each on Turnip": every placed segment bound into it at its guest
// offset, so a raw load is B + (guest - block) with one range check and no pool table). Nothing else uses it; it runs once after the device is made, before the game
// loads, and frees everything. Lines "[vk] sparse probe N: ...":
//   1 the sparse buffer over the guest block's span: its size, alignment (the sparse block), memory types, device address B
//   2 64 MiB of guest memory bound to a plain buffer and into the sparse buffer at the heap's offset: the bind's time
//   3 a copy from the sparse buffer's bound range (the CPU's pattern?) and from an unbound range (zeros?)
//   4 a compute shader reading through B + offset (a raw pointer, as the shaders would) bound and unbound; then written through one address and read through the other
//     in the same invocation, both ways (the same page at two GPU addresses: stale reads?)
//   5 1,000 binds and unbinds of one sparse block each, one call each and in one call: the cost a placement would add
//   6 the largest single allocation of the guest type among 512, 1024, 2048, 4095 MiB (freed at once; KGSL commits it)
#if defined(__ANDROID__)
#include "vka.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static const uint32_t vka_sparse_probe_spv[] = {
    0x07230203, 0x00010500, 0x00070000, 0x00000035, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x0000000b, 0x00020011, 0x000014e3, 0x0009000a, 0x5f565053, 0x5f52484b, 0x73796870, 0x6c616369,
    0x6f74735f, 0x65676172, 0x6675625f, 0x00726566, 0x0003000e, 0x000014e4, 0x00000001, 0x0007000f,
    0x00000005, 0x00000001, 0x6e69616d, 0x00000000, 0x00000002, 0x00000003, 0x00060010, 0x00000001,
    0x00000011, 0x00000040, 0x00000001, 0x00000001, 0x00040047, 0x00000002, 0x0000000b, 0x0000001c,
    0x00030047, 0x00000004, 0x00000002, 0x00050048, 0x00000004, 0x00000000, 0x00000023, 0x00000000,
    0x00050048, 0x00000004, 0x00000001, 0x00000023, 0x00000008, 0x00050048, 0x00000004, 0x00000002,
    0x00000023, 0x00000010, 0x00050048, 0x00000004, 0x00000003, 0x00000023, 0x00000018, 0x00050048,
    0x00000004, 0x00000004, 0x00000023, 0x0000001c, 0x00040047, 0x00000005, 0x00000006, 0x00000004,
    0x00030047, 0x00000006, 0x00000002, 0x00050048, 0x00000006, 0x00000000, 0x00000023, 0x00000000,
    0x00020013, 0x00000007, 0x00030021, 0x00000008, 0x00000007, 0x00040015, 0x00000009, 0x00000020,
    0x00000000, 0x00040015, 0x0000000a, 0x00000040, 0x00000000, 0x00020014, 0x0000000b, 0x00040017,
    0x0000000c, 0x00000009, 0x00000003, 0x00040020, 0x0000000d, 0x00000001, 0x0000000c, 0x0004003b,
    0x0000000d, 0x00000002, 0x00000001, 0x0003001d, 0x00000005, 0x00000009, 0x0003001e, 0x00000006,
    0x00000005, 0x00040020, 0x0000000e, 0x000014e5, 0x00000006, 0x00040020, 0x0000000f, 0x000014e5,
    0x00000009, 0x0007001e, 0x00000004, 0x0000000a, 0x0000000a, 0x0000000a, 0x00000009, 0x00000009,
    0x00040020, 0x00000010, 0x00000009, 0x00000004, 0x0004003b, 0x00000010, 0x00000003, 0x00000009,
    0x00040020, 0x00000011, 0x00000009, 0x0000000a, 0x00040020, 0x00000012, 0x00000009, 0x00000009,
    0x0004002b, 0x00000009, 0x00000013, 0x00000000, 0x0004002b, 0x00000009, 0x00000014, 0x00000001,
    0x0004002b, 0x00000009, 0x00000015, 0x00000002, 0x0004002b, 0x00000009, 0x00000016, 0x00000003,
    0x0004002b, 0x00000009, 0x00000017, 0x00000004, 0x0005002b, 0x0000000a, 0x00000018, 0x00000000,
    0x00000000, 0x0004002b, 0x00000009, 0x00000019, 0x00000048, 0x00050036, 0x00000007, 0x00000001,
    0x00000000, 0x00000008, 0x000200f8, 0x0000001a, 0x0004003d, 0x0000000c, 0x0000001b, 0x00000002,
    0x00050051, 0x00000009, 0x0000001c, 0x0000001b, 0x00000000, 0x00050041, 0x00000012, 0x0000001d,
    0x00000003, 0x00000016, 0x0004003d, 0x00000009, 0x0000001e, 0x0000001d, 0x000500b0, 0x0000000b,
    0x0000001f, 0x0000001c, 0x0000001e, 0x000300f7, 0x00000020, 0x00000000, 0x000400fa, 0x0000001f,
    0x00000021, 0x00000020, 0x000200f8, 0x00000021, 0x00050041, 0x00000012, 0x00000022, 0x00000003,
    0x00000017, 0x0004003d, 0x00000009, 0x00000023, 0x00000022, 0x00050041, 0x00000011, 0x00000024,
    0x00000003, 0x00000014, 0x0004003d, 0x0000000a, 0x00000025, 0x00000024, 0x000500ab, 0x0000000b,
    0x00000026, 0x00000025, 0x00000018, 0x000300f7, 0x00000027, 0x00000000, 0x000400fa, 0x00000026,
    0x00000028, 0x00000027, 0x000200f8, 0x00000028, 0x00040078, 0x0000000e, 0x00000029, 0x00000025,
    0x00060041, 0x0000000f, 0x0000002a, 0x00000029, 0x00000013, 0x0000001c, 0x000500c6, 0x00000009,
    0x0000002b, 0x00000023, 0x0000001c, 0x0005003e, 0x0000002a, 0x0000002b, 0x00000003, 0x00000004,
    0x000300e1, 0x00000014, 0x00000019, 0x000200f9, 0x00000027, 0x000200f8, 0x00000027, 0x00050041,
    0x00000011, 0x0000002c, 0x00000003, 0x00000013, 0x0004003d, 0x0000000a, 0x0000002d, 0x0000002c,
    0x00040078, 0x0000000e, 0x0000002e, 0x0000002d, 0x00060041, 0x0000000f, 0x0000002f, 0x0000002e,
    0x00000013, 0x0000001c, 0x0006003d, 0x00000009, 0x00000030, 0x0000002f, 0x00000003, 0x00000004,
    0x00050041, 0x00000011, 0x00000031, 0x00000003, 0x00000015, 0x0004003d, 0x0000000a, 0x00000032,
    0x00000031, 0x00040078, 0x0000000e, 0x00000033, 0x00000032, 0x00060041, 0x0000000f, 0x00000034,
    0x00000033, 0x00000013, 0x0000001c, 0x0005003e, 0x00000034, 0x00000030, 0x00000002, 0x00000004,
    0x000200f9, 0x00000020, 0x000200f8, 0x00000020, 0x000100fd, 0x00010038,
};
void svc_guest_range(uint8_t **base, size_t *size);   // hle_svc.c
void dm_guest_heap_range(uint64_t *base, size_t *open_len);   // hle_svc.c
static uint64_t sp_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
#define SPL(...) VLOG("sparse probe " __VA_ARGS__)
typedef struct { VkCommandPool pool; VkCommandBuffer cb; VkFence f; } sp_cmd;
static int sp_begin(sp_cmd *c) {
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkResetFences(V.dev, 1, &c->f); vk.vkResetCommandBuffer(c->cb, 0);
    return vk.vkBeginCommandBuffer(c->cb, &bi) == VK_SUCCESS;
}
static VkResult sp_run(sp_cmd *c) {
    vk.vkEndCommandBuffer(c->cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c->cb};
    pthread_mutex_lock(&V.qmu); VkResult r = vk.vkQueueSubmit(V.q, 1, &si, c->f); pthread_mutex_unlock(&V.qmu);
    if (r) return r;
    return vk.vkWaitForFences(V.dev, 1, &c->f, VK_TRUE, 5000000000ull);
}
static VkResult sp_bind(VkBuffer s, const VkSparseMemoryBind *b, uint32_t n, VkFence f) {   // one vkQueueBindSparse, waited for
    VkSparseBufferMemoryBindInfo bb = {s, n, b};
    VkBindSparseInfo bi = {VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 1, .pBufferBinds = &bb};
    vk.vkResetFences(V.dev, 1, &f);
    pthread_mutex_lock(&V.qmu); VkResult r = vk.vkQueueBindSparse(V.q, 1, &bi, f); pthread_mutex_unlock(&V.qmu);
    if (r) return r;
    return vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 5000000000ull);
}
static int sp_check(const uint32_t *w, size_t n, uint32_t key, int zero, size_t *bad_at, uint32_t *bad_v) {   // 1 = every word key ^ i (or 0)
    for (size_t i = 0; i < n; i++) { uint32_t want = zero ? 0 : key ^ (uint32_t)i; if (w[i] != want) { *bad_at = i; *bad_v = w[i]; return 0; } }
    return 1;
}
static const char *sp_ok(int ok) { return ok ? "ok" : "WRONG"; }
int vka_sparse_probe_on(void) { char b[8]; return vka_env_str("DM_VK_SPARSE_PROBE", b, sizeof b) && atoi(b) == 1; }
void vka_sparse_probe(void) {
    if (!vka_sparse_probe_on()) return;
    if (V.driver_id != VK_DRIVER_ID_MESA_TURNIP) { SPL("0: not Turnip (driver ID %d): not run", V.driver_id); return; }
    VkPhysicalDeviceFeatures pf; vk.vkGetPhysicalDeviceFeatures(V.pd, &pf);
    if (!pf.sparseBinding || !pf.sparseResidencyBuffer || !V.bda || !pf.shaderInt64) { SPL("0: sparse binding %d, residency buffer %d, buffer device address %d, shaderInt64 %d: not run", pf.sparseBinding, pf.sparseResidencyBuffer, V.bda, pf.shaderInt64); return; }
    PFN_vkGetBufferDeviceAddress gba = (PFN_vkGetBufferDeviceAddress)vk.vkGetDeviceProcAddr(V.dev, "vkGetBufferDeviceAddress");
    if (!gba) { SPL("0: no vkGetBufferDeviceAddress"); return; }
    uint8_t *gb; size_t gs; svc_guest_range(&gb, &gs);
    uint64_t span = gs ? gs : 0x468000000ull, heap_off = 0;
    { uint64_t h = 0; size_t hl = 0; dm_guest_heap_range(&h, &hl); if (gb && h > (uint64_t)(uintptr_t)gb) heap_off = h - (uint64_t)(uintptr_t)gb; else heap_off = span / 2; }
    VkBuffer S = VK_NULL_HANDLE, O = VK_NULL_HANDLE, R = VK_NULL_HANDLE; VkDeviceMemory M = VK_NULL_HANDLE, RM = VK_NULL_HANDLE;
    VkShaderModule sm = VK_NULL_HANDLE; VkPipelineLayout pl = VK_NULL_HANDLE; VkPipeline pp = VK_NULL_HANDLE; sp_cmd c = {0}; VkFence bf = VK_NULL_HANDLE;
    const VkBufferUsageFlags use = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    const uint64_t MB = 1ull << 20, msz = 64 * MB;
    int bound = 0; VkResult r;
    // 1
    VkBufferCreateInfo sci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT, .size = span, .usage = use};
    uint64_t t0 = sp_ns();
    if ((r = vk.vkCreateBuffer(V.dev, &sci, NULL, &S))) { SPL("1: a sparse buffer of %.2f GiB: vkCreateBuffer %d", span / 1073741824.0, r); goto out; }
    VkMemoryRequirements sr; vk.vkGetBufferMemoryRequirements(V.dev, S, &sr);
    VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = S}; uint64_t B = gba(V.dev, &ai);
    uint64_t al = sr.alignment ? sr.alignment : 65536; heap_off &= ~(al - 1);
    SPL("1: sparse buffer over the guest block's span %.2f GiB (%#llx): created in %.2f ms, requirements size %#llx alignment %#llx (the sparse block: %llu KiB) memory types %#x (guest type %u %s), device address B %#llx",
        span / 1073741824.0, (unsigned long long)span, (sp_ns() - t0) / 1e6, (unsigned long long)sr.size, (unsigned long long)sr.alignment, (unsigned long long)(sr.alignment >> 10), sr.memoryTypeBits,
        V.guest_type, (sr.memoryTypeBits >> V.guest_type) & 1 ? "allowed" : "NOT allowed", (unsigned long long)B);
    if (!((sr.memoryTypeBits >> V.guest_type) & 1)) goto out;
    // 2
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo mi = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &af, .allocationSize = msz, .memoryTypeIndex = V.guest_type};
    if ((r = vk.vkAllocateMemory(V.dev, &mi, NULL, &M))) { SPL("2: 64 MiB of the guest type: vkAllocateMemory %d", r); goto out; }
    VkBufferCreateInfo oci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = msz, .usage = use};
    if ((r = vk.vkCreateBuffer(V.dev, &oci, NULL, &O)) || (r = vk.vkBindBufferMemory(V.dev, O, M, 0))) { SPL("2: the plain buffer: %d", r); goto out; }
    ai.buffer = O; uint64_t Ob = gba(V.dev, &ai);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.vkCreateFence(V.dev, &fci, NULL, &bf) || vk.vkCreateFence(V.dev, &fci, NULL, &c.f)) { SPL("2: no fence"); goto out; }
    VkSparseMemoryBind b1 = {heap_off, msz, M, 0, 0};
    t0 = sp_ns(); r = sp_bind(S, &b1, 1, bf);
    SPL("2: 64 MiB bound to a plain buffer (device address %#llx) and into the sparse buffer at offset %#llx (B + offset %#llx): vkQueueBindSparse %d, %.3f ms with its fence; delta for this memory: sparse - plain = %#llx",
        (unsigned long long)Ob, (unsigned long long)heap_off, (unsigned long long)(B + heap_off), r, (sp_ns() - t0) / 1e6, (unsigned long long)(B + heap_off - Ob));
    if (r) goto out;
    bound = 1;
    // 3: the pattern from the CPU; a readback buffer of 7 MiB: [0] copy bound, [1] copy unbound, [2] compute bound, [3] compute unbound, [4] write plain / read sparse,
    // [5] write sparse / read plain, [6] (spare)
    uint32_t *mp = NULL;
    if ((r = vk.vkMapMemory(V.dev, M, 0, msz, 0, (void **)&mp))) { SPL("3: vkMapMemory %d", r); goto out; }
    for (size_t i = 0; i < MB / 4; i++) mp[i] = 0xA5000000u ^ (uint32_t)i;
    for (size_t i = MB / 4; i < 4 * MB / 4; i++) mp[i] = 0;
    VkBufferCreateInfo rci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 7 * MB, .usage = use};
    VkMemoryAllocateInfo rmi = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &af, .allocationSize = 7 * MB, .memoryTypeIndex = V.guest_type};
    if ((r = vk.vkCreateBuffer(V.dev, &rci, NULL, &R)) || (r = vk.vkAllocateMemory(V.dev, &rmi, NULL, &RM)) || (r = vk.vkBindBufferMemory(V.dev, R, RM, 0))) { SPL("3: the readback buffer: %d", r); goto out; }
    ai.buffer = R; uint64_t Rb = gba(V.dev, &ai);
    uint32_t *rp = NULL; if ((r = vk.vkMapMemory(V.dev, RM, 0, 7 * MB, 0, (void **)&rp))) { SPL("3: vkMapMemory %d", r); goto out; }
    memset(rp, 0xEE, 7 * MB);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandBufferCount = 1};
    if (vk.vkCreateCommandPool(V.dev, &pci, NULL, &c.pool)) { SPL("3: no command pool"); goto out; }
    cai.commandPool = c.pool; if (vk.vkAllocateCommandBuffers(V.dev, &cai, &c.cb)) { SPL("3: no command buffer"); goto out; }
    uint64_t unb = heap_off + 2 * msz;   // an unbound range of the sparse buffer
    if (unb + MB > span) unb = heap_off >= 2 * msz ? heap_off - 2 * msz : 0;
    if (!sp_begin(&c)) goto out;
    VkBufferCopy cp[2] = {{heap_off, 0, MB}, {unb, MB, MB}};
    vk.vkCmdCopyBuffer(c.cb, S, R, 1, &cp[0]); vk.vkCmdCopyBuffer(c.cb, S, R, 1, &cp[1]);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT};
    vk.vkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    r = sp_run(&c);
    { size_t ba = 0; uint32_t bv = 0; int k1 = !r && sp_check(rp, MB / 4, 0xA5000000u, 0, &ba, &bv); size_t ba2 = 0; uint32_t bv2 = 0; int k2 = !r && sp_check(rp + MB / 4, MB / 4, 0, 1, &ba2, &bv2);
      SPL("3: copy from the sparse buffer: bound range %s%s, unbound range (offset %#llx) %s%s (submission %d)", sp_ok(k1), k1 ? "" : " (first wrong word below)", (unsigned long long)unb, k2 ? "zeros" : "WRONG: not zeros", k2 ? "" : " (non-resident reads are not 0)", r);
      if (!k1 && !r) SPL("3: bound: word %zu is %#x, want %#x", ba, bv, 0xA5000000u ^ (uint32_t)ba);
      if (!k2 && !r) SPL("3: unbound: word %zu is %#x", ba2, bv2); }
    // 4: the compute shader: push constants {src, wr, dst, n, key}
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_sparse_probe_spv, .pCode = vka_sparse_probe_spv};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if ((r = vk.vkCreateShaderModule(V.dev, &smi, NULL, &sm)) || (r = vk.vkCreatePipelineLayout(V.dev, &lci, NULL, &pl))) { SPL("4: shader module or layout %d", r); goto out; }
    VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"}, .layout = pl};
    if ((r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pp))) { SPL("4: compute pipeline %d", r); goto out; }
    struct { uint64_t src, wr, dst; uint32_t n, key; } pc[4] = {
        {B + heap_off, 0, Rb + 2 * MB, (uint32_t)(MB / 4), 0},                          // read through B + offset (bound): the pattern
        {B + unb, 0, Rb + 3 * MB, (uint32_t)(MB / 4), 0},                               // unbound: zeros
        {B + heap_off + 2 * MB, Ob + 2 * MB, Rb + 4 * MB, (uint32_t)(MB / 4), 0x3C000000u},   // write through the plain address, read through the sparse one
        {Ob + 3 * MB, B + heap_off + 3 * MB, Rb + 5 * MB, (uint32_t)(MB / 4), 0x5A000000u}};  // write through the sparse address, read through the plain one
    if (!sp_begin(&c)) goto out;
    vk.vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pp);
    for (int k = 0; k < 4; k++) {
        vk.vkCmdPushConstants(c.cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, &pc[k]);
        vk.vkCmdDispatch(c.cb, (uint32_t)(MB / 4 / 64), 1, 1);
        VkMemoryBarrier m2 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
        vk.vkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m2, 0, NULL, 0, NULL);
    }
    t0 = sp_ns(); r = sp_run(&c);
    { const char *what[4] = {"read through B + offset (bound)", "read through B + unbound offset", "written through the plain address, read through the sparse one in the same invocation",
                             "written through the sparse address, read through the plain one in the same invocation"};
      uint32_t key[4] = {0xA5000000u, 0, 0x3C000000u, 0x5A000000u};
      for (int k = 0; k < 4; k++) {
          size_t ba = 0; uint32_t bv = 0; int ok = !r && sp_check(rp + (2 + k) * MB / 4, MB / 4, key[k], k == 1, &ba, &bv);
          // (the CPU's view of the written memory too: what landed in M)
          size_t bm = 0; uint32_t bmv = 0; int okm = k < 2 || (!r && sp_check(mp + k * MB / 4, MB / 4, key[k], 0, &bm, &bmv));
          SPL("4.%d: %s: %s%s (submission %d, %.2f ms for the four)", k + 1, what[k], sp_ok(ok), okm ? "" : "; the memory itself does not hold the written words", r, (sp_ns() - t0) / 1e6);
          if (!ok && !r) SPL("4.%d: word %zu is %#x, want %#x", k + 1, ba, bv, k == 1 ? 0 : key[k] ^ (uint32_t)ba);
      } }
    // 5: binds of one sparse block each at offsets past the 64 MiB, then unbinds; one call each, then one call for all
    { enum { NB = 1000 }; VkSparseMemoryBind *bs = calloc(NB, sizeof *bs);
      uint64_t base = heap_off + msz + al, blk = al, nfit = msz / blk;
      if (bs && base + NB * blk <= span) {
          for (int i = 0; i < NB; i++) bs[i] = (VkSparseMemoryBind){base + (uint64_t)i * blk, blk, M, ((uint64_t)i % nfit) * blk, 0};
          uint64_t a = sp_ns(); int fail = 0; for (int i = 0; i < NB && !fail; i++) fail = sp_bind(S, &bs[i], 1, bf) != VK_SUCCESS; uint64_t a1 = sp_ns();
          for (int i = 0; i < NB; i++) bs[i].memory = VK_NULL_HANDLE;
          for (int i = 0; i < NB && !fail; i++) fail = sp_bind(S, &bs[i], 1, bf) != VK_SUCCESS; uint64_t a2 = sp_ns();
          for (int i = 0; i < NB; i++) bs[i].memory = M;
          int f2 = sp_bind(S, bs, NB, bf) != VK_SUCCESS; uint64_t a3 = sp_ns();
          for (int i = 0; i < NB; i++) bs[i].memory = VK_NULL_HANDLE;
          f2 |= sp_bind(S, bs, NB, bf) != VK_SUCCESS; uint64_t a4 = sp_ns();
          SPL("5: %d binds of one %llu KiB block, one call each (with its fence): %.1f us a bind, %.1f us an unbind%s; all in one call: %.2f ms to bind, %.2f ms to unbind%s",
              NB, (unsigned long long)(blk >> 10), (a1 - a) / 1e3 / NB, (a2 - a1) / 1e3 / NB, fail ? " (A CALL FAILED)" : "", (a3 - a2) / 1e6, (a4 - a3) / 1e6, f2 ? " (A CALL FAILED)" : "");
      } else SPL("5: not run (no room past the 64 MiB in the span)");
      free(bs); }
out:
    if (bound && bf) { VkSparseMemoryBind u = {heap_off, msz, VK_NULL_HANDLE, 0, 0}; r = sp_bind(S, &u, 1, bf); if (r) SPL("cleanup: unbind %d", r); }
    if (pp) vk.vkDestroyPipeline(V.dev, pp, NULL);
    if (pl) vk.vkDestroyPipelineLayout(V.dev, pl, NULL);
    if (sm) vk.vkDestroyShaderModule(V.dev, sm, NULL);
    if (c.pool) vk.vkDestroyCommandPool(V.dev, c.pool, NULL);
    if (c.f) vk.vkDestroyFence(V.dev, c.f, NULL);
    if (bf) vk.vkDestroyFence(V.dev, bf, NULL);
    if (R) vk.vkDestroyBuffer(V.dev, R, NULL);
    if (RM) vk.vkFreeMemory(V.dev, RM, NULL);
    if (O) vk.vkDestroyBuffer(V.dev, O, NULL);
    if (S) vk.vkDestroyBuffer(V.dev, S, NULL);
    if (M) vk.vkFreeMemory(V.dev, M, NULL);
    // 6: the largest single allocation (KGSL commits it: freed at once)
    { const uint32_t mbs[4] = {512, 1024, 2048, 4095}; char line[256]; size_t o = 0;
      for (int k = 0; k < 4; k++) {
          VkMemoryAllocateInfo bi = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = (uint64_t)mbs[k] << 20, .memoryTypeIndex = V.guest_type}; VkDeviceMemory m = VK_NULL_HANDLE;
          uint64_t a = sp_ns(); VkResult ar = vk.vkAllocateMemory(V.dev, &bi, NULL, &m); double ms = (sp_ns() - a) / 1e6;
          if (!ar) vk.vkFreeMemory(V.dev, m, NULL);
          o += (size_t)snprintf(line + o, sizeof line - o, "%s%u MiB %s (%.0f ms)", k ? ", " : "", mbs[k], ar ? "refused" : "ok", ms);
          if (ar) break;
      }
      SPL("6: single allocations of the guest type: %s (maxMemoryAllocationSize %llu MiB)", line, (unsigned long long)(V.max_alloc >> 20)); }
    SPL("done");
}
#endif
