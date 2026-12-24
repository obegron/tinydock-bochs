// Called between CPU slices, with no pending host work that can allocate.
// dlmalloc excludes its bookkeeping from each reported free region.
#include <emscripten/emscripten.h>
#include <stddef.h>
#include <string.h>

extern void malloc_inspect_all(void (*handler)(void *, void *, size_t, void *), void *);

static void clear_free(void *start, void *end, size_t used, void *arg)
{
    if (!used) {
        size_t length = (char *)end - (char *)start;
        memset(start, 0, length);
        *(size_t *)arg += length;
    }
}

extern void td_icache_clear(void); // bochs/cpu/icache.cc

EMSCRIPTEN_KEEPALIVE size_t td_clear_free(void)
{
    size_t cleared = 0;
    td_icache_clear();
    malloc_inspect_all(clear_free, &cleared);
    return cleared;
}
