/*
 * Heap allocator and non-moving mark-sweep collector.
 *
 * Small cells come from 16 KB pages, one size class per page, carved from chunks (64 KB, then
 * doubling up to 256 KB). A page with no live cell after a sweep goes back to the page pool and may
 * take any size class. Cells above EMBI_JS_MAX_SMALL are individual allocations kept in a hash map
 * keyed by address. A word on the C stack that equals the address of a live cell's first byte marks
 * that cell (conservative scan). Interior addresses do not count.
 *
 * Collections. Marking runs from the roots: the conservative C-stack scan (from the current frame
 * up to the stack base recorded by the outermost embi_js_enter, or to the OS stack top when GC
 * runs outside one), the atom table, persistent handles, the pending exception, the job queue and
 * the root callbacks. Weak handles and ephemeron entries are cleared after marking when their
 * target is unmarked.
 *
 * Sweeping is lazy. A collection queues pages per size class and frees nothing itself, except
 * large cells, which are swept eagerly. A refill sweeps the queue of its class before it takes a
 * page from the pool, and the next collection finishes whatever is still queued before it marks.
 * The free lists are emptied when a collection starts, and each swept page links all its free
 * cells, so the allocator only ever hands out cells from swept pages.
 *
 * Generational mode (off by default) keeps the mark bit set on survivors (sticky: 1 is old). A
 * minor collection marks from the roots and the remembered set only, so it skips old cells, and
 * it queues only the pages given free cells since the previous collection began. Old unmarked
 * cells on those pages survive, and the next major collection frees them. EMBI_JS_WB records an
 * old cell that stores a young one in the remembered set.
 *
 * Aging (on by default with generational mode): a minor collection does not make the young cells
 * it reaches old at once. A cell reached for the first time stays young, with its aged bit set (a
 * bitmap of the chunk, beside the pages); a minor collection that reaches an aged cell makes it
 * old. So a cell that lives across one minor collection and dies soon after (a list rebuilt on
 * every frame, whose rows are in the document when the collection runs) is freed by the next
 * minor collection instead of waiting for a major one. See age_survivors.
 */
#include "js/heap.h"
#include "js/ic.h"
#include "js/interp.h"
#include "js/jobs.h"
#include "js/runtime.h"
#include "js/string.h"

#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#include <stdlib.h>

#define EMBI_NOINLINE __attribute__((noinline))
#define EMBI_NO_ASAN __attribute__((no_sanitize_address))

_Thread_local embi_js_heap *embi_js_wb_heap = nullptr;

static const uint32_t g_class_size[EMBI_JS_NUM_CLASSES] = {
    16,  32,  48,  64,  80,   96,   112,  128,  160,  192,
    224, 256, 320, 384, 448,  512,  768,  1024, 1536, 2048,
};

struct embi_js_chunk {
    uint8_t *base; /* EMBI_JS_PAGE_BYTES aligned start of the first page */
    void *raw;     /* pointer returned by embi_alloc, for freeing */
    size_t raw_size;
    uint32_t npages;   /* pages in this chunk: EMBI_JS_CHUNK_FIRST_PAGES .. EMBI_JS_CHUNK_PAGES */
    uint8_t page_class[EMBI_JS_CHUNK_PAGES];
    uint8_t page_young[EMBI_JS_CHUNK_PAGES]; /* set while the page is in heap.young */
    uint8_t page_unswept[EMBI_JS_CHUNK_PAGES]; /* set while the page waits in a sweep queue */
    uint32_t pooled;                         /* pages of this chunk in the page pool */
    bool releasing;                          /* set while release_empty_chunks drops it */
    /* The aged bit of each 16-byte granule (a cell's first one): AGED_WORDS words per page, npages pages. */
    uint64_t aged[];
};

#define AGED_WORDS (EMBI_JS_PAGE_BYTES / 16u / 64u)

static size_t chunk_struct_bytes(uint32_t npages)
{
    return sizeof(embi_js_chunk) + (size_t)npages * AGED_WORDS * sizeof(uint64_t);
}

/* The word and bit of the aged bit of the cell at a, in chunk ch. */
static uint64_t *aged_word(embi_js_chunk *ch, uintptr_t a, uint64_t *bit)
{
    size_t g = (a - (uintptr_t)ch->base) >> 4;
    *bit = (uint64_t)1 << (g & 63u);
    return &ch->aged[g >> 6];
}

static bool aged_test(const embi_js_chunk *ch, uintptr_t a)
{
    size_t g = (a - (uintptr_t)ch->base) >> 4;
    return (ch->aged[g >> 6] >> (g & 63u)) & 1u;
}

/* True when page p of ch holds an aged cell. */
static bool page_has_aged(const embi_js_chunk *ch, uint32_t p)
{
    uint64_t any = 0;
    for (uint32_t i = 0; i < AGED_WORDS; i++) {
        any |= ch->aged[(size_t)p * AGED_WORDS + i];
    }
    return any != 0;
}

static size_t chunk_bytes(const embi_js_chunk *c)
{
    return (size_t)c->npages << EMBI_JS_PAGE_SHIFT;
}

typedef struct large_ref {
    uintptr_t addr;
    size_t size;
} large_ref;

/* What collect does: a minor or a major collection, or a step of the incremental major collection in progress (which
 * may finish it). A minor or major request while one is in progress finishes it. */
enum { GC_MINOR, GC_MAJOR, GC_STEP };

static void collect(embi_js_runtime *rt, int kind, uintptr_t lo);
static void collect_for_alloc(embi_js_runtime *rt);
static void collect_entry(embi_js_runtime *rt, int kind);
static void finish_sweep(embi_js_heap *h);

/* ------------------------------------------------------------------ setup and teardown */

void embi_js_heap_init(embi_js_heap *h)
{
    memset(h, 0, sizeof *h);
    for (uint32_t i = 0; i <= EMBI_JS_MAX_SMALL / 16u; i++) {
        uint32_t want = i * 16u;
        uint32_t c = 0;
        while (g_class_size[c] < want) {
            c++;
        }
        h->class_of[i] = (uint8_t)c;
    }
    h->min_trigger = EMBI_JS_GC_FLOOR_BYTES;
    h->trigger_factor = EMBI_JS_GC_FACTOR_MAX;
    h->threshold = h->min_trigger;
    h->major_limit = h->min_trigger;
    h->next_chunk_pages = EMBI_JS_CHUNK_FIRST_PAGES;
    h->inc_step = EMBI_JS_GC_INC_STEP;
    h->inc_ratio = EMBI_JS_GC_INC_RATIO;
    h->aging = true;
#ifdef __wasm__
    h->safepoint_only = true; /* locals are not in memory: collect_entry could not see them (see embi_js_gc_safepoint) */
#endif
    embi_hashmap_init(&h->large);
}

void embi_js_heap_set_ops(embi_js_heap *h, uint8_t type, embi_js_type_ops ops)
{
    EMBI_ASSERT(type < EMBI_JS_CELL_TYPE_COUNT);
    h->ops[type] = ops;
}

static void chunk_insert(embi_js_heap *h, embi_js_chunk *c)
{
    uint32_t lo = 0;
    uint32_t hi = h->chunks.len;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if ((uintptr_t)h->chunks.data[mid]->base < (uintptr_t)c->base) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    embi_vec_reserve(&h->chunks, h->chunks.len + 1u);
    memmove(&h->chunks.data[lo + 1u], &h->chunks.data[lo],
            (size_t)(h->chunks.len - lo) * sizeof h->chunks.data[0]);
    h->chunks.data[lo] = c;
    h->chunks.len++;
}

/* Returns the chunk whose address range contains addr, or nullptr. */
static embi_js_chunk *chunk_for(const embi_js_heap *h, uintptr_t addr)
{
    uint32_t lo = 0;
    uint32_t hi = h->chunks.len;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if ((uintptr_t)h->chunks.data[mid]->base <= addr) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return nullptr;
    }
    embi_js_chunk *c = h->chunks.data[lo - 1u];
    return addr - (uintptr_t)c->base < chunk_bytes(c) ? c : nullptr;
}

/* ------------------------------------------------------------------ page pool */

static void pool_push(embi_js_heap *h, embi_js_chunk *c, uint32_t p)
{
    c->page_class[p] = EMBI_JS_NO_CLASS;
    embi_js_page_ref r = {c, p};
    embi_vec_push(&h->free_pages, r);
    c->pooled++;
}

static embi_js_page_ref pool_pop(embi_js_heap *h)
{
    embi_js_page_ref r = embi_vec_pop(&h->free_pages);
    r.chunk->pooled--;
    if (h->free_pages.len < h->pool_low) {
        h->pool_low = h->free_pages.len;
    }
    return r;
}

static void new_chunk(embi_js_heap *h)
{
    /* J5m3: a heap starts with small chunks, so a small script's footprint is not padded by a full
     * 256 KB chunk. Each new chunk doubles the page count until EMBI_JS_CHUNK_PAGES. */
    uint32_t np = h->next_chunk_pages;
    if (np < EMBI_JS_CHUNK_PAGES) {
        h->next_chunk_pages = np * 2u;
    }
    size_t raw_size = ((size_t)np << EMBI_JS_PAGE_SHIFT) + EMBI_JS_PAGE_BYTES;
    uint8_t *raw = embi_alloc(raw_size);
    uintptr_t aligned = ((uintptr_t)raw + EMBI_JS_PAGE_BYTES - 1u) & ~((uintptr_t)EMBI_JS_PAGE_BYTES - 1u);
    embi_js_chunk *c = embi_alloc(chunk_struct_bytes(np));
    memset(c, 0, chunk_struct_bytes(np));
    c->base = (uint8_t *)aligned;
    c->raw = raw;
    c->raw_size = raw_size;
    c->npages = np;
    memset(c->page_class, EMBI_JS_NO_CLASS, sizeof c->page_class);
    chunk_insert(h, c);
    for (uint32_t i = np; i-- > 0;) {
        pool_push(h, c, i);
    }
}

/* Drops every chunk whose pages are all in the pool, except one spare. After a major collection the spare goes too when
 * the pool never held fewer pages than the spare has since the major collection before: the allocations of that cycle,
 * garbage included, fitted in the other chunks. Otherwise it stays, so a heap whose cycles need it does not free and
 * remake a chunk each time. Runs only when the sweep is finished, so no queue or young list still names a page of a
 * dropped chunk. */
