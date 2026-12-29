#include "emb_test.h"

#include "js/js.h"

#include <string.h>

/* Incremental major collections, the paced sweep that minor collections carry over, and the fresh-atom list. The
 * incremental tests keep a model of the heap's contents in C and check the heap against it after random edits made
 * while collections clear, mark and finish; the edits move trees from untraced places into traced ones, the case the
 * write barrier has to catch. */

typedef struct inc_node {
    embi_js_cell hdr;
    embi_js_value next;
    embi_js_value payload;
} inc_node;

static size_t g_allocated;
static size_t g_finalized;

static void inc_trace(embi_js_cell *c, embi_js_tracer *t)
{
    inc_node *n = (inc_node *)c;
    embi_js_mark_value(t, n->next);
    embi_js_mark_value(t, n->payload);
}

static void inc_finalize(embi_js_cell *c)
{
    (void)c;
    g_finalized++;
}

static void install_type(embi_js_runtime *rt)
{
    embi_js_set_type_ops(rt, EMBI_JS_CELL_SHAPE, (embi_js_type_ops){inc_trace, inc_finalize});
}

static embi_js_value node_new(embi_js_runtime *rt, size_t bytes, embi_js_value next, embi_js_value payload)
{
    inc_node *n = (inc_node *)embi_js_alloc_cell(rt, bytes, EMBI_JS_CELL_SHAPE);
    g_allocated++;
    n->next = next;
    n->payload = payload;
    return embi_js_from_cell(n);
}

static inc_node *as_node(embi_js_value v)
{
    return (inc_node *)embi_js_as_cell(v);
}

static EMB_TEST_NOIPA void scrub_impl(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    __asm__ volatile("" : : "m"(a), "m"(b), "m"(c), "m"(d) : "memory");
    volatile uint8_t pad[16384];
    for (size_t i = 0; i < sizeof pad; i++) {
        pad[i] = 0;
    }
}

#define scrub() scrub_impl(0, 0, 0, 0)

/* ------------------------------------------------------------------ the model */

/* Enough slots that the trees alive at a minor collection, promoted there and replaced soon after, make the old
 * generation grow: majors come often. */
enum { SLOTS = 1024, TREE = 3 };

typedef struct model {
    embi_js_runtime *rt;
    uint32_t root;          /* persistent: the first slot node; the slots are a chain */
    inc_node *slots[SLOTS]; /* the slot nodes (they stay alive, and cells do not move) */
    int32_t expect[SLOTS];  /* the first payload of the tree each slot holds */
    int32_t next_value;
    uint32_t rng;
} model;

static uint32_t rnd(model *m)
{
    m->rng = m->rng * 1664525u + 1013904223u;
    return m->rng >> 8;
}

static inc_node *slot_at(model *m, uint32_t i)
{
    return m->slots[i];
}

/* A chain of TREE nodes holding first, first + 1, ... */
static embi_js_value tree_new(model *m, int32_t first)
{
    embi_js_value head = EMBI_JS_UNDEFINED;
    for (int32_t k = TREE - 1; k >= 0; k--) {
        head = node_new(m->rt, sizeof(inc_node), head, embi_js_from_int32(first + k));
    }
    return head;
}

static void model_init(model *m, embi_js_runtime *rt, uint32_t seed)
{
    memset(m, 0, sizeof *m);
    m->rt = rt;
    m->rng = seed;
    embi_js_value head = EMBI_JS_UNDEFINED;
    for (uint32_t i = 0; i < SLOTS; i++) {
        head = node_new(rt, sizeof(inc_node), head, EMBI_JS_UNDEFINED);
    }
    m->root = embi_js_persistent_new(rt, head);
    for (uint32_t i = 0; i < SLOTS; i++) {
        m->slots[i] = as_node(head);
        head = as_node(head)->next;
    }
    for (uint32_t i = 0; i < SLOTS; i++) {
        int32_t v = m->next_value;
        m->next_value += TREE;
        embi_js_value t = tree_new(m, v);
        inc_node *s = slot_at(m, i);
        s->payload = t;
        EMBI_JS_WB(s, t);
        m->expect[i] = v;
    }
}

