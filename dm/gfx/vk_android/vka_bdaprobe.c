// PEANUTS(plus): DM_VK_BDA_PROBE=1 (restart, diagnostic): whether the driver gives memory the GPU address the replay asks for (bufferDeviceAddressCaptureReplay,
// VkMemoryOpaqueCaptureAddressAllocateInfo). Every raw global memory access of the translated shaders looks its guest address up in the pool table (GMEM_MAP:
// the entry chosen last, a 2 MiB chunk's hint, else a 13-step search) to add that pool's delta (device address - guest address). Ocarina of Time's sky layers'
// vertex shaders make 61 such lookups and its foliage compute 149: Turnip inlines each with its branches and its search loop (79 and 30 hardware loops, the
// vertex shader 14,900-15,500 instructions with ~700 spill loads and ~440 spill stores, 48 registers, 4 waves); with every word through one entry the probe's
// vertex shader ran in a third of the time (docs/reference/shaders.md, Raw global memory loads one block each on Turnip). Pools placed at GPU address = guest
// address would make every delta 0 and the lookup an identity. This only asks the driver, nothing else uses it: for each address of a small list a 2 MiB
// allocation asks for it as its opaque capture address, a buffer on it reports its device address, and one line says what came back (and the GPU address a
// plain allocation gets)
#if defined(__ANDROID__)
#include "vka.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int vka_bda_probe_on(void) { char b[8]; return vka_env_str("DM_VK_BDA_PROBE", b, sizeof b) && atoi(b) == 1; }
void vka_bda_probe(int capture_replay) {
    if (!vka_bda_probe_on()) return;
    if (!capture_replay) { VLOG("BDA probe (DM_VK_BDA_PROBE): the device has no bufferDeviceAddressCaptureReplay: GPU addresses cannot be chosen"); return; }
    PFN_vkGetBufferDeviceAddress gba = (PFN_vkGetBufferDeviceAddress)vk.vkGetDeviceProcAddr(V.dev, "vkGetBufferDeviceAddress");
    PFN_vkGetDeviceMemoryOpaqueCaptureAddress gma = (PFN_vkGetDeviceMemoryOpaqueCaptureAddress)vk.vkGetDeviceProcAddr(V.dev, "vkGetDeviceMemoryOpaqueCaptureAddress");
    PFN_vkAllocateMemory alloc = (PFN_vkAllocateMemory)vk.vkGetDeviceProcAddr(V.dev, "vkAllocateMemory");
    PFN_vkFreeMemory freem = (PFN_vkFreeMemory)vk.vkGetDeviceProcAddr(V.dev, "vkFreeMemory");
    PFN_vkCreateBuffer cbuf = (PFN_vkCreateBuffer)vk.vkGetDeviceProcAddr(V.dev, "vkCreateBuffer");
    PFN_vkDestroyBuffer dbuf = (PFN_vkDestroyBuffer)vk.vkGetDeviceProcAddr(V.dev, "vkDestroyBuffer");
    PFN_vkBindBufferMemory bind = (PFN_vkBindBufferMemory)vk.vkGetDeviceProcAddr(V.dev, "vkBindBufferMemory");
    if (!gba || !gma || !alloc || !freem || !cbuf || !dbuf || !bind) { VLOG("BDA probe: entry points missing"); return; }
    const VkDeviceSize sz = 2u << 20;
    uint32_t mt = V.guest_type < 32 ? V.guest_type : 0;
    // the GPU address of a plain allocation (what the driver picks), then the addresses asked for: low, the guest block's range, high
    static const uint64_t want[] = {0, 0x100000000ull, 0x4300000000ull, 0x4310200000ull, 0x5f00000000ull, 0x7f0000000000ull};
    char line[1400]; size_t n = 0; line[0] = 0;
    for (size_t i = 0; i < sizeof want / sizeof *want && n < sizeof line - 160; i++) {
        VkMemoryOpaqueCaptureAddressAllocateInfo oc = {VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO, .opaqueCaptureAddress = want[i]};
        VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = want[i] ? &oc : NULL,
                                        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT | (want[i] ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT : 0)};
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &fl, .allocationSize = sz, .memoryTypeIndex = mt};
        VkDeviceMemory mem = VK_NULL_HANDLE; VkResult r = alloc(V.dev, &ai, NULL, &mem);
        uint64_t got = 0, bda = 0;
        if (!r) {
            VkDeviceMemoryOpaqueCaptureAddressInfo gi = {VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO, .memory = mem};
            got = gma(V.dev, &gi);
            VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .flags = want[i] ? VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT : 0, .size = sz,
                                     .usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
            VkBuffer b = VK_NULL_HANDLE;
            if (!cbuf(V.dev, &bi, NULL, &b)) {
                if (!bind(V.dev, b, mem, 0)) { VkBufferDeviceAddressInfo bai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b}; bda = gba(V.dev, &bai); }
                dbuf(V.dev, b, NULL);
            }
            freem(V.dev, mem, NULL);
        }
        n += (size_t)snprintf(line + n, sizeof line - n, "%s%s %#llx: %s%s, memory %#llx, buffer %#llx", i ? "; " : "", want[i] ? "asked" : "plain", (unsigned long long)want[i],
                              r ? "refused " : "made", r ? (r == VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS ? "(invalid opaque capture address)" : "(error)") : (want[i] && bda == want[i] ? " at that address" : want[i] ? " elsewhere" : ""),
                              (unsigned long long)got, (unsigned long long)bda);
    }
    VLOG("BDA probe (DM_VK_BDA_PROBE): memory type %u, 2 MiB each: %s", mt, line);
}
#endif