static void release_empty_chunks(embi_js_heap *h)
{
    bool major = h->release_major;
    h->release_major = false;
    uint32_t full = 0;
    uint32_t spare_pages = 0;
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        const embi_js_chunk *c = h->chunks.data[ci];
        if (c->pooled == c->npages) {
            spare_pages = full == 0 ? c->npages : spare_pages;
            full++;
        }
    }
    uint32_t spare = major && full != 0 && h->pool_low >= spare_pages ? 0u : 1u;
    if (full <= spare) {
        if (major) {
            h->pool_low = h->free_pages.len;
        }
        return;
    }
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        embi_js_chunk *c = h->chunks.data[ci];
        if (c->pooled == c->npages) {
            if (spare != 0) {
                spare = 0;
            } else {
                c->releasing = true;
            }
        }
    }

    uint32_t w = 0;
    for (uint32_t i = 0; i < h->free_pages.len; i++) {
        if (!h->free_pages.data[i].chunk->releasing) {
            h->free_pages.data[w++] = h->free_pages.data[i];
        }
    }
    h->free_pages.len = w;
    w = 0;
    for (uint32_t i = 0; i < h->young.len; i++) {
        if (!h->young.data[i].chunk->releasing) {
            h->young.data[w++] = h->young.data[i];
        }
    }
    h->young.len = w;

    w = 0;
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        embi_js_chunk *c = h->chunks.data[ci];
        if (!c->releasing) {
            h->chunks.data[w++] = c;
            continue;
        }
        embi_free(c->raw, c->raw_size);
        embi_free(c, chunk_struct_bytes(c->npages));
        h->released_chunks++;
    }
    h->chunks.len = w;
    if (major) {
        h->pool_low = h->free_pages.len;
    }
}

void embi_js_heap_destroy(embi_js_heap *h)
{
    if (embi_js_wb_heap == h) {
        embi_js_wb_heap = nullptr;
    }
    /* Finalize everything first, while every cell is still intact. Dead cells on pages still
     * queued for the lazy sweep are not finalized yet, so they are finalized here. */
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        embi_js_chunk *c = h->chunks.data[ci];
        for (uint32_t p = 0; p < c->npages; p++) {
            uint8_t cls = c->page_class[p];
            if (cls == EMBI_JS_NO_CLASS) {
                continue;
            }
            size_t sz = g_class_size[cls];
            uint8_t *page = c->base + (size_t)p * EMBI_JS_PAGE_BYTES;
            for (size_t off = 0; off + sz <= EMBI_JS_PAGE_BYTES; off += sz) {
                embi_js_cell *cell = (embi_js_cell *)(page + off);
                if (cell->type != EMBI_JS_CELL_FREE && h->ops[cell->type].finalize) {
                    h->ops[cell->type].finalize(cell);
                }
            }
        }
    }
    embi_hashmap_iter it = embi_hashmap_iter_begin(&h->large);
    uint64_t addr = 0;
    uint64_t size = 0;
    while (embi_hashmap_iter_next(&it, &addr, &size)) {
        embi_js_cell *cell = (embi_js_cell *)(uintptr_t)addr;
        if (h->ops[cell->type].finalize) {
            h->ops[cell->type].finalize(cell);
        }
    }

    if (h->inc != nullptr) {
        embi_vec_free(&h->inc->gray);
        embi_vec_free(&h->inc->ephemerons);
        embi_free(h->inc, sizeof *h->inc);
        h->inc = nullptr;
        h->marking = false;
    }

    /* Then release the memory. */
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        embi_js_chunk *c = h->chunks.data[ci];
        embi_free(c->raw, c->raw_size);
        embi_free(c, chunk_struct_bytes(c->npages));
    }
    it = embi_hashmap_iter_begin(&h->large);
    while (embi_hashmap_iter_next(&it, &addr, &size)) {
        embi_free((void *)(uintptr_t)addr, (size_t)size);
    }
    embi_vec_free(&h->chunks);
    embi_vec_free(&h->free_pages);
    for (uint32_t cls = 0; cls < EMBI_JS_NUM_CLASSES; cls++) {
        embi_vec_free(&h->unswept[cls]);
    }
    embi_vec_free(&h->young);
    embi_vec_free(&h->remembered);
    embi_vec_free(&h->aged);
    embi_hashmap_free(&h->large);
    memset(h->free_lists, 0, sizeof h->free_lists);
    h->live_bytes = 0;
    h->unswept_total = 0;
}

/* ------------------------------------------------------------------ allocation */

static void page_set_young(embi_js_heap *h, embi_js_chunk *c, uint32_t p)
{
    if (!c->page_young[p]) {
        c->page_young[p] = 1;
        embi_js_page_ref r = {c, p};
        embi_vec_push(&h->young, r);
    }
}

static void sweep_page(embi_js_heap *h, embi_js_chunk *c, uint32_t p, uint8_t cls, bool keep_empty);

/* Chunks are released once the lazy sweep has drained, not only when a collection finishes it, so
 * an alloc-triggered major still gives back its whole chunks as soon as the queues empty. */
static void release_if_drained(embi_js_heap *h)
{
    if (h->release_pending && h->unswept_total == 0) {
        h->release_pending = false;
        release_empty_chunks(h);
    }
}

/* The pool is empty, so before a new chunk is carved, the queued pages of the other classes are
 * swept (round-robin after cls) until one of them goes back to the pool or every queue is empty.
 * Pages that keep live cells link their free cells onto their own class, which is still useful.
 * cls's own queue is empty when this runs. */
static void sweep_others_for_pool(embi_js_heap *h, uint32_t cls)
{
    uint32_t c = cls;
    while (h->free_pages.len == 0 && h->unswept_total != 0) {
        c = (c + 1u) % EMBI_JS_NUM_CLASSES;
        if (h->unswept[c].len == 0) {
            continue;
        }
        embi_js_page_ref r = embi_vec_pop(&h->unswept[c]);
        h->unswept_total--;
        sweep_page(h, r.chunk, r.index, (uint8_t)c, false);
    }
}

/* Paced sweep: the pages a collection queued are swept a few at a time while the mutator allocates (every refill), so
 * that the queue is empty once a quarter of the allocation budget is spent. The next collection would otherwise sweep
 * what is left at its start, and after a major collection that is most of the heap at once. The span is a fraction of
 * the budget: the finalizers run while what they free is recent (and in the cache), and most of the allocations (most
 * frames of a page that allocates at a steady rate) come after it and sweep nothing. */
static void sweep_paced(embi_js_heap *h)
{
    if (h->unswept_total == 0) {
        return;
    }
    size_t span = h->threshold / 4u;
    size_t due = span == 0 || h->bytes_since_gc >= span ? h->sweep_goal : h->sweep_goal * h->bytes_since_gc / span;
    size_t done = h->sweep_goal > h->unswept_total ? h->sweep_goal - h->unswept_total : 0;
    uint32_t c = h->sweep_rr;
    while (done < due && h->unswept_total != 0) {
        c = (c + 1u) % EMBI_JS_NUM_CLASSES;
        if (h->unswept[c].len == 0) {
            continue;
        }
        embi_js_page_ref r = embi_vec_pop(&h->unswept[c]);
        h->unswept_total--;
        sweep_page(h, r.chunk, r.index, (uint8_t)c, false);
        done++;
    }
    h->sweep_rr = c;
}

/* Gives the class a free cell. It sweeps queued pages of the class first, so that a page that has
 * free cells is reused before a new one is carved from the pool. A page that held no live cell stays with the class
 * here, its cells free, rather than go back to the pool: so an allocation sweeps one page of its class, and the rest of
 * the queue is left to the pace (after a collection that found most of a window garbage, sweeping on to a page with a
 * live cell would take every garbage page of the class at one allocation: a burst), and it takes its cells from the page
 * it swept, still in the cache, not from one carved anew. */
static void refill_class(embi_js_heap *h, uint32_t cls)
{
    sweep_paced(h);
    while (h->free_lists[cls] == nullptr && h->unswept[cls].len != 0) {
        embi_js_page_ref r = embi_vec_pop(&h->unswept[cls]);
        h->unswept_total--;
        sweep_page(h, r.chunk, r.index, (uint8_t)cls, true);
    }
    if (h->free_lists[cls] != nullptr) {
        release_if_drained(h);
        return;
    }
    if (h->free_pages.len == 0) {
        sweep_others_for_pool(h, cls);
    }
    release_if_drained(h);
    if (h->free_pages.len == 0) {
        new_chunk(h);
    }
    embi_js_page_ref pr = pool_pop(h);
    pr.chunk->page_class[pr.index] = (uint8_t)cls;
    size_t sz = g_class_size[cls];
    uint8_t *page = pr.chunk->base + (size_t)pr.index * EMBI_JS_PAGE_BYTES;
    uint32_t n = (uint32_t)(EMBI_JS_PAGE_BYTES / sz);
    for (uint32_t i = n; i-- > 0;) {
        embi_js_free_cell *fc = (embi_js_free_cell *)(page + (size_t)i * sz);
        fc->hdr.type = EMBI_JS_CELL_FREE;
        fc->hdr.mark = 0;
        fc->hdr.flags = 0;
        fc->hdr.aux = 0;
        fc->next = h->free_lists[cls];
        h->free_lists[cls] = fc;
    }
    page_set_young(h, pr.chunk, pr.index);
}

/* The bytes a cell occupies: its size class, or its large allocation. 0 for a non-heap address.
 * The chunk of the previous lookup is tried first, because marking visits cells that sit close
 * together, so the binary search over chunks runs only when the cell leaves that chunk. */
static size_t cell_bytes(embi_js_tracer *t, const embi_js_cell *c)
{
    uintptr_t a = (uintptr_t)c;
    embi_js_chunk *ch = t->chunk_hint;
    if (ch == nullptr || a - (uintptr_t)ch->base >= chunk_bytes(ch)) {
        ch = chunk_for(t->heap, a);
        t->chunk_hint = ch;
    }
    if (ch != nullptr) {
        uint8_t cls = ch->page_class[(a - (uintptr_t)ch->base) >> EMBI_JS_PAGE_SHIFT];
        if (cls != EMBI_JS_NO_CLASS) {
            return g_class_size[cls];
        }
    }
    uint64_t size = 0;
    if (t->heap->large.len != 0 && embi_hashmap_get(&t->heap->large, (uint64_t)a, &size)) {
        return (size_t)size;
    }
    return 0;
}