static bool model_check(model *m)
{
    embi_js_value chain = embi_js_persistent_get(m->rt, m->root);
    for (uint32_t i = 0; i < SLOTS; i++) {
        if (embi_js_as_cell(chain) != &m->slots[i]->hdr) {
            return false;
        }
        chain = m->slots[i]->next;
        embi_js_value v = slot_at(m, i)->payload;
        for (int32_t k = 0; k < TREE; k++) {
            if (!embi_js_is_cell(v) || embi_js_as_cell(v)->type != EMBI_JS_CELL_SHAPE) {
                return false;
            }
            inc_node *n = as_node(v);
            if (embi_js_as_int32(n->payload) != m->expect[i] + k) {
                return false;
            }
            v = n->next;
        }
        if (!embi_js_is_undefined(v)) {
            return false;
        }
    }
    return true;
}

/* One random edit: a new tree into a slot (the old one becomes garbage), or two slots exchange their trees (a tree that
 * the marking may not have reached moves into a slot it already traced, and the other way). */
static void model_edit(model *m)
{
    uint32_t i = rnd(m) % SLOTS;
    if (rnd(m) % 3u == 0) {
        uint32_t j = rnd(m) % SLOTS;
        inc_node *a = slot_at(m, i);
        inc_node *b = slot_at(m, j);
        embi_js_value ta = a->payload;
        embi_js_value tb = b->payload;
        a->payload = tb;
        EMBI_JS_WB(a, tb);
        b->payload = ta;
        EMBI_JS_WB(b, ta);
        int32_t e = m->expect[i];
        m->expect[i] = m->expect[j];
        m->expect[j] = e;
        return;
    }
    int32_t v = m->next_value;
    m->next_value += TREE;
    embi_js_value t = tree_new(m, v);
    inc_node *s = slot_at(m, i);
    s->payload = t;
    EMBI_JS_WB(s, t);
    m->expect[i] = v;
}

/* Cells live in the model: the slots and their trees. */
static size_t model_live(void)
{
    return SLOTS + (size_t)SLOTS * TREE;
}

enum { RUN_DEFAULT, RUN_TINY_BUDGETS, RUN_STRESS };

/* RUN_TINY_BUDGETS: budgets of n steps. RUN_STRESS: the incremental stress hook every n allocations. */
static EMB_TEST_NOIPA void random_body(uint32_t seed, int mode, uint32_t n, size_t step)
{
    g_allocated = g_finalized = 0;
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, step, 1.0);
    if (mode == RUN_DEFAULT) {
        /* Aging keeps most of the model's short-lived cells from being made old, and so from starting majors: without
         * it every minor promotes, and the old growth starts the incremental collections under test. The tiny budgets
         * and the stress hook start them with aging on. */
        embi_js_gc_set_aging(rt, false);
    }
    if (mode == RUN_TINY_BUDGETS) {
        embi_js_set_gc_params(rt, n * step, 1.25);
    } else if (mode == RUN_STRESS) {
        embi_js_gc_set_stress_incremental(rt, n);
    }
    static model m;
    model_init(&m, rt, seed);
    bool ok = true;
    bool paced = true;
    size_t clearing_seen = 0;
    size_t marking_seen = 0;
    size_t finished = rt->heap.inc_count;
    for (uint32_t it = 0; it < (mode == RUN_STRESS ? 30000u : 120000u) && ok; it++) {
        model_edit(&m);
        clearing_seen += rt->heap.marking && rt->heap.clearing;
        marking_seen += rt->heap.marking && !rt->heap.clearing;
        if (rt->heap.inc_count != finished) {
            finished = rt->heap.inc_count;
            /* The pacing ends the marking about when inc_target bytes were allocated, well before the hard limit. */
            paced = paced && rt->heap.inc_alloc <= rt->heap.inc_target + 2u * step + 4096u;
        }
        if (it % 509u == 0) {
            ok = model_check(&m);
        }
    }
    EMB_CHECK(ok);
    if (mode == RUN_DEFAULT) {
        EMB_CHECK(paced);
    }
    embi_js_gc_set_stress(rt, 0);
    EMB_CHECK(model_check(&m));
    /* The run went through incremental collections, edited the heap while they cleared and while they marked. */
    EMB_CHECK(rt->heap.inc_count >= 2u);
    EMB_CHECK(clearing_seen > 0u);
    EMB_CHECK(marking_seen > 0u);
    embi_js_set_gc_params(rt, EMBI_JS_GC_FLOOR_BYTES, EMBI_JS_GC_FACTOR_MAX);
    scrub();
    embi_js_gc(rt);
    embi_js_gc(rt);
    EMB_CHECK(model_check(&m));
    /* Everything outside the model was reclaimed but for a few cells a stale stack word may hold. */
    size_t live = g_allocated - g_finalized;
    EMB_CHECK(live >= model_live());
    EMB_CHECK(live <= model_live() + 64u);
    embi_js_persistent_free(rt, m.root);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_incremental_random_edits_keep_the_model)
{
    scrub();
    random_body(1u, RUN_DEFAULT, 0u, 4096u);
    random_body(7u, RUN_DEFAULT, 0u, 16384u);
    scrub();
}

