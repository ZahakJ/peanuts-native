// The replay's Vulkan device host allocations (vka_dev.c g_dev_alloc, DM_VK_DEV_ALLOC): what Mesa's default allocator does (malloc, realloc, free), except that a zero-size
// request gets one shared static address that is never written and whose free does nothing. Turnip T30 (PurpleVK 26.3.0-devel git-62ac221a33) allocates
// u_trace_submission_data ? 32 : 0 bytes in kgsl_queue_submit and never frees the zero-size block; with the default allocator that is malloc(0), a real heap chunk kept on
// every vkQueueSubmit. Above 16-byte alignment a request goes to posix_memalign, and a realloc keeps it (Vulkan asks the same alignment as the original's).
// The zero-size address is one per file that includes this: include it from vka_dev.c only. A driver that used zero-size pointers as unique keys, or freed one through
// another allocator, would break; T30 does neither. Tested by engine/host/tests/t_android_devalloc.c
#ifndef VKA_DEVALLOC_H
#define VKA_DEVALLOC_H
#ifdef __APPLE__
#include <malloc/malloc.h>   // the host test on a Mac
#define malloc_usable_size malloc_size
#else
#include <malloc.h>
#endif
#include <stdlib.h>
#include <string.h>

static _Alignas(64) unsigned char vka_da_zero[64];
static void *vka_da_alloc(size_t size, size_t align) {
    if (!size) return vka_da_zero;
    if (align <= 16) return malloc(size);
    void *p = NULL; return posix_memalign(&p, align, size) ? NULL : p;
}
static void *vka_da_realloc(void *o, size_t size, size_t align) {
    if (o == (void *)vka_da_zero) o = NULL;
    if (!size) { free(o); return NULL; }
    if (align <= 16 || !o) return o ? realloc(o, size) : vka_da_alloc(size, align);
    void *p = vka_da_alloc(size, align);   // realloc would drop the alignment: a new block, the old one's bytes, the old one freed (kept if this fails)
    if (p) { size_t n = malloc_usable_size(o); memcpy(p, o, n < size ? n : size); free(o); }
    return p;
}
static void vka_da_free(void *m) { if (m && m != (void *)vka_da_zero) free(m); }
#endif