/* The growth factor for a live heap of the given size, before the cap from embi_js_set_gc_params. */
static double factor_for(size_t live)
{
    if (live <= EMBI_JS_GC_CURVE_LO) {
        return EMBI_JS_GC_FACTOR_MAX;
    }
    if (live >= EMBI_JS_GC_CURVE_HI) {
        return EMBI_JS_GC_FACTOR_MIN;
    }
    double t = (double)(live - EMBI_JS_GC_CURVE_LO) / (double)(EMBI_JS_GC_CURVE_HI - EMBI_JS_GC_CURVE_LO);
    return EMBI_JS_GC_FACTOR_MAX - (EMBI_JS_GC_FACTOR_MAX - EMBI_JS_GC_FACTOR_MIN) * t;
}

/* `shorten` applies the allocation-rate cut (minor budgets of a generational heap only). The allocation budget after a collection that left `live` bytes: the room under the heap limit
 * live * factor (heap.h). A factor at or below 1 leaves no room, so the budget is the floor. */
static size_t gc_budget(const embi_js_heap *h, size_t live, bool shorten)
{
    double f = factor_for(live);
    if (f > h->trigger_factor) {
        f = h->trigger_factor;
    }
    double room = f - 1.0;
    if (room < 0.0) {
        room = 0.0;
    }
    double grown = (double)live * room;
    size_t b = grown >= (double)h->min_trigger ? (size_t)grown : h->min_trigger;
    if (shorten && h->alloc_rate > EMBI_JS_GC_RATE_LO) {
        double s = (h->alloc_rate - EMBI_JS_GC_RATE_LO) / (EMBI_JS_GC_RATE_HI - EMBI_JS_GC_RATE_LO);
        if (s > 1.0) {
            s = 1.0;
        }
        b = (size_t)((double)b * (1.0 - 0.5 * s));
        if (b < h->min_trigger) {
            b = h->min_trigger;
        }
    }
    return b;
}

size_t embi_js_gc_count_unmarked(const embi_js_heap *h)
{
    size_t n = 0;
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        const embi_js_chunk *c = h->chunks.data[ci];
        for (uint32_t p = 0; p < c->npages; p++) {
            uint8_t cls = c->page_class[p];
            if (cls == EMBI_JS_NO_CLASS) {
                continue;
            }
            size_t sz = g_class_size[cls];
            for (size_t off = 0; off + sz <= EMBI_JS_PAGE_BYTES; off += sz) {
                const embi_js_cell *cell = (const embi_js_cell *)(c->base + (size_t)p * EMBI_JS_PAGE_BYTES + off);
                if (cell->type != EMBI_JS_CELL_FREE && cell->mark == 0 && !aged_test(c, (uintptr_t)cell)) {
                    n++;
                }
            }
        }
    }
    return n;
}

/* The allocation budget before the next collection. With aging, a minor collection keeps the young survivors young for
 * one more minor instead of promoting them, so the young generation can be larger at no cost in old growth: its budget
 * is EMBI_JS_GC_YOUNG_ROOM / (factor - 1) of the plain one (fewer minors for the same garbage). The floor, and a cap
 * set below the curve (embi_js_set_gc_params), are kept. */
static size_t next_budget(const embi_js_heap *h)
{
    size_t b = gc_budget(h, h->live_after_gc, h->generational);
    double curve = factor_for(h->live_after_gc);
    if (h->generational && h->aging && b > h->min_trigger && h->trigger_factor >= curve) {
        double room = curve - 1.0;
        if (room > 0.0 && EMBI_JS_GC_YOUNG_ROOM > room) {
            b = (size_t)((double)b * (EMBI_JS_GC_YOUNG_ROOM / room));
        }
    }
    return b;
}

void embi_js_gc_retune(embi_js_heap *h)
{
    h->threshold = next_budget(h);
    h->major_limit = gc_budget(h, h->major_live, false);
}

void embi_js_gc_hold_begin(embi_js_runtime *rt)
{
    embi_js_heap *h = &rt->heap;
    h->gc_hold++;
}

size_t embi_js_gc_alloc_mark(const embi_js_runtime *rt)
{
    return rt->heap.bytes_since_gc;
}

void embi_js_gc_forgive_since(embi_js_runtime *rt, size_t mark)
{
    embi_js_heap *h = &rt->heap;
    if (h->bytes_since_gc > mark) {
        h->bytes_since_gc = mark;
    }
}

void embi_js_gc_hold_end(embi_js_runtime *rt)
{
    embi_js_heap *h = &rt->heap;
    EMBI_ASSERT(h->gc_hold > 0);
    /* Clamped: an unbalanced end must not wrap the counter and hold collections off forever. What the
     * compile allocated stays counted, so a collection that became due during the hold runs at the
     * first allocation after it. */
    if (h->gc_hold > 0) {
        h->gc_hold--;
    }
}

embi_js_cell *embi_js_alloc_cell(embi_js_runtime *rt, size_t bytes, uint8_t type)
{
    embi_js_heap *h = &rt->heap;
    EMBI_ASSERT(!h->in_gc);
    EMBI_ASSERT(bytes >= sizeof(embi_js_cell));
    EMBI_ASSERT(type > EMBI_JS_CELL_FREE && type < EMBI_JS_CELL_TYPE_COUNT);

    bool due = (h->gc_hold == 0 || h->threshold < EMBI_JS_GC_HOLD_MIN_BUDGET) &&
               h->bytes_since_gc > h->threshold;
    if (h->stress_every != 0 && --h->stress_left == 0) {
        h->stress_left = h->stress_every;
        due = true;
    }
    if (due) {
        collect_for_alloc(rt);
    }

    size_t sz;
    embi_js_cell *c;
    if (bytes > EMBI_JS_MAX_SMALL) {
        sz = (bytes + 15u) & ~(size_t)15u;
        c = embi_calloc(1, sz);
        embi_hashmap_put(&h->large, (uint64_t)(uintptr_t)c, (uint64_t)sz);
        if (h->large_hi == 0 || (uintptr_t)c < h->large_lo) {
            h->large_lo = (uintptr_t)c;
        }
        if ((uintptr_t)c >= h->large_hi) {
            h->large_hi = (uintptr_t)c + 1u;
        }
    } else {
        uint32_t cls = h->class_of[(bytes + 15u) / 16u];
        if (!h->free_lists[cls]) {
            refill_class(h, cls);
        }
        embi_js_free_cell *fc = h->free_lists[cls];
        h->free_lists[cls] = fc->next;
        sz = g_class_size[cls];
        memset(fc, 0, bytes);
        c = (embi_js_cell *)fc;
    }
    c->type = type;
    h->live_bytes += sz;
    h->bytes_since_gc += sz;
    return c;
}

embi_js_cell *embi_js_heap_find_cell(const embi_js_heap *h, uintptr_t addr)
{
    if ((addr & 7u) != 0) {
        return nullptr;
    }
    uint64_t size = 0;
    if (h->large.len != 0 && embi_hashmap_get(&h->large, (uint64_t)addr, &size)) {
        return (embi_js_cell *)addr;
    }
    embi_js_chunk *c = chunk_for(h, addr);
    if (!c) {
        return nullptr;
    }
    size_t off = addr - (uintptr_t)c->base;
    uint8_t cls = c->page_class[off >> EMBI_JS_PAGE_SHIFT];
    if (cls == EMBI_JS_NO_CLASS) {
        return nullptr;
    }
    size_t sz = g_class_size[cls];
    size_t in_page = off & (EMBI_JS_PAGE_BYTES - 1u);
    if (in_page % sz != 0 || in_page / sz >= EMBI_JS_PAGE_BYTES / sz) {
        return nullptr;
    }
    embi_js_cell *cell = (embi_js_cell *)addr;
    return cell->type == EMBI_JS_CELL_FREE ? nullptr : cell;
}

void embi_js_heap_chunk_info(const embi_js_heap *h, uint32_t i, uintptr_t *base, uint32_t *npages,
                             uint32_t *pooled)
{
    EMBI_ASSERT(i < h->chunks.len);
    const embi_js_chunk *c = h->chunks.data[i];
    *base = (uintptr_t)c->base;
    *npages = c->npages;
    *pooled = c->pooled;
}

/* ------------------------------------------------------------------ marking */

#ifdef EMBI_JS_GC_VERIFY
static void verify_visit(embi_js_tracer *t, embi_js_cell *c);
#endif

/* True for a cell that an earlier collection found dead and whose page waits in a sweep queue. In a generational heap a
 * minor collection starts without finishing the previous sweep (collect), so such cells still look allocated. Nothing
 * reaches them through the heap, but a stale word on the stack can name one, and so can a list that their finalizers
 * prune (the bindings' list of wrappers); marking one would bring back a cell whose children may be freed already.
 * Survivors keep their mark on those pages (sticky), so an unmarked cell there is dead: cells allocated since are on
 * swept pages only. Large cells are swept eagerly, so they never qualify. An aged cell is young and alive (its page
 * waits for the sweep that keeps it): it is marked as any young cell. The caller saw the mark clear. */
static bool dead_unswept(embi_js_tracer *t, const embi_js_cell *c)
{
    uintptr_t a = (uintptr_t)c;
    embi_js_chunk *ch = t->chunk_hint;
    if (ch == nullptr || a - (uintptr_t)ch->base >= chunk_bytes(ch)) {
        ch = chunk_for(t->heap, a);
        t->chunk_hint = ch;
    }
    return ch != nullptr && ch->page_unswept[(a - (uintptr_t)ch->base) >> EMBI_JS_PAGE_SHIFT] != 0 &&
           !aged_test(ch, a);
}