EMB_TEST(gc_incremental_random_edits_with_tiny_budgets)
{
    scrub();
    random_body(3u, RUN_TINY_BUDGETS, 4u, 1024u);
    random_body(11u, RUN_TINY_BUDGETS, 1u, 512u);
    scrub();
}

/* The incremental stress hook: a step at every allocation (or every few), and an incremental collection started at every
 * fourth stress collection, so the barrier, the partial root pass and the final pause run under stress. */
EMB_TEST(gc_incremental_random_edits_under_the_stress_hook)
{
    scrub();
    random_body(13u, RUN_STRESS, 1u, 256u);
    random_body(17u, RUN_STRESS, 7u, 256u);
    scrub();
}

/* The incremental mode gives the same survivors as stop-the-world collections. */
static EMB_TEST_NOIPA size_t survivors(uint32_t seed, size_t step)
{
    g_allocated = g_finalized = 0;
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, step, 1.0);
    embi_js_gc_set_aging(rt, false); /* every minor promotes: the old growth starts the majors (see random_body) */
    static model m;
    model_init(&m, rt, seed);
    for (uint32_t it = 0; it < 40000u; it++) {
        model_edit(&m);
    }
    EMB_CHECK(model_check(&m));
    EMB_CHECK(step == 0 ? rt->heap.inc_count == 0u : rt->heap.inc_count >= 1u);
    scrub();
    embi_js_gc(rt);
    embi_js_gc(rt);
    size_t live = g_allocated - g_finalized;
    embi_js_persistent_free(rt, m.root);
    embi_js_runtime_free(rt);
    return live;
}

EMB_TEST(gc_incremental_matches_stop_the_world)
{
    scrub();
    size_t a = survivors(5u, 0u);
    scrub();
    size_t b = survivors(5u, 2048u);
    EMB_CHECK(a >= model_live() && a <= model_live() + 64u);
    EMB_CHECK(b >= model_live() && b <= model_live() + 64u);
    scrub();
}

/* ------------------------------------------------------------------ explicit collections meanwhile */

/* Edits until the incremental collection is in the wanted phase (clearing or marking). */
static bool run_until(model *m, bool clearing)
{
    for (uint32_t it = 0; it < 200000u; it++) {
        model_edit(m);
        if (m->rt->heap.marking && m->rt->heap.clearing == clearing) {
            return true;
        }
    }
    return false;
}

static EMB_TEST_NOIPA void interrupt_body(void)
{
    g_allocated = g_finalized = 0;
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, 2048u, 1.0);
    static model m;
    model_init(&m, rt, 21u);

    /* A minor collection asked for while the marks are being cleared finishes the collection instead. */
    EMB_CHECK(run_until(&m, true));
    size_t majors = rt->heap.major_count;
    embi_js_gc_minor(rt);
    EMB_CHECK(!rt->heap.marking);
    EMB_CHECK(rt->heap.major_count == majors + 1u);
    EMB_CHECK(model_check(&m));

    /* So does a major one while it marks. */
    EMB_CHECK(run_until(&m, false));
    embi_js_gc(rt);
    EMB_CHECK(!rt->heap.marking);
    EMB_CHECK(model_check(&m));

    /* Idle time finishes it. */
    EMB_CHECK(run_until(&m, false));
    EMB_CHECK(embi_js_gc_idle(rt) == 2);
    EMB_CHECK(!rt->heap.marking);
    EMB_CHECK(model_check(&m));

    /* Turning the incremental mode off finishes it. */
    EMB_CHECK(run_until(&m, false));
    embi_js_gc_set_incremental(rt, 0, 1.0);
    EMB_CHECK(!rt->heap.marking);
    EMB_CHECK(model_check(&m));
    embi_js_gc_set_incremental(rt, 2048u, 1.0);

    /* Turning generations off finishes it, and clears every mark. */
    EMB_CHECK(run_until(&m, true));
    embi_js_gc_set_generational(rt, false);
    EMB_CHECK(!rt->heap.marking);
    EMB_CHECK(model_check(&m));
    for (uint32_t it = 0; it < 20000u; it++) {
        model_edit(&m);
    }
    EMB_CHECK(model_check(&m));
    EMB_CHECK(!rt->heap.marking);

    embi_js_persistent_free(rt, m.root);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_incremental_finishes_when_asked_meanwhile)
{
    scrub();
    interrupt_body();
    scrub();
}

