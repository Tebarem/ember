#include "emb_test.h"

#include "js/js.h"

/* Safepoint mode (heap.h, embi_js_gc_safepoint), the default on wasm: an allocation past the budget does not collect, and
 * the collection that is due runs at the next safepoint outside every engine entry. */

typedef struct sp_node {
    embi_js_cell hdr;
    embi_js_value next;
} sp_node;

static void sp_trace(embi_js_cell *c, embi_js_tracer *t)
{
    embi_js_mark_value(t, ((sp_node *)c)->next);
}

static embi_js_value sp_new(embi_js_runtime *rt, embi_js_value next)
{
    sp_node *n = (sp_node *)embi_js_alloc_cell(rt, sizeof *n, EMBI_JS_CELL_SHAPE);
    n->next = next;
    return embi_js_from_cell(n);
}

/* Unrooted nodes until the budget is overspent. */
static EMB_TEST_NOIPA void overspend(embi_js_runtime *rt)
{
    size_t want = rt->heap.threshold * 2u;
    while (rt->heap.bytes_since_gc < want) {
        (void)sp_new(rt, EMBI_JS_UNDEFINED);
    }
}

static EMB_TEST_NOIPA uint32_t rooted_chain(embi_js_runtime *rt, uint32_t count)
{
    embi_js_value head = EMBI_JS_UNDEFINED;
    for (uint32_t i = 0; i < count; i++) {
        head = sp_new(rt, head);
    }
    return embi_js_persistent_new(rt, head);
}

static uint32_t chain_length(embi_js_runtime *rt, uint32_t id)
{
    uint32_t len = 0;
    for (embi_js_value v = embi_js_persistent_get(rt, id); embi_js_is_cell(v); v = ((sp_node *)embi_js_as_cell(v))->next) {
        len++;
    }
    return len;
}

static embi_js_runtime *sp_runtime(void)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    embi_js_set_type_ops(rt, EMBI_JS_CELL_SHAPE, (embi_js_type_ops){sp_trace, nullptr});
    embi_js_gc(rt);
    embi_js_gc_set_safepoint_only(rt, true);
    return rt;
}

EMB_TEST(gc_safepoint_mode_collects_at_a_safepoint_and_not_in_an_allocation)
{
    embi_js_runtime *rt = sp_runtime();
    uint32_t id = rooted_chain(rt, 1000);
    size_t gc0 = rt->heap.gc_count;
    EMB_CHECK(!embi_js_gc_safepoint(rt)); /* the budget is not spent */
    overspend(rt);
    EMB_CHECK(rt->heap.gc_count == gc0);
    size_t live = rt->heap.live_bytes;

    embi_js_enter(rt);
    EMB_CHECK(!embi_js_gc_safepoint(rt)); /* a script could be running */
    embi_js_leave(rt);
    embi_js_gc_hold_begin(rt);
    EMB_CHECK(!embi_js_gc_safepoint(rt));
    embi_js_gc_hold_end(rt);
    EMB_CHECK(rt->heap.gc_count == gc0);

    EMB_CHECK(embi_js_gc_safepoint(rt));
    EMB_CHECK(rt->heap.gc_count == gc0 + 1u);
    EMB_CHECK(rt->heap.bytes_since_gc == 0);
    EMB_CHECK(!embi_js_gc_safepoint(rt));
    embi_js_gc(rt); /* finishes the sweep */
    EMB_CHECK(rt->heap.live_bytes < live / 2u);
    EMB_CHECK_EQ_INT((int)chain_length(rt, id), 1000);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_safepoint_mode_turns_major_and_never_stays_incremental)
{
    embi_js_runtime *rt = sp_runtime();
    uint32_t ids[64];
    int n = 0;
    size_t major0 = rt->heap.major_count;
    while (rt->heap.major_count == major0 && n < 64) {
        ids[n++] = rooted_chain(rt, 4000);
        overspend(rt);
        EMB_CHECK(embi_js_gc_safepoint(rt));
        EMB_CHECK(!rt->heap.marking);
    }
    EMB_CHECK(rt->heap.major_count > major0);
    for (int i = 0; i < n; i++) {
        EMB_CHECK_EQ_INT((int)chain_length(rt, ids[i]), 4000);
    }
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_safepoint_does_nothing_when_allocations_collect)
{
    embi_js_runtime *rt = sp_runtime();
    embi_js_gc_set_safepoint_only(rt, false);
    size_t gc0 = rt->heap.gc_count;
    size_t budget = rt->heap.threshold;
    for (size_t spent = 0; spent <= budget * 2u && rt->heap.gc_count == gc0 && !rt->heap.marking; spent += sizeof(sp_node)) {
        (void)sp_new(rt, EMBI_JS_UNDEFINED);
    }
    EMB_CHECK(rt->heap.gc_count > gc0 || rt->heap.marking);
    EMB_CHECK(!embi_js_gc_safepoint(rt));
    embi_js_runtime_free(rt);
}

EMB_TEST_MAIN()