static void mark_cell(embi_js_tracer *t, embi_js_cell *c)
{
#ifdef EMBI_JS_GC_VERIFY
    if (t->seen != nullptr) {
        verify_visit(t, c);
        return;
    }
#endif
    if (t->check) {
        t->found = t->found || c->mark == 0;
        return;
    }
    if (c->mark) {
        return;
    }
    if (t->heap->unswept_total != 0 && dead_unswept(t, c)) {
        return;
    }
    c->mark = 1;
    t->marked_bytes += cell_bytes(t, c);
    embi_vec_push(&t->gray, c);
    if (t->age) {
        embi_vec_push(&t->surv, c);
    }
}

void embi_js_mark_cell(embi_js_tracer *t, embi_js_cell *c)
{
    if (c) {
        mark_cell(t, c);
    }
}

void embi_js_mark_value(embi_js_tracer *t, embi_js_value v)
{
    if (embi_js_is_cell(v)) {
        mark_cell(t, embi_js_as_cell(v));
    }
}

static void drain(embi_js_tracer *t)
{
    while (t->gray.len != 0) {
        embi_js_cell *c = embi_vec_pop(&t->gray);
#ifdef EMBI_JS_GC_VERIFY
        t->owner = c;
        t->field = 0;
#endif
        embi_js_trace_fn fn = t->heap->ops[c->type].trace;
        if (fn) {
            fn(c, t);
        }
    }
#ifdef EMBI_JS_GC_VERIFY
    t->owner = nullptr;
#endif
}

/* Reads every aligned word in [lo, hi) and marks the cells whose first byte they name. The
 * volatile loads keep the compiler from dropping or caching the reads. ASan is disabled because
 * the stack holds redzones this reads on purpose. */
EMBI_NO_ASAN
static void scan_words(embi_js_tracer *t, uintptr_t lo, uintptr_t hi)
{
    /* Most stack words (return addresses, stack addresses, numbers) fall outside both the chunks (sorted by address)
     * and the large cells: two compares skip them. */
    const embi_js_heap *h = t->heap;
    uintptr_t clo = 0;
    uintptr_t cspan = 0;
    if (h->chunks.len != 0) {
        const embi_js_chunk *last = h->chunks.data[h->chunks.len - 1u];
        clo = (uintptr_t)h->chunks.data[0]->base;
        cspan = (uintptr_t)last->base + chunk_bytes(last) - clo;
    }
    const uintptr_t llo = h->large_lo;
    const uintptr_t lspan = h->large_hi - h->large_lo;
    for (uintptr_t p = lo; hi - p >= sizeof(uint64_t); p += sizeof(uint64_t)) {
        uint64_t w = *(const volatile uint64_t *)p;
        if (((uintptr_t)w - clo >= cspan && (uintptr_t)w - llo >= lspan) || (w & 7u) != 0) {
            continue;
        }
        if (embi_js_is_cell(w)) {
            embi_js_cell *c = embi_js_heap_find_cell(t->heap, (uintptr_t)w);
            if (c) {
                mark_cell(t, c);
            }
        }
    }
}

/* Scans the native stack from lo up to the stack base. lo is the low end of the frame collect_entry
 * passes down (see there), so the scan covers that frame, the callee-saved registers it spilled, and
 * every caller frame above it. Nothing below lo is read: collect and the page walks run below it,
 * and the cell pointers they leave behind on the stack are never roots.
 *
 * The upper bound is the stack base recorded by the outermost embi_js_enter, when that base lies
 * above lo. Outside an enter/leave pair, or when the recorded base is unusable, the scan goes up
 * to the OS thread stack top instead. That is wider than necessary but never misses a frame. */
static void scan_stack(embi_js_runtime *rt, embi_js_tracer *t, uintptr_t lo)
{
    uintptr_t hi = 0;
    if (rt->nest > 0 && rt->stack_base > lo) {
        hi = rt->stack_base;
    }
    if (hi == 0) {
        hi = embi_js_stack_top();
    }
    if (hi <= lo) {
        embi_log_warn("gc: native stack top unknown, skipping the conservative scan");
        return;
    }
    scan_words(t, lo, hi);
}

/* Atoms are permanent, so in a minor collection every atom but the fresh ones is old and marked already, and in the final
 * pause of an incremental one every atom but the fresh ones was marked when it began (t->fresh_atoms). */
static void mark_roots(embi_js_runtime *rt, embi_js_tracer *t)
{
    embi_js_atoms *a = &rt->atoms;
    if (t->fresh_atoms) {
        for (uint32_t i = 0; i < a->fresh.len; i++) {
            embi_js_mark_cell(t, &a->fresh.data[i]->hdr);
        }
    } else {
        for (uint32_t i = 0; i < a->cap; i++) {
            if (a->slots[i]) {
                embi_js_mark_cell(t, &a->slots[i]->hdr);
            }
        }
    }
    for (uint32_t i = 0; i < rt->persistent.slots.len; i++) {
        const embi_js_handle_slot *s = &rt->persistent.slots.data[i];
        if (s->used) {
            embi_js_mark_value(t, s->value);
        }
    }
    for (uint32_t i = rt->job_head; i < rt->jobs.len; i++) {
        embi_js_mark_value(t, rt->jobs.data[i]);
    }
    embi_js_mark_value(t, rt->pending_exception);
    for (uint32_t i = 0; i < rt->roots.len; i++) {
        rt->roots.data[i].fn(t, rt->roots.data[i].user);
    }
}

void embi_js_trace_ephemeron(embi_js_tracer *t, void *data, embi_js_ephemeron_mark_fn mark,
                             embi_js_ephemeron_clear_fn clear)
{
    if (t->check) {
        t->found = true; /* a weak table's values are not traced here: count them as young */
        return;
    }
    embi_js_ephemeron e = {data, mark, clear};
    embi_vec_push(&t->ephemerons, e);
}

/* Marks the values of ephemeron entries whose keys are marked, until no table marks anything new.
 * Each pass drains the mark stack first, so keys reached by values are seen by the next pass. */
static void mark_ephemerons(embi_js_tracer *t)
{
    bool again = true;
    while (again) {
        drain(t);
        again = false;
        for (uint32_t i = 0; i < t->ephemerons.len; i++) {
            embi_js_ephemeron *e = &t->ephemerons.data[i];
            if (e->mark(t, e->data)) {
                again = true;
            }
        }
    }
}

/* Removes the ephemeron entries whose keys did not get marked. Runs after the fixed point. */
static void clear_ephemerons(embi_js_tracer *t)
{
    for (uint32_t i = 0; i < t->ephemerons.len; i++) {
        embi_js_ephemeron *e = &t->ephemerons.data[i];
        e->clear(e->data);
    }
}

static void clear_weak(embi_js_runtime *rt)
{
    for (uint32_t i = 0; i < rt->weak.slots.len; i++) {
        embi_js_handle_slot *s = &rt->weak.slots.data[i];
        if (s->used && embi_js_is_cell(s->value) && !embi_js_as_cell(s->value)->mark) {
            s->value = EMBI_JS_EMPTY;
        }
    }
}

/* Marks what each remembered old cell holds. A minor collection starts from here, so an old cell
 * that stored a young cell keeps it alive. The mark stack is drained by the next step. The
 * external bytes the old cell reports are not new growth (they were counted when it was made or
 * promoted), so they are discarded here; the young cells it reaches still count when drained. */
static void trace_remembered(embi_js_heap *h, embi_js_tracer *t)
{
    for (uint32_t i = 0; i < h->remembered.len; i++) {
        embi_js_cell *o = h->remembered.data[i];
        embi_js_trace_fn fn = h->ops[o->type].trace;
        if (fn) {
            size_t ext = t->external;
            fn(o, t);
            t->external = ext;
        }
    }
}

/* Empties the remembered set. Runs after marking, before the sweep, so no freed cell stays in it. */
static void clear_remembered(embi_js_heap *h)
{
    for (uint32_t i = 0; i < h->remembered.len; i++) {
        h->remembered.data[i]->flags = (uint16_t)(h->remembered.data[i]->flags & ~EMBI_JS_FLAG_REMEMBERED);
    }
    h->remembered.len = 0;
}

/* Clears every mark, so a major collection in a generational heap marks from scratch. */
static void clear_marks(embi_js_heap *h)
{
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        embi_js_chunk *c = h->chunks.data[ci];
        for (uint32_t p = 0; p < c->npages; p++) {
            uint8_t cls = c->page_class[p];
            if (cls == EMBI_JS_NO_CLASS) {
                continue;
            }
            size_t sz = g_class_size[cls];
            uint8_t *page = c->base + (size_t)p * EMBI_JS_PAGE_BYTES;
            for (size_t off = 0; off + sz <= EMBI_JS_PAGE_BYTES; off += sz) {
                embi_js_cell *cell = (embi_js_cell *)(page + off);
                if (cell->type != EMBI_JS_CELL_FREE) {
                    cell->mark = 0;
                }
            }
        }
    }
    embi_hashmap_iter it = embi_hashmap_iter_begin(&h->large);
    uint64_t addr = 0;
    uint64_t size = 0;
    while (embi_hashmap_iter_next(&it, &addr, &size)) {
        ((embi_js_cell *)(uintptr_t)addr)->mark = 0;
    }
}

/* ------------------------------------------------------------------ verifier (debug builds) */

#ifdef EMBI_JS_GC_VERIFY

/* The verifier's full mark: a cell is visited once, and nothing in it changes a mark bit. An edge
 * from an old cell (mark set outside this minor) to a cell the minor did not mark is a missing
 * write barrier. */
static void verify_visit(embi_js_tracer *t, embi_js_cell *c)
{
    t->field++;
    if (t->owner != nullptr && t->owner->mark != 0 && c->mark == 0) {
        embi_log_error("gc verify: old cell %p (type %u) holds the young cell %p (type %u) in "
                       "field %u, which the minor collection did not mark: a write barrier is "
                       "missing",
                       (void *)t->owner, (unsigned)t->owner->type, (void *)c, (unsigned)c->type,
                       (unsigned)t->field);
        abort();
    }
    uint64_t seen = 0;
    if (embi_hashmap_get(t->seen, (uint64_t)(uintptr_t)c, &seen)) {
        return;
    }
    embi_hashmap_put(t->seen, (uint64_t)(uintptr_t)c, 1);
    embi_vec_push(&t->gray, c);
}