/* The plain stress hook switched on while an incremental collection runs finishes it: its collections are whole. */
static EMB_TEST_NOIPA void stress_on_body(void)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, 2048u, 1.0);
    static model m;
    model_init(&m, rt, 41u);
    EMB_CHECK(run_until(&m, false));
    size_t count = rt->heap.inc_count;
    embi_js_gc_set_stress(rt, 5);
    EMB_CHECK(!rt->heap.marking);
    EMB_CHECK(rt->heap.inc_count == count + 1u);
    for (uint32_t it = 0; it < 3000u; it++) {
        model_edit(&m);
    }
    EMB_CHECK(!rt->heap.marking);
    embi_js_gc_set_stress(rt, 0);
    EMB_CHECK(model_check(&m));
    embi_js_persistent_free(rt, m.root);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_stress_hook_finishes_the_incremental_collection_in_progress)
{
    scrub();
    stress_on_body();
    scrub();
}

/* No step and no final pause inside a compile hold, whatever the step size. */
static EMB_TEST_NOIPA void hold_body(void)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, 256u, 1.0);
    static model m;
    model_init(&m, rt, 43u);
    EMB_CHECK(run_until(&m, false));
    size_t steps = rt->heap.inc_steps;
    size_t count = rt->heap.inc_count;
    embi_js_gc_hold_begin(rt);
    for (uint32_t it = 0; it < 2000u; it++) {
        model_edit(&m);
    }
    EMB_CHECK(rt->heap.inc_steps == steps);
    EMB_CHECK(rt->heap.inc_count == count);
    EMB_CHECK(rt->heap.marking);
    embi_js_gc_hold_end(rt);
    for (uint32_t it = 0; it < 20000u && rt->heap.inc_count == count; it++) {
        model_edit(&m);
    }
    EMB_CHECK(rt->heap.inc_count == count + 1u);
    EMB_CHECK(model_check(&m));
    embi_js_persistent_free(rt, m.root);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_incremental_steps_wait_for_the_compile_hold)
{
    scrub();
    hold_body();
    scrub();
}

/* Script under the incremental stress hook gives what it gives without it. */
static const char k_script[] =
    "var out = [], keep = new WeakMap(), m = new Map();"
    "function mk(i) { var o = { i: i, s: 'v' + i, a: [i, i * 2], f: function () { return o.i; } }; return o; }"
    "var live = []; for (var i = 0; i < 400; i++) { var o = mk(i); live.push(o); keep.set(o, { back: o, n: i });"
    "  m.set('k' + i, [o, 'x'.repeat(i % 7)]); if (i % 3 == 0) live[(i * 7) % live.length] = mk(-i); }"
    "for (var o of live) out.push(o.f() + ':' + (keep.get(o) ? keep.get(o).n : 'none') + ':' + o.a.join('.'));"
    "for (var k = 0; k < 400; k += 37) out.push(m.get('k' + k)[0].s + m.get('k' + k)[1]);"
    "var s = ''; for (var j = 0; j < 300; j++) s += String.fromCharCode(97 + j % 26);"
    "out.push(s.length, JSON.stringify({a: [1, {b: 'c'}]})); out.join(',')";

