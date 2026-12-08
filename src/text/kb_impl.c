/*
 * kb_text_shape implementation TU (R2c). Compiled with warnings off (module.cmake).
 *
 * kb's allocator macros route through the Ember allocator. kb frees without a size, so every block
 * carries a 16-byte header with its size (keeps 16-byte alignment). kb's memory helpers use SDL.
 *
 * kb is not hardened against hostile fonts. src/font validates tables before kb sees a font
 * (see src/font).
 */
#define KB_TEXT_SHAPE_IMPLEMENTATION
#define KB_TEXT_SHAPE_NO_CRT

#include "base/base.h"
#include "text/kb_init.h"

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_stdinc.h>

#define KBTS_EMB_HDR 16u

static void *kbts_emb_malloc(size_t size)
{
    uint8_t *p = embi_alloc(size + KBTS_EMB_HDR);
    *(size_t *)(void *)p = size;
    return p + KBTS_EMB_HDR;
}

static void kbts_emb_free(void *ptr)
{
    if (ptr == nullptr) {
        return;
    }
    uint8_t *base = (uint8_t *)ptr - KBTS_EMB_HDR;
    size_t size = *(size_t *)(void *)base;
    embi_free(base, size + KBTS_EMB_HDR);
}

#define KBTS_MALLOC(Data, Size) kbts_emb_malloc((Size))
#define KBTS_FREE(Data, Pointer) kbts_emb_free((Pointer))
#define KBTS_MEMSET(Dst, Value, Size) SDL_memset((Dst), (Value), (Size))
#define KBTS_MEMCPY(Dst, Src, Size) SDL_memcpy((Dst), (Src), (Size))

#ifdef EMBI_KB_LZ_TABLES
/* SZ4: the stripped copy of the header (tools/lz/kbstrip.c): its 26 Unicode tables are zero-initialized statics. */
#include "ember_kb/kb_text_shape.h"
#include "ember_kb/kb_tables.h"
#else
#include "kb_text_shape.h"
#endif

#ifdef EMBI_KB_LZ_TABLES
static SDL_InitState g_kb_tables_init;

void embi_kb_tables_init(void)
{
    if (!SDL_ShouldInit(&g_kb_tables_init)) {
        return; /* ready, or another thread expanded them (SDL_ShouldInit waited for it) */
    }
#define EMBI_KB_EXPAND(array, stream)                                                              \
    if (embi_lz_raw_size(stream, sizeof stream) != sizeof array ||                                 \
        !embi_lz_decode(stream + 4, sizeof stream - 4, (uint8_t *)array, sizeof array)) {          \
        embi_log_error("kb_text_shape table %s: the packed stream is damaged", #array);            \
    }
    EMBI_KB_TABLES(EMBI_KB_EXPAND)
#undef EMBI_KB_EXPAND
    SDL_SetInitialized(&g_kb_tables_init, true);
}

#ifdef EMBI_KB_TEST_HOOK
const void *embi_kb_table_for_test(size_t index, size_t *size)
{
    static const struct {
        const void *p;
        size_t n;
    } tables[] = {
#define EMBI_KB_ENTRY(array, stream) {array, sizeof array},
        EMBI_KB_TABLES(EMBI_KB_ENTRY)
#undef EMBI_KB_ENTRY
    };
    if (index >= sizeof tables / sizeof tables[0]) {
        return nullptr;
    }
    *size = tables[index].n;
    return tables[index].p;
}
#endif
#endif