/* Runs before a minor sweep, after its marking. The ephemeron callbacks read the collector's
 * marks, not this traversal's, so this pass leaves ephemeron values out (it can miss a barrier
 * fault that only reaches a value through a weak table; it never reports a false one). */
static void verify_minor(embi_js_runtime *rt, uintptr_t lo)
{
    embi_hashmap seen;
    embi_hashmap_init(&seen);
    embi_js_tracer v = {.heap = &rt->heap,
                        .gray = {nullptr, 0, 0},
                        .ephemerons = {nullptr, 0, 0},
                        .external = 0,
                        .marked_bytes = 0,
                        .minor = false,
                        .fresh_atoms = false,
                        .seen = &seen,
                        .owner = nullptr,
                        .field = 0};
    scan_stack(rt, &v, lo);
    mark_roots(rt, &v);
    drain(&v);
    embi_vec_free(&v.gray);
    embi_vec_free(&v.ephemerons);
    embi_hashmap_free(&seen);
}

#endif /* EMBI_JS_GC_VERIFY */

/* ------------------------------------------------------------------ sweeping */

/* Sweeps one size-class page. Dead cells are finalized and turned into FREE cells. Survivors keep
 * their marks in a generational heap (sticky) and lose them otherwise. A page left with no live
 * cell goes back to the pool, unless keep_empty. Otherwise its free cells are linked onto the class free list (the
 * lists were emptied when the collection started, so every free cell of the page is linked here)
 * and the page is recorded as young, because the allocator can take cells from it. One pass from
 * the page's end links the free cells as it goes, so the list starts at the lowest address. */
static void sweep_page(embi_js_heap *h, embi_js_chunk *c, uint32_t p, uint8_t cls, bool keep_empty)
{
    c->page_unswept[p] = 0;
    size_t sz = g_class_size[cls];
    uint8_t *page = c->base + (size_t)p * EMBI_JS_PAGE_BYTES;
    uint32_t n = (uint32_t)(EMBI_JS_PAGE_BYTES / sz);
    uint32_t live_n = 0;
    size_t freed = 0;
    embi_js_free_cell *head = nullptr;
    embi_js_free_cell *tail = nullptr;
    const bool any_aged = page_has_aged(c, p);

    for (uint32_t i = n; i-- > 0;) {
        embi_js_cell *cell = (embi_js_cell *)(page + (size_t)i * sz);
        if (cell->type != EMBI_JS_CELL_FREE) {
            if (cell->mark || (any_aged && aged_test(c, (uintptr_t)cell))) {
                if (!h->generational) {
                    cell->mark = 0;
                }
                live_n++;
                continue;
            }
            if (h->ops[cell->type].finalize) {
                h->ops[cell->type].finalize(cell);
            }
            cell->type = EMBI_JS_CELL_FREE;
            cell->flags = 0;
            cell->aux = 0;
            freed += sz;
        }
        embi_js_free_cell *fc = (embi_js_free_cell *)cell;
        fc->next = head;
        head = fc;
        if (!tail) {
            tail = fc;
        }
    }
    h->live_bytes -= freed;

    if (live_n == 0 && !keep_empty) {
        pool_push(h, c, p);
        return;
    }
    if (!head) {
        /* No free cell, but an aged cell must be swept again by the next minor collection, which frees it if it
         * died. */
        if (any_aged) {
            page_set_young(h, c, p);
        }
        return;
    }
    tail->next = h->free_lists[cls];
    h->free_lists[cls] = head;
    page_set_young(h, c, p);
}

/* Sweeps every queued page now. The pages it links (or pools) are then the young set. */
static void finish_sweep(embi_js_heap *h)
{
    for (uint32_t cls = 0; cls < EMBI_JS_NUM_CLASSES; cls++) {
        while (h->unswept[cls].len != 0) {
            embi_js_page_ref r = embi_vec_pop(&h->unswept[cls]);
            h->unswept_total--;
            sweep_page(h, r.chunk, r.index, (uint8_t)cls, false);
        }
    }
    if (h->release_pending) {
        h->release_pending = false;
        release_empty_chunks(h);
    }
}

/* Large cells are swept eagerly: each one is its own allocation, so freeing it needs no page. */
static void sweep_large(embi_js_heap *h)
{
    EMBI_VEC(large_ref) dead = {nullptr, 0, 0};
    embi_hashmap_iter it = embi_hashmap_iter_begin(&h->large);
    uint64_t addr = 0;
    uint64_t size = 0;
    while (embi_hashmap_iter_next(&it, &addr, &size)) {
        embi_js_cell *cell = (embi_js_cell *)(uintptr_t)addr;
        if (cell->mark) {
            if (!h->generational) {
                cell->mark = 0;
            }
            continue;
        }
        if (h->ops[cell->type].finalize) {
            h->ops[cell->type].finalize(cell);
        }
        large_ref r = {(uintptr_t)addr, (size_t)size};
        embi_vec_push(&dead, r);
    }
    /* Removing while iterating would invalidate the iterator, so remove afterwards. */
    for (uint32_t i = 0; i < dead.len; i++) {
        embi_hashmap_remove(&h->large, (uint64_t)dead.data[i].addr);
        h->live_bytes -= dead.data[i].size;
        embi_free((void *)dead.data[i].addr, dead.data[i].size);
    }
    embi_vec_free(&dead);
    if (h->large.len == 0) {
        h->large_lo = 0;
        h->large_hi = 0;
    }
}

/* Moves the young set into the sweep queues (a minor collection), or queues every page (a major
 * one). The young set starts again empty, so it collects the pages the next window allocates in. */
static void queue_sweep(embi_js_heap *h, bool major)
{
    if (major) {
        for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
            embi_js_chunk *c = h->chunks.data[ci];
            for (uint32_t p = 0; p < c->npages; p++) {
                if (c->page_class[p] != EMBI_JS_NO_CLASS && !c->page_unswept[p]) {
                    embi_js_page_ref r = {c, p};
                    embi_vec_push(&h->unswept[c->page_class[p]], r);
                    h->unswept_total++;
                    c->page_unswept[p] = 1;
                }
            }
        }
    }
    for (uint32_t i = 0; i < h->young.len; i++) {
        embi_js_page_ref r = h->young.data[i];
        r.chunk->page_young[r.index] = 0;
        if (!major && !r.chunk->page_unswept[r.index]) {
            embi_vec_push(&h->unswept[r.chunk->page_class[r.index]], r);
            h->unswept_total++;
            r.chunk->page_unswept[r.index] = 1;
        }
    }
    h->young.len = 0;
    h->sweep_goal = h->unswept_total;
}

/* ------------------------------------------------------------------ collection */

static void note_alloc_rate(embi_js_heap *h, uint64_t now)
{
    if (h->last_end_ns != 0 && now > h->last_end_ns) {
        double ms = (double)(now - h->last_end_ns) / 1e6;
        double rate = (double)h->bytes_since_gc / ms;
        h->alloc_rate = h->alloc_rate == 0.0 ? rate : 0.75 * h->alloc_rate + 0.25 * rate;
    }
}

/* Collection entry. Its frame is the lowest frame the conservative scan reads. The scan starts at lo,
 * the lower of this frame's frame address and the address of spill (its local buffer), so it covers
 * this frame and every caller above it, and nothing deeper.
 *
 * Layout assumption (not tied to one ABI): the callee-saved registers the caller keeps are pushed by
 * this function's prologue (__builtin_unwind_init forces that), into the frame between the frame
 * address and the locals on x86-64, and between the frame record and the locals on AArch64 GCC, where
 * the locals sit above the callee-save area. Taking the lower of the two bounds covers both layouts:
 * the frame record is below the saves on AArch64, and spill is below them on x86-64. The Win64
 * xmm6..xmm15 are copied into spill. spill is zeroed first, so no stale word of an earlier frame lies
 * in the scanned part of this frame. Test: test_js_gc_precise keeps a cell only in a register of the
 * caller across a collection. */
static EMBI_NOINLINE void collect_entry(embi_js_runtime *rt, int kind)
{
    volatile uint64_t spill[20];
    __builtin_unwind_init();
    for (size_t i = 0; i < 20; i++) {
        spill[i] = 0;
    }
#if defined(_WIN32) && defined(__x86_64__)
    /* Win64 keeps xmm6..xmm15 callee-saved, so a pointer can live only in one of them. */
    __asm__ volatile("movdqu %%xmm6, 0(%0)\n\t"
                     "movdqu %%xmm7, 16(%0)\n\t"
                     "movdqu %%xmm8, 32(%0)\n\t"
                     "movdqu %%xmm9, 48(%0)\n\t"
                     "movdqu %%xmm10, 64(%0)\n\t"
                     "movdqu %%xmm11, 80(%0)\n\t"
                     "movdqu %%xmm12, 96(%0)\n\t"
                     "movdqu %%xmm13, 112(%0)\n\t"
                     "movdqu %%xmm14, 128(%0)\n\t"
                     "movdqu %%xmm15, 144(%0)\n\t"
                     :
                     : "r"(spill)
                     : "memory");
#endif
    uintptr_t lo = (uintptr_t)spill;
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    if (fp < lo) {
        lo = fp;
    }
    collect(rt, kind, lo);
}

/* The chunk of a cell, through the tracer's hint; nullptr for a large cell. */
static embi_js_chunk *chunk_of(embi_js_tracer *t, const embi_js_cell *c)
{
    uintptr_t a = (uintptr_t)c;
    embi_js_chunk *ch = t->chunk_hint;
    if (ch == nullptr || a - (uintptr_t)ch->base >= chunk_bytes(ch)) {
        ch = chunk_for(t->heap, a);
        t->chunk_hint = ch;
    }
    return ch;
}

/* True when old cell o holds a young cell, or a weak table (whose values may be young). */
static bool holds_young(embi_js_heap *h, embi_js_tracer *chk, embi_js_cell *o)
{
    embi_js_trace_fn fn = h->ops[o->type].trace;
    if (fn == nullptr) {
        return false;
    }
    chk->found = false;
    fn(o, chk);
    return chk->found;
}