static EMB_TEST_NOIPA void script_run(uint32_t every, char *res, size_t cap)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    embi_js_realm *r = embi_js_realm_new(rt);
    embi_js_gc_set_incremental(rt, 512u, 1.0);
    if (every) {
        embi_js_gc_set_stress_incremental(rt, every);
    }
    embi_js_value v = embi_js_eval(r, k_script, sizeof k_script - 1, "s.js", 0);
    size_t incs = rt->heap.inc_count;
    embi_js_gc_set_stress(rt, 0);
    res[0] = 0;
    if (v == EMBI_JS_EXCEPTION || !embi_js_is_string(v)) {
        embi_js_exception_clear(rt);
        SDL_strlcpy(res, "threw", cap);
    } else {
        embi_sb sb = {0};
        embi_js_str_append_utf8(embi_js_as_string(v), &sb);
        SDL_strlcpy(res, embi_sb_cstr(&sb), cap);
        embi_sb_free(&sb);
    }
    if (every) {
        EMB_CHECK(incs >= 2u);
    }
    embi_js_realm_free(r);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_incremental_stress_keeps_script_results)
{
    static char want[1 << 16], got[1 << 16];
    script_run(0, want, sizeof want);
    EMB_CHECK(SDL_strcmp(want, "threw") != 0);
    script_run(1, got, sizeof got);
    EMB_CHECK(SDL_strcmp(want, got) == 0);
    script_run(13, got, sizeof got);
    EMB_CHECK(SDL_strcmp(want, got) == 0);
}

/* ------------------------------------------------------------------ fresh atoms */

static EMB_TEST_NOIPA embi_js_string *intern_text(embi_js_runtime *rt, uint32_t i)
{
    char buf[32];
    int n = SDL_snprintf(buf, sizeof buf, "fresh-atom-%u", (unsigned)i);
    return embi_js_atom_intern_utf8(rt, buf, (size_t)n);
}

static EMB_TEST_NOIPA void atoms_body(void)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc(rt);
    /* Atoms interned between minor collections: a minor marks only the fresh ones, and must mark them all. */
    enum { N = 650 };
    static embi_js_string *got[N];
    for (uint32_t i = 0; i < N; i++) {
        got[i] = intern_text(rt, i);
        if (i % 100u == 99u) {
            for (uint32_t k = 0; k < 2000u; k++) {
                (void)node_new(rt, sizeof(inc_node), EMBI_JS_UNDEFINED, EMBI_JS_UNDEFINED);
            }
            embi_js_gc_minor(rt);
        }
    }
    EMB_CHECK(rt->atoms.fresh.len == 50u);
    for (uint32_t r = 0; r < 3u; r++) {
        for (uint32_t k = 0; k < 20000u; k++) {
            (void)node_new(rt, 64u + (k % 5u) * 16u, EMBI_JS_UNDEFINED, EMBI_JS_UNDEFINED);
        }
        embi_js_gc_minor(rt);
    }
    EMB_CHECK(rt->atoms.fresh.len == 0u);
    bool same = true;
    for (uint32_t i = 0; i < N; i++) {
        same = same && intern_text(rt, i) == got[i] && got[i]->hdr.type == EMBI_JS_CELL_STRING;
    }
    EMB_CHECK(same);
    embi_js_gc(rt);
    for (uint32_t i = 0; i < N; i++) {
        same = same && intern_text(rt, i) == got[i];
    }
    EMB_CHECK(same);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_minor_marks_the_atoms_interned_since_the_last_collection)
{
    scrub();
    atoms_body();
    scrub();
}

/* ------------------------------------------------------------------ carried-over sweep */

#define HIDE 0x5a5a5a5a5a5a5a5aull

/* A cell of its own size class, unreachable as soon as this returns; only a disguised address is kept. */
static EMB_TEST_NOIPA uintptr_t hidden_garbage(embi_js_runtime *rt)
{
    embi_js_value v = node_new(rt, 512u, EMBI_JS_UNDEFINED, embi_js_from_int32(5));
    return (uintptr_t)embi_js_as_cell(v) ^ (uintptr_t)HIDE;
}

static EMB_TEST_NOIPA void small_allocs(embi_js_runtime *rt, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        (void)node_new(rt, sizeof(inc_node), EMBI_JS_UNDEFINED, EMBI_JS_UNDEFINED);
    }
}

/* True while the disguised cell is one a collection found dead and its page waits for the sweep. */
static EMB_TEST_NOIPA bool hidden_dead_unswept(embi_js_runtime *rt, uintptr_t hidden)
{
    return embi_js_cell_dead(rt, (const embi_js_cell *)(hidden ^ (uintptr_t)HIDE));
}

