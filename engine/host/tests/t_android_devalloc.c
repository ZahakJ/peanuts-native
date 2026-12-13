// The replay device's host allocations (engine/gfx/vk_android/vka_devalloc.h; vka_dev.c g_dev_alloc): a zero-size request takes no heap block and its free does nothing, a
// realloc out of it allocates, a realloc to zero frees, alignments above 16 bytes are kept, by realloc too. Under ASan a double or invalid free fails the run. Last, the
// driver's pattern: a million zero-size requests whose pointers are dropped, never freed (Turnip T30's kgsl_queue_submit, one per vkQueueSubmit). With the default
// allocator (malloc(0)) LeakSanitizer (Linux) reports each of them at exit and the run fails; here they all get the shared address and nothing leaks
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../gfx/vk_android/vka_devalloc.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

int main(void) {
    void *z = vka_da_alloc(0, 8), *z2 = vka_da_alloc(0, 256);
    CHECK(z && z == z2 && z == (void *)vka_da_zero, "zero-size requests share one address (%p %p)", z, z2);
    CHECK(((uintptr_t)z & 63) == 0, "the shared address is 64-byte aligned");
    vka_da_free(z); vka_da_free(z2); vka_da_free(NULL);   // no-ops
    for (size_t a = 1; a <= 4096; a *= 2) {
        uint8_t *p = vka_da_alloc(100, a);
        CHECK(p && ((uintptr_t)p % (a < 16 ? 1 : a)) == 0, "100 bytes at alignment %zu: %p", a, (void *)p);
        if (p) memset(p, 0xa5, 100);
        p = vka_da_realloc(p, 5000, a);   // the same alignment, the bytes kept
        CHECK(p && ((uintptr_t)p % (a < 16 ? 1 : a)) == 0 && p[0] == 0xa5 && p[99] == 0xa5, "realloc at alignment %zu: %p", a, (void *)p);
        vka_da_free(p);
    }
    uint8_t *r = vka_da_realloc(vka_da_zero, 40, 8);   // out of a zero-size block: a new block, the shared address untouched
    CHECK(r && r != vka_da_zero, "realloc of the zero-size address allocates");
    if (r) { memset(r, 1, 40); r = vka_da_realloc(r, 4000, 8); CHECK(r && r[39] == 1, "realloc keeps the content"); }
    CHECK(vka_da_realloc(r, 0, 8) == NULL, "realloc to zero frees and returns NULL");
    CHECK(vka_da_realloc(vka_da_zero, 0, 8) == NULL, "realloc of the zero-size address to zero");
    r = vka_da_realloc(vka_da_zero, 64, 256);
    CHECK(r && ((uintptr_t)r & 255) == 0, "realloc of the zero-size address at alignment 256: %p", (void *)r);
    vka_da_free(r);
    for (unsigned i = 0; i < sizeof vka_da_zero; i++) CHECK(!vka_da_zero[i], "the shared block is never written (byte %u)", i);
    // the driver's pattern: a zero-size block per submission, the pointer dropped (LeakSanitizer checks at exit)
    for (int i = 0; i < 1000000; i++) { void *volatile p = vka_da_alloc(0, 8); CHECK(p == vka_da_zero, "request %d", i); }
    printf(fails ? "t_android_devalloc: %d failures\n" : "t_android_devalloc: ok\n", fails);
    return fails != 0;
}