/* Clears every aged bit: a major collection makes every cell it reaches old, and its sweep frees the others. */
static void drop_aged(embi_js_heap *h)
{
    embi_js_tracer t = {.heap = h};
    for (uint32_t i = 0; i < h->aged.len; i++) {
        embi_js_chunk *ch = chunk_of(&t, h->aged.data[i]);
        if (ch != nullptr) {
            uint64_t bit = 0;
            uint64_t *w = aged_word(ch, (uintptr_t)h->aged.data[i], &bit);
            *w &= ~bit;
        }
    }
    embi_vec_free(&h->aged);
}

/* The end of a minor collection that ages its survivors (t->surv lists the young cells it marked). A cell reached for
 * the second time (aged) becomes old: its mark stays. Large cells and atoms (only the atoms interned since the last
 * collection are roots of a minor one) become old at once too. Every other survivor is young again: its mark is cleared
 * and its aged bit set, and its page stays young, so the next minor collection marks it again or sweeps it. The cells
 * aged by the last minor collection that this one did not reach are dead: their bits are cleared, so their sweep frees
 * them.
 *
 * The remembered set keeps its meaning (the old cells that may hold young ones): an owner stays in it while it holds a
 * cell that is young again, and a cell that became old joins it when it holds one. Returns the bytes made old. */
static size_t age_survivors(embi_js_heap *h, embi_js_tracer *t)
{
    size_t promoted = 0;
    EMBI_VEC(embi_js_cell *) next = {nullptr, 0, 0};
    embi_vec_reserve(&next, t->surv.len + 1u);
    t->gray.len = 0; /* empty after the marking: it lists the cells made old */
    for (uint32_t i = 0; i < t->surv.len; i++) {
        embi_js_cell *c = t->surv.data[i];
        embi_js_chunk *ch = chunk_of(t, c);
        if (ch == nullptr) {
            uint64_t size = 0;
            (void)embi_hashmap_get(&h->large, (uint64_t)(uintptr_t)c, &size);
            promoted += (size_t)size;
            embi_vec_push(&t->gray, c);
            continue;
        }
        uint64_t bit = 0;
        uint64_t *w = aged_word(ch, (uintptr_t)c, &bit);
        if ((*w & bit) != 0 || (c->type == EMBI_JS_CELL_STRING && (c->flags & EMBI_JS_FLAG_ATOM) != 0)) {
            *w &= ~bit;
            promoted += g_class_size[ch->page_class[((uintptr_t)c - (uintptr_t)ch->base) >> EMBI_JS_PAGE_SHIFT]];
            embi_vec_push(&t->gray, c);
            continue;
        }
        c->mark = 0;
        *w |= bit;
        next.data[next.len++] = c;
    }
    /* The aged cells this collection did not reach still carry their bit (a reached one lost it above). */
    for (uint32_t i = 0; i < h->aged.len; i++) {
        embi_js_cell *c = h->aged.data[i];
        embi_js_chunk *ch = chunk_of(t, c);
        uint64_t bit = 0;
        uint64_t *w = aged_word(ch, (uintptr_t)c, &bit);
        *w &= ~bit;
    }
    embi_vec_free(&h->aged);
    h->aged.data = next.data;
    h->aged.len = next.len;
    h->aged.cap = next.cap;

    embi_js_tracer chk = {.heap = h, .check = true};
    uint32_t keep = 0;
    for (uint32_t i = 0; i < h->remembered.len; i++) {
        embi_js_cell *o = h->remembered.data[i];
        if (h->aged.len != 0 && holds_young(h, &chk, o)) {
            h->remembered.data[keep++] = o;
        } else {
            o->flags = (uint16_t)(o->flags & ~EMBI_JS_FLAG_REMEMBERED);
        }
    }
    h->remembered.len = keep;
    if (h->aged.len != 0) {
        for (uint32_t i = 0; i < t->gray.len; i++) {
            embi_js_cell *o = t->gray.data[i];
            if ((o->flags & EMBI_JS_FLAG_REMEMBERED) == 0 && holds_young(h, &chk, o)) {
                o->flags = (uint16_t)(o->flags | EMBI_JS_FLAG_REMEMBERED);
                embi_vec_push(&h->remembered, o);
            }
        }
    }
    if (h->remembered.len > h->remembered_peak) {
        h->remembered_peak = h->remembered.len;
    }
    t->gray.len = 0;
    embi_vec_free(&chk.gray);
    embi_vec_free(&chk.ephemerons);
    return promoted;
}

/* The end of every collection, once the marking reached its fixed point: weak entries of dead cells are dropped, the
 * pages are queued for the lazy sweep (all of them after a major collection), large cells are swept, and the budgets
 * are set from what was marked. */
static void end_collection(embi_js_runtime *rt, embi_js_tracer *t, bool major)
{
    embi_js_heap *h = &rt->heap;
    h->major_now = major;
    clear_ephemerons(t);
    clear_weak(rt);
    h->major_now = false;
    size_t promoted = t->marked_bytes;
    if (t->age) {
        promoted = age_survivors(h, t);
    } else {
        if (major) {
            drop_aged(h);
        }
        clear_remembered(h);
    }
    h->aging_now = false;
    /* The interpreter's pooled iterator records are not roots: they die with the other unmarked cells. */
    embi_js_ir_pool_clear(rt);
    /* Every atom is marked now, and stays marked until a major collection marks them all again. */
    rt->atoms.fresh.len = 0;
    h->roots_full = false;

    /* The free lists are rebuilt from the pages that get swept. Every free cell of a page sits on
     * a list only after that page is swept, so nothing allocates from a page with unswept dead
     * cells. */
    memset(h->free_lists, 0, sizeof h->free_lists);
    queue_sweep(h, major);
    sweep_large(h);
    embi_vec_free(&t->gray);
    embi_vec_free(&t->ephemerons);
    embi_vec_free(&t->surv);

    /* What the survivors own outside the heap, in proportion to the bytes made old (all of it when every survivor
     * is). */
    size_t ext = t->external;
    if (promoted < t->marked_bytes) {
        ext = (size_t)((double)ext * (double)promoted / (double)t->marked_bytes);
    }
    size_t marked = promoted + ext;
    h->in_gc = false;
    h->bytes_since_gc = 0;
    h->gc_count++;
    if (major) {
        h->major_count++;
        h->major_live = marked;
        h->old_growth = 0;
        h->live_after_gc = marked;
        h->major_limit = gc_budget(h, marked, false);
        h->release_pending = true;
        h->release_major = true;
    } else {
        h->minor_count++;
        h->old_growth += marked;
        /* J5m3: a minor sweep can empty whole chunks too, so it releases them as a major does. */
        h->release_pending = true;
        h->live_after_gc = h->major_live + h->old_growth;
    }
    h->threshold = next_budget(h);
    h->last_end_ns = SDL_GetTicksNS();
}

/* ------------------------------------------------------------------ incremental major collections
 *
 * In a generational heap whose incremental mode is on (embi_js_gc_set_incremental), a major collection that the budget
 * starts does not stop the world. It begins by finishing the sweep, clearing every mark and marking the roots (not the
 * stack); then every inc_step bytes of allocation run a step that traces gray cells, about inc_ratio times the bytes
 * allocated since the step before; when a step finds the mark stack empty, or the bytes allocated since the beginning
 * pass inc_limit, the collection finishes in one pause: the stack and the roots again, the remembered set, the
 * ephemeron fixed point, then the end of every collection. No minor collection runs meanwhile, and nothing is swept.
 *
 * The write barrier is the generational one. A store into a marked cell (gray or black) of an unmarked cell remembers
 * the owner, and the final pause traces every remembered owner again, so a cell moved behind the marking into a cell
 * already traced is still found (incremental update). Roots are not barriered: the final pause marks them all again.
 * Cells allocated meanwhile are unmarked, and live when the final pause reaches them. Ephemeron tables register when
 * they are traced; the final pause drops duplicate registrations (a root pass registers again) before the fixed point,
 * and embi_js_root_remove drops the registrations of a root that goes away meanwhile (embi_js_gc_forget). */

static int cmp_ephemeron(const void *a, const void *b)
{
    const embi_js_ephemeron *x = a;
    const embi_js_ephemeron *y = b;
    uintptr_t dx = (uintptr_t)x->data, dy = (uintptr_t)y->data;
    uintptr_t cx = (uintptr_t)x->clear, cy = (uintptr_t)y->clear;
    return dx != dy ? (dx > dy) - (dx < dy) : (cx > cy) - (cx < cy);
}

static void dedupe_ephemerons(embi_js_tracer *t)
{
    uint32_t n = t->ephemerons.len;
    if (n < 2) {
        return;
    }
    SDL_qsort(t->ephemerons.data, n, sizeof t->ephemerons.data[0], cmp_ephemeron);
    uint32_t w = 1;
    for (uint32_t i = 1; i < n; i++) {
        if (cmp_ephemeron(&t->ephemerons.data[i], &t->ephemerons.data[w - 1u]) != 0) {
            t->ephemerons.data[w++] = t->ephemerons.data[i];
        }
    }
    t->ephemerons.len = w;
}

/* Traces gray cells until about `work` bytes got marked, or the mark stack is empty. */
static void drain_some(embi_js_tracer *t, size_t work)
{
    size_t m0 = t->marked_bytes;
    size_t cells = 0;
    size_t max_cells = work / 32u + 1u;
    while (t->gray.len != 0 && t->marked_bytes - m0 < work && cells < max_cells) {
        embi_js_cell *c = embi_vec_pop(&t->gray);
        embi_js_trace_fn fn = t->heap->ops[c->type].trace;
        if (fn) {
            fn(c, t);
        }
        cells++;
    }
}

/* Clears the marks of up to `pages` pages from the cursor (inc_ci, inc_p). Nothing is swept meanwhile, so no chunk is
 * released. A chunk added meanwhile is inserted in address order: before the cursor, it makes the cursor clear a chunk
 * again, never skip one. Cells allocated meanwhile are unmarked. Returns true when every page is clear, the large cells
 * included. */