/* Puts the dead cell's address back on the stack while an allocation runs a minor collection. */
static EMB_TEST_NOIPA uint8_t stale_word_minor(embi_js_runtime *rt, uintptr_t hidden)
{
    volatile uintptr_t word = hidden ^ (uintptr_t)HIDE;
    small_allocs(rt, 3);
    embi_js_cell *c = (embi_js_cell *)word;
    return c->type == EMBI_JS_CELL_FREE ? 0 : c->mark;
}

static EMB_TEST_NOIPA void stale_body(void)
{
    g_allocated = g_finalized = 0;
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, 0, 1.0);
    embi_js_gc(rt);
    embi_js_gc_set_stress(rt, 3);
    uintptr_t hidden = hidden_garbage(rt); /* allocation 1 */
    /* The frame hidden_garbage leaves below this one can still hold the cell's address (an unoptimized build keeps its
     * locals in stack slots, and the next call's frame may not overwrite them), and the minor collection below scans
     * that stack: it would find the cell live and promote it, and the case under test would never arise. */
    scrub();
    small_allocs(rt, 1); /* 2: its size class takes a page, and the walk over the pages leaves the cell's address (the start
                          * of its page) on the stack */
    scrub();
    small_allocs(rt, 1); /* 3: a minor collection finds it dead and queues its page */
    scrub();
    EMB_CHECK(rt->heap.unswept_total > 0u);
    EMB_CHECK(hidden_dead_unswept(rt, hidden));
    scrub();
    /* The next minor collection keeps the queued pages; a stack word naming the dead cell must not bring it back. */
    size_t minors = rt->heap.minor_count;
    EMB_CHECK(stale_word_minor(rt, hidden) == 0);
    EMB_CHECK(rt->heap.minor_count == minors + 1u);
    embi_js_gc_set_stress(rt, 0);
    scrub();
    embi_js_gc(rt);
    EMB_CHECK(g_allocated - g_finalized <= 8u); /* but for what a stale register may hold */
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_minor_does_not_revive_dead_cells_of_unswept_pages)
{
    scrub();
    stale_body();
    scrub();
}

/* The pages a collection queues are swept while the mutator allocates: a quarter of the budget later, none is left.
 * Halfway through each cycle a page's worth of cells goes to each of a few size classes that are not used otherwise
 * (well within the cycle, so the next one starts with the budget unspent), so their pages are young at the collection
 * and queued, and no allocation of their class sweeps them in the next. The sweep is spread over that quarter: at an
 * eighth of the budget, some are still queued. */
static EMB_TEST_NOIPA void paced_body(void)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, 0, 1.0);
    embi_js_gc(rt);
    size_t count = rt->heap.gc_count;
    size_t seen = count - 1u;
    size_t drained = count - 1u;
    uint32_t checked = 0;
    bool ok = true;
    bool spread = false;
    for (uint32_t k = 0; k < 2000000u && rt->heap.gc_count < count + 6u; k++) {
        (void)node_new(rt, sizeof(inc_node), EMBI_JS_UNDEFINED, EMBI_JS_UNDEFINED);
        const size_t t = rt->heap.threshold;
        const size_t b = rt->heap.bytes_since_gc;
        /* a refill of the class allocated here comes at least once a page */
        if (rt->heap.gc_count > count + 1u && rt->heap.gc_count != drained && b >= t / 4u + EMBI_JS_PAGE_BYTES) {
            drained = rt->heap.gc_count;
            ok = ok && rt->heap.unswept_total == 0u;
            checked++;
        }
        if (rt->heap.gc_count != seen && b >= t / 2u) {
            seen = rt->heap.gc_count;
            for (uint32_t c = 96u; c <= 480u; c += 64u) {
                for (uint32_t i = 0; i <= EMBI_JS_PAGE_BYTES / c; i++) {
                    (void)node_new(rt, c, EMBI_JS_UNDEFINED, EMBI_JS_UNDEFINED);
                }
            }
        }
        if (rt->heap.gc_count > count + 1u && b >= t / 8u + EMBI_JS_PAGE_BYTES &&
            b < t / 8u + 2u * EMBI_JS_PAGE_BYTES) {
            spread = spread || rt->heap.unswept_total != 0u;
        }
    }
    EMB_CHECK(ok);
    EMB_CHECK(spread);
    EMB_CHECK(checked > 0u);
    EMB_CHECK(rt->heap.gc_count >= count + 6u);
    embi_js_runtime_free(rt);
}