static bool clear_some(embi_js_heap *h, uint32_t pages)
{
    while (h->inc_ci < h->chunks.len) {
        embi_js_chunk *c = h->chunks.data[h->inc_ci];
        while (h->inc_p < c->npages) {
            if (pages == 0) {
                return false;
            }
            pages--;
            h->inc_cleared++;
            uint8_t cls = c->page_class[h->inc_p];
            if (cls != EMBI_JS_NO_CLASS) {
                size_t sz = g_class_size[cls];
                uint8_t *page = c->base + (size_t)h->inc_p * EMBI_JS_PAGE_BYTES;
                for (size_t off = 0; off + sz <= EMBI_JS_PAGE_BYTES; off += sz) {
                    embi_js_cell *cell = (embi_js_cell *)(page + off);
                    if (cell->type != EMBI_JS_CELL_FREE) {
                        cell->mark = 0;
                    }
                }
            }
            h->inc_p++;
        }
        h->inc_ci++;
        h->inc_p = 0;
    }
    embi_hashmap_iter it = embi_hashmap_iter_begin(&h->large);
    uint64_t addr = 0;
    uint64_t size = 0;
    while (embi_hashmap_iter_next(&it, &addr, &size)) {
        ((embi_js_cell *)(uintptr_t)addr)->mark = 0;
    }
    return true;
}

/* The marks are clear: the marking starts from the roots, but not from the stack. That root pass is partial: the final
 * pause runs it again in full, so a root tracer may leave out what only that one needs (embi_js_tracer.partial). */
static void inc_start_marking(embi_js_runtime *rt)
{
    embi_js_heap *h = &rt->heap;
    h->clearing = false;
    /* The owners remembered before are old cells that may hold young ones: nothing for a major collection, and their
     * flags must go so that the barrier can remember them again. */
    clear_remembered(h);
    embi_js_tracer *t = embi_calloc(1, sizeof *t);
    t->heap = h;
    t->partial = true;
    mark_roots(rt, t);
    t->partial = false;
    h->inc = t;
}

/* Starts an incremental major collection: the sweep finishes, then steps clear the marks (no minor collection runs
 * meanwhile, and nothing marks), then steps mark. */
static void inc_begin(embi_js_runtime *rt)
{
    embi_js_heap *h = &rt->heap;
    note_alloc_rate(h, SDL_GetTicksNS());
    finish_sweep(h);
    h->marking = true;
    h->clearing = true;
    h->inc_ci = 0;
    h->inc_p = 0;
    h->inc_alloc = 0;
    h->inc_cleared = 0;
    h->inc_pages = 0;
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        h->inc_pages += h->chunks.data[ci]->npages;
    }
    /* The marking should be done when the mutator allocated what the last major collection marked, divided by the
     * pace (or the ratio, when that is higher); past twice that (and a few steps), the final pause finishes it. */
    size_t est = h->major_live > h->min_trigger ? h->major_live : h->min_trigger;
    double pace = h->inc_ratio > EMBI_JS_GC_INC_PACE ? h->inc_ratio : EMBI_JS_GC_INC_PACE;
    h->inc_target = (size_t)((double)est / pace) + h->inc_step;
    h->inc_limit = 2u * h->inc_target + 4u * h->inc_step;
    h->bytes_since_gc = 0;
    h->threshold = h->inc_step;
}

/* The share of `left` that is due after `alloc` more bytes of the `window - done` bytes still to go. */
static size_t paced(size_t left, size_t alloc, size_t done, size_t window)
{
    size_t rest = window > done + alloc ? window - done : alloc;
    return (size_t)((double)left * (double)alloc / (double)rest) + 1u;
}

/* One step. Returns true when the collection should finish now. A step does at least inc_ratio bytes of marking per byte
 * allocated, and more when the allocation runs ahead of the pace: the clearing should be done after a quarter of
 * inc_target bytes are allocated, the marking after inc_target (marking the estimate, what the last major marked). */
static bool inc_step(embi_js_runtime *rt)
{
    embi_js_heap *h = &rt->heap;
    size_t alloc = h->bytes_since_gc;
    size_t done = h->inc_alloc;
    h->inc_alloc += alloc;
    h->bytes_since_gc = 0;
    h->inc_steps++;
    if (h->inc_alloc >= h->inc_limit) {
        return true;
    }
    size_t base = alloc > 4u * h->inc_step ? 4u * h->inc_step : alloc;
    size_t work = (size_t)((double)base * h->inc_ratio) + 1u;
    h->in_gc = true;
    if (h->clearing) {
        /* clearing a page costs about what marking 2 KiB does */
        size_t pages = work / 2048u + 1u;
        size_t left = h->inc_pages > h->inc_cleared ? h->inc_pages - h->inc_cleared : 1u;
        size_t due = paced(left, alloc, done, h->inc_target / 4u);
        if (due > pages) {
            pages = due;
        }
        if (clear_some(h, pages > UINT32_MAX ? UINT32_MAX : (uint32_t)pages)) {
            inc_start_marking(rt);
        }
        h->in_gc = false;
        return false;
    }
    embi_js_tracer *t = h->inc;
    if (t->gray.len == 0) {
        h->in_gc = false;
        return true;
    }
    size_t est = h->major_live > h->min_trigger ? h->major_live : h->min_trigger;
    size_t left = est > t->marked_bytes ? est - t->marked_bytes : h->inc_step;
    size_t due = paced(left, alloc, done, h->inc_target);
    drain_some(t, due > work ? due : work);
    h->in_gc = false;
    return false;
}

static void inc_finish(embi_js_runtime *rt, uintptr_t lo)
{
    embi_js_heap *h = &rt->heap;
    h->in_gc = true;
    if (h->clearing) {
        (void)clear_some(h, UINT32_MAX);
        inc_start_marking(rt);
    }
    embi_js_tracer *t = h->inc;
    /* Stub cache entries name shapes, and an unmarked shape may be freed below: drop them all. */
    embi_js_stub_cache_clear(rt);
    scan_stack(rt, t, lo);
    t->fresh_atoms = true; /* the others were marked when the collection began */
    mark_roots(rt, t);
    trace_remembered(h, t);
    dedupe_ephemerons(t);
    mark_ephemerons(t);
    h->inc = nullptr;
    h->marking = false;
    h->inc_count++;
    end_collection(rt, t, true);
    embi_free(t, sizeof *t);
}

void embi_js_gc_forget(embi_js_runtime *rt, const void *data)
{
    embi_js_tracer *t = rt->heap.inc;
    if (t == nullptr) {
        return;
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < t->ephemerons.len; i++) {
        if (t->ephemerons.data[i].data != data) {
            t->ephemerons.data[w++] = t->ephemerons.data[i];
        }
    }
    t->ephemerons.len = w;
}

void embi_js_gc_set_incremental(embi_js_runtime *rt, size_t step_bytes, double ratio)
{
    embi_js_heap *h = &rt->heap;
    if (h->marking && step_bytes == 0) {
        embi_js_gc(rt);
    }
    h->inc_step = step_bytes;
    h->inc_ratio = ratio > 0.0 ? ratio : 1.0;
}

/* A generational heap collects minor until old growth reaches the major limit. Otherwise every
 * collection is major. While an incremental collection runs, a step or its end. lo bounds the conservative stack scan
 * (see collect_entry). */
static EMBI_NOINLINE void collect(embi_js_runtime *rt, int kind, uintptr_t lo)
{
    embi_js_heap *h = &rt->heap;
    if (h->marking) {
        if (kind == GC_STEP && !inc_step(rt)) {
            return;
        }
        inc_finish(rt, lo);
        return;
    }
    bool major = kind != GC_MINOR;
    note_alloc_rate(h, SDL_GetTicksNS());
    if (!h->generational) {
        major = true;
    }
    /* The previous sweep finishes first, except before a minor collection of a generational heap. Without generations
     * its marks are still set on the pages it has not reached; a major collection clears every mark, after which the
     * dead cells there could not be told from live ones. A minor collection keeps the queued pages: their survivors
     * carry their mark (sticky), their dead cells are reached by nothing but a stale stack word (dead_unswept), and the
     * pages are not young, so this collection does not queue them again. Their free cells are linked when they are
     * swept, as before. */
    if (major) {
        finish_sweep(h);
    }

    embi_js_tracer t = {.heap = h,
                        .gray = {nullptr, 0, 0},
                        .ephemerons = {nullptr, 0, 0},
                        .external = 0,
                        .marked_bytes = 0,
                        .minor = !major && !h->roots_full,
                        .fresh_atoms = !major && !h->roots_full,
                        .age = !major && h->aging};
    h->aging_now = t.age;
#ifdef EMBI_JS_GC_VERIFY
    t.seen = nullptr;
    t.owner = nullptr;
    t.field = 0;
#endif
    h->in_gc = true;

    if (major && h->generational) {
        clear_marks(h);
    }
    /* Stub cache entries name shapes, and an unmarked shape may be freed below: drop them all. */
    embi_js_stub_cache_clear(rt);
    scan_stack(rt, &t, lo);
    mark_roots(rt, &t);
    if (!major) {
        trace_remembered(h, &t);
    }
    mark_ephemerons(&t);
#ifdef EMBI_JS_GC_VERIFY
    if (!major) {
        verify_minor(rt, lo);
    }
#endif
    end_collection(rt, &t, major);
}

/* Collects for an allocation that found the budget spent. Minor or major, by the policy. */
static void collect_for_alloc(embi_js_runtime *rt)
{
    embi_js_heap *h = &rt->heap;
    if (h->safepoint_only) {
        return; /* embi_js_gc_safepoint runs it */
    }
    if (h->marking) {
        /* A compile hold keeps unrooted values on the side: no step and no final pause runs inside one. */
        if (h->gc_hold != 0) {
            return;
        }
        collect_entry(rt, GC_STEP);
        if (!h->marking) {
            embi_js_weakref_after_gc(rt);
        }
        return;
    }
    bool major = !h->generational || h->old_growth >= h->major_limit;
    /* The stress hook (but in its incremental variant) and budgets below one step keep collections whole: they ask for
     * a collection at that point. */
    bool inc = h->generational && h->inc_step != 0 &&
               (h->stress_every == 0 ? h->min_trigger >= h->inc_step : h->stress_inc);
    if (inc && h->stress_every != 0 && ++h->stress_n % 4u == 0) {
        major = true;
    }
    if (major && inc) {
        inc_begin(rt);
        return;
    }
    collect_entry(rt, major ? GC_MAJOR : GC_MINOR);
    /* Outside the collection, so the cleanup jobs of dead FinalizationRegistry targets may
     * allocate (jobs.h). */
    embi_js_weakref_after_gc(rt);
}