/* After a minor collection, an allocation sweeps the queued pages of its class until one gives it a free cell. A page
 * that held only garbage gives the cell, and stays with the class rather than go back to the pool: the allocation does
 * not sweep on through the other garbage pages, which the pace takes later. Here the window's first pages of a class
 * are full of live cells and its last ones (the first the queue gives) are garbage: the first allocation after the
 * collection sweeps one page, and the rest of that page's cells wait on the class's free list. */
static EMB_TEST_NOIPA void one_page_body(void)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, 0, 1.0);
    embi_js_gc(rt);
    const size_t b = 96u;
    const uint32_t cls = rt->heap.class_of[(b + 15u) / 16u];
    const uint32_t per_page = (uint32_t)(EMBI_JS_PAGE_BYTES / b);
    embi_js_value head = EMBI_JS_UNDEFINED;
    for (uint32_t i = 0; i < 3u * per_page || rt->heap.free_lists[cls] != nullptr; i++) {
        head = node_new(rt, b, head, EMBI_JS_UNDEFINED);
    }
    uint32_t id = embi_js_persistent_new(rt, head);
    for (uint32_t i = 0; i < 4u * per_page; i++) {
        (void)node_new(rt, b, EMBI_JS_UNDEFINED, EMBI_JS_UNDEFINED);
    }
    const size_t count = rt->heap.gc_count;
    const size_t majors = rt->heap.major_count;
    /* a minor collection at the next allocation (of another class), which leaves the queues to the lazy sweep */
    embi_js_gc_set_stress(rt, 1);
    (void)node_new(rt, 32u, EMBI_JS_UNDEFINED, EMBI_JS_UNDEFINED);
    embi_js_gc_set_stress(rt, 0);
    EMB_CHECK(rt->heap.gc_count == count + 1u && rt->heap.major_count == majors);
    const uint32_t queued = rt->heap.unswept[cls].len;
    EMB_CHECK(queued >= 7u);
    const size_t pooled = rt->heap.free_pages.len;
    (void)node_new(rt, b, EMBI_JS_UNDEFINED, EMBI_JS_UNDEFINED);
    EMB_CHECK_EQ_INT((int)(queued - rt->heap.unswept[cls].len), 1);
    EMB_CHECK(rt->heap.free_pages.len == pooled);
    EMB_CHECK(rt->heap.free_lists[cls] != nullptr);
    embi_js_persistent_free(rt, id);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_allocation_after_a_minor_sweeps_one_garbage_page)
{
    scrub();
    one_page_body();
    scrub();
}

/* Atoms interned while an incremental collection clears or marks: the final pause marks them (the fresh list). */
static EMB_TEST_NOIPA void inc_atoms_body(void)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    install_type(rt);
    embi_js_gc_set_generational(rt, true);
    embi_js_gc_set_incremental(rt, 2048u, 1.0);
    embi_js_gc_set_aging(rt, false); /* every minor promotes: the old growth starts the majors (see random_body) */
    static model m;
    model_init(&m, rt, 33u);
    enum { N = 400 };
    static embi_js_string *got[N];
    uint32_t n = 0;
    size_t finished = rt->heap.inc_count;
    for (uint32_t it = 0; it < 400000u && n < N; it++) {
        model_edit(&m);
        if (rt->heap.marking && it % 7u == 0) {
            got[n] = intern_text(rt, 100000u + n);
            n++;
        }
    }
    EMB_CHECK(n == N);
    for (uint32_t it = 0; it < 60000u; it++) {
        model_edit(&m);
    }
    EMB_CHECK(rt->heap.inc_count >= finished + 2u);
    bool same = true;
    for (uint32_t i = 0; i < N; i++) {
        same = same && got[i]->hdr.type == EMBI_JS_CELL_STRING && intern_text(rt, 100000u + i) == got[i];
    }
    EMB_CHECK(same);
    EMB_CHECK(model_check(&m));
    embi_js_persistent_free(rt, m.root);
    embi_js_runtime_free(rt);
}

EMB_TEST(gc_incremental_keeps_atoms_interned_meanwhile)
{
    scrub();
    inc_atoms_body();
    scrub();
}

EMB_TEST(gc_paced_sweep_drains_by_a_quarter_of_the_budget)
{
    scrub();
    paced_body();
    scrub();
}

EMB_TEST_MAIN()