void embi_js_gc(embi_js_runtime *rt)
{
    if (rt->heap.in_gc) {
        return;
    }
    collect_entry(rt, GC_MAJOR);
    finish_sweep(&rt->heap);
    /* Outside the collection, so the cleanup jobs of dead FinalizationRegistry targets may
     * allocate (jobs.h). */
    embi_js_weakref_after_gc(rt);
}

int embi_js_gc_idle(embi_js_runtime *rt)
{
    embi_js_heap *h = &rt->heap;
    if (h->in_gc || h->gc_hold != 0 || h->stress_every != 0) {
        return 0;
    }
    if (h->marking) {
        embi_js_gc(rt); /* idle time finishes the incremental collection in progress */
        return 2;
    }
    if (h->bytes_since_gc == 0 && h->old_growth == 0) {
        return 0; /* nothing allocated since the last collection: also keeps tiny test thresholds from collecting each frame */
    }
    /* The collection the next allocations would make anyway once half its budget is spent: a major one when the old
     * generation has grown by half its limit (non-generational: when half the budget is allocated), else a minor one. */
    bool major = h->generational ? h->old_growth >= h->major_limit / 2u : h->bytes_since_gc >= h->threshold / 2u;
    if (major) {
        embi_js_gc(rt);
        return 2;
    }
    if (h->generational && h->bytes_since_gc >= h->threshold / 2u) {
        embi_js_gc_minor(rt);
        return 1;
    }
    return 0;
}

void embi_js_gc_set_safepoint_only(embi_js_runtime *rt, bool on)
{
    /* No step would finish an incremental collection in this mode. */
    if (on && rt->heap.marking) {
        embi_js_gc(rt);
    }
    rt->heap.safepoint_only = on;
}

bool embi_js_gc_safepoint(embi_js_runtime *rt)
{
    embi_js_heap *h = &rt->heap;
    if (!h->safepoint_only || rt->nest != 0 || h->in_gc || h->gc_hold != 0 || h->bytes_since_gc <= h->threshold) {
        return false;
    }
    collect_entry(rt, !h->generational || h->old_growth >= h->major_limit ? GC_MAJOR : GC_MINOR);
    embi_js_weakref_after_gc(rt);
    return true;
}

void embi_js_gc_minor(embi_js_runtime *rt)
{
    if (rt->heap.in_gc) {
        return;
    }
    collect_entry(rt, GC_MINOR);
    finish_sweep(&rt->heap);
    embi_js_weakref_after_gc(rt);
}

void embi_js_gc_set_generational(embi_js_runtime *rt, bool on)
{
    embi_js_heap *h = &rt->heap;
    EMBI_ASSERT(!h->in_gc);
    if (on) {
        if (!h->generational) {
            /* A non-generational collection leaves marks behind: survivors on the pages it has
             * not swept yet still carry mark 1, while swept survivors were cleared. Sticky marks
             * need every mark clear at this point, otherwise the stale ones look old and their
             * young children are freed by the next minor. Finishing the sweep clears the swept
             * survivors' marks and links their free cells; clear_marks covers the rest. */
            finish_sweep(h);
            clear_remembered(h);
            clear_marks(h);
            /* Every existing cell is young now: a minor sweeps only the young pages, and cells
             * that died before this point sit on pages that were full (so not young). Left
             * unswept they would survive as zombies pointing at children the first minor frees. */
            for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
                embi_js_chunk *c = h->chunks.data[ci];
                for (uint32_t p = 0; p < c->npages; p++) {
                    if (c->page_class[p] != EMBI_JS_NO_CLASS) {
                        page_set_young(h, c, p);
                    }
                }
            }
            h->generational = true;
            /* The marks are clear: the next collection marks every root, minor or not. */
            h->roots_full = true;
            embi_js_gc_retune(h);
        }
        embi_js_wb_heap = h;
        return;
    }
    /* Off: the sticky marks must go, because a non-generational sweep expects them clear. An incremental collection in
     * progress finishes first. */
    if (h->marking) {
        collect_entry(rt, GC_MAJOR);
    }
    finish_sweep(h);
    drop_aged(h);
    clear_remembered(h);
    clear_marks(h);
    h->generational = false;
    if (embi_js_wb_heap == h) {
        embi_js_wb_heap = nullptr;
    }
}

bool embi_js_tracer_minor(const embi_js_tracer *t)
{
    return t->minor;
}

bool embi_js_tracer_partial(const embi_js_tracer *t)
{
    return t->partial;
}

bool embi_js_tracer_verifying(const embi_js_tracer *t)
{
#ifdef EMBI_JS_GC_VERIFY
    return t->seen != nullptr;
#else
    (void)t;
    return false;
#endif
}

void embi_js_gc_set_stress(embi_js_runtime *rt, uint32_t every)
{
    /* Stress collections are whole: an incremental collection in progress finishes first. */
    if (every != 0 && rt->heap.marking) {
        embi_js_gc(rt);
    }
    rt->heap.stress_every = every;
    rt->heap.stress_left = every;
    rt->heap.stress_inc = false;
}

void embi_js_gc_set_stress_incremental(embi_js_runtime *rt, uint32_t every)
{
    rt->heap.stress_every = every;
    rt->heap.stress_left = every;
    rt->heap.stress_inc = every != 0;
    rt->heap.stress_n = 0;
}

bool embi_js_cell_dead(const embi_js_runtime *rt, const embi_js_cell *c)
{
    const embi_js_heap *h = &rt->heap;
    if (c->mark != 0 || h->unswept_total == 0) {
        return false;
    }
    const embi_js_chunk *ch = chunk_for(h, (uintptr_t)c);
    return ch != nullptr && ch->page_unswept[((uintptr_t)c - (uintptr_t)ch->base) >> EMBI_JS_PAGE_SHIFT] != 0 &&
           !aged_test(ch, (uintptr_t)c);
}

void embi_js_gc_set_aging(embi_js_runtime *rt, bool on)
{
    embi_js_heap *h = &rt->heap;
    EMBI_ASSERT(!h->in_gc);
    if (!on) {
        /* The aged cells become old: they keep their mark from here on, and the old cells that hold them must be
         * remembered, so a collection that is not minor makes them old the simple way. */
        if (h->aged.len != 0) {
            embi_js_gc(rt);
        }
    }
    h->aging = on;
}

bool embi_js_gc_cell_young(const embi_js_runtime *rt, const embi_js_cell *c)
{
    return c->mark == 0 && !embi_js_cell_dead(rt, c);
}

bool embi_js_gc_promotes(const embi_js_runtime *rt, const embi_js_cell *c)
{
    const embi_js_heap *h = &rt->heap;
    if (!h->aging_now) {
        return true;
    }
    const embi_js_chunk *ch = chunk_for(h, (uintptr_t)c);
    return ch == nullptr || aged_test(ch, (uintptr_t)c);
}

bool embi_js_gc_major_clearing(const embi_js_runtime *rt)
{
    return rt->heap.major_now;
}

/* Puts an old owner on the remembered set once: its trace runs in the next minor. */
static void wb_remember(embi_js_heap *h, embi_js_cell *owner)
{
    if ((owner->flags & EMBI_JS_FLAG_REMEMBERED) != 0) {
        return;
    }
    owner->flags = (uint16_t)(owner->flags | EMBI_JS_FLAG_REMEMBERED);
    embi_vec_push(&h->remembered, owner);
    if (h->remembered.len > h->remembered_peak) {
        h->remembered_peak = h->remembered.len;
    }
}

void embi_js_wb_slow(embi_js_heap *h, embi_js_cell *owner, uint64_t bits)
{
    if (owner == nullptr || owner->mark == 0 || !embi_js_is_cell(bits)) {
        return;
    }
    embi_js_cell *v = embi_js_ptr_decode(bits);
    if (v->mark != 0) {
        return;
    }
    wb_remember(h, owner);
}

void embi_js_wb_struct_slow(embi_js_heap *h, embi_js_cell *owner)
{
    if (owner == nullptr || owner->mark == 0) {
        return;
    }
    wb_remember(h, owner);
}

/* J5n2 diagnostic: the non-free cells by type after the sweep is finished (call it after
 * embi_js_gc). count[t] and bytes[t] (size-class bytes; large cells use their own size) are indexed
 * by cell type. Used by bench_js_suite (EMBER_CENSUS=1) to see what a workload leaves alive. */
void embi_js_gc_census(embi_js_heap *h, size_t count[EMBI_JS_CELL_TYPE_COUNT],
                       size_t bytes[EMBI_JS_CELL_TYPE_COUNT],
                       void (*visit)(const embi_js_cell *, void *), void *user)
{
    finish_sweep(h);
    for (uint32_t ci = 0; ci < h->chunks.len; ci++) {
        embi_js_chunk *c = h->chunks.data[ci];
        for (uint32_t p = 0; p < c->npages; p++) {
            uint8_t cls = c->page_class[p];
            if (cls == EMBI_JS_NO_CLASS) {
                continue;
            }
            size_t sz = g_class_size[cls];
            uint8_t *page = c->base + (size_t)p * EMBI_JS_PAGE_BYTES;
            for (size_t off = 0; off + sz <= EMBI_JS_PAGE_BYTES; off += sz) {
                const embi_js_cell *cell = (const embi_js_cell *)(page + off);
                if (cell->type != EMBI_JS_CELL_FREE && cell->type < EMBI_JS_CELL_TYPE_COUNT) {
                    count[cell->type]++;
                    bytes[cell->type] += sz;
                    if (visit) {
                        visit(cell, user);
                    }
                }
            }
        }
    }
    embi_hashmap_iter it = embi_hashmap_iter_begin(&h->large);
    uint64_t addr = 0;
    uint64_t size = 0;
    while (embi_hashmap_iter_next(&it, &addr, &size)) {
        const embi_js_cell *cell = (const embi_js_cell *)(uintptr_t)addr;
        if (cell->type < EMBI_JS_CELL_TYPE_COUNT) {
            count[cell->type]++;
            bytes[cell->type] += (size_t)size;
            if (visit) {
                visit(cell, user);
            }
        }
    }
}
