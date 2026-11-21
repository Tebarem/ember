/* Arrays whose dense elements live in their own cell (EMBI_JS_OBJ_INLINE_ELEMS): the small arrays made with their size
 * known (Object.entries and its pairs, array literals, rest parameters, map, filter, flat, spread). Each case checks which
 * arrays got the storage, then that what script sees equals the same steps on arrays whose elements are a separate
 * allocation (made empty, then filled one push at a time), including growth past the cell, holes, the change to sparse
 * storage, shrinking, and collections in between (a collection at every allocation). */
#include "es6_util.h"

#include "js/heap.h"
#include "js/object.h"

/* Live bytes after a create/free cycle: lazily built process state is in place first. */
static size_t warm_base(void)
{
    es6_env w = es6_env_new();
    es6_env_free(w);
    return embi_mem_live();
}

static embi_js_object *global_obj(es6_env e, const char *name)
{
    embi_js_value v = embi_js_get(e.rt, e.r->global, embi_js_key_c(e.rt, name));
    return embi_js_is_object(v) ? embi_js_as_object(v) : nullptr;
}

/* Whether the array held by global name keeps its elements in its cell, and its dense capacity. */
static bool global_inline(es6_env e, const char *name, uint32_t *cap)
{
    embi_js_object *o = global_obj(e, name);
    if (!o) {
        return false;
    }
    *cap = o->elements ? (uint32_t)o->elements[-1] : 0;
    return (o->hdr.flags & EMBI_JS_OBJ_INLINE_ELEMS) != 0;
}

/* The script that builds the same results twice: with the built-ins (cell storage where the size is known) and by
 * hand from empty arrays (heap storage), then compares the two by their JSON text and by what Array.isArray, length and
 * `in` say about each index (a hole is not `in`). Running it gives -1. */
static const char *const k_same =
    "function slow(a) { var r = []; r.length = 0; for (var i = 0; i < a.length; i++) { if (i in a) r[i] = a[i]; else r.length = i + 1; } r.length = a.length; return r; }"
    "function same(x, y) {"
    "  if (Array.isArray(x) !== Array.isArray(y)) return false;"
    "  if (!Array.isArray(x)) return x === y || (x !== x && y !== y);"
    "  if (x.length !== y.length) return false;"
    "  for (var i = 0; i < x.length; i++) { if ((i in x) !== (i in y) || !same(x[i], y[i])) return false; }"
    "  return JSON.stringify(x) === JSON.stringify(y);"
    "}"
    "function rest(...r) { return r; }"
    "function cases() {"
    "  var o = {a: 1, b: 'two', c: [3]};"
    "  var out = [];"
    "  out.push([Object.entries(o), [slow(['a', 1]), slow(['b', 'two']), slow(['c', slow([3])])]]);"
    "  out.push([Object.keys(o), slow(['a', 'b', 'c'])]);"
    "  out.push([Object.values(o), slow([1, 'two', slow([3])])]);"
    "  out.push([[1, 2, 3], slow([1, 2, 3])]);"
    "  out.push([rest(4, 5), slow([4, 5])]);"
    "  out.push([rest(), slow([])]);"
    "  out.push([[1, [2, 3], [], [4]].flat(), slow([1, 2, 3, 4])]);"
    "  out.push([[1, 2, 3, 4].filter(function (v) { return v % 2; }), slow([1, 3])]);"
    "  out.push([[1, 2, 3].map(function (v) { return v * 2; }), slow([2, 4, 6])]);"
    "  out.push([[...'abc'], slow(['a', 'b', 'c'])]);"
    "  var g = [1, 2]; for (var i = 3; i <= 40; i++) g.push(i);"
    "  var h = []; for (var j = 1; j <= 40; j++) h.push(j);"
    "  out.push([g, h]);"
    "  var s = [1, 2, 3]; s[10] = 11;"
    "  var t = slow([1, 2, 3]); t[10] = 11;"
    "  out.push([s, t]);"
    "  var sp = [7, 8]; sp[5000000] = 9; sp.length = 5000001;"
    "  var tp = slow([7, 8]); tp[5000000] = 9;"
    "  out.push([sp, tp]);"
    "  var sh = [1, 2, 3, 4]; sh.length = 1; sh.push(5);"
    "  var th = slow([1, 2, 3, 4]); th.length = 1; th.push(5);"
    "  out.push([sh, th]);"
    "  var po = [1, 2, 3]; po.pop(); po.shift(); po.unshift(0, 0);"
    "  var to = slow([1, 2, 3]); to.pop(); to.shift(); to.unshift(0, 0);"
    "  out.push([po, to]);"
    "  var sl = [5, 1, 4]; sl.sort(); sl.reverse(); var tl = slow([5, 1, 4]); tl.sort(); tl.reverse();"
    "  out.push([sl, tl]);"
    "  var ho = [1, , 3]; out.push([ho, slow([1, , 3])]);"
    "  return out;"
    "}"
    "function check() { var c = cases(); for (var k = 0; k < c.length; k++) { if (!same(c[k][0], c[k][1])) return k; } return -1; }"
    "-1;";

EMB_TEST(js_array_inline_results_equal_heap_storage)
{
    size_t base = warm_base();
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_NUM(e, k_same, -1);
    E6_NUM(e, "check()", -1);
    es6_env_free(e);
    EMB_CHECK(embi_mem_live() == base);
}

/* The same with a collection at every allocation and at every eighth one, then with incremental collections stepped
 * every few allocations, so that cells holding their elements move through sweeps and are reused while the arrays made
 * from them are alive, and arrays are made and filled while a marking is under way. */
EMB_TEST(js_array_inline_results_equal_under_gc_stress)
{
    size_t base = warm_base();
    for (uint32_t mode = 0; mode < 3; mode++) {
        es6_env e = es6_env_new();
        EMB_REQUIRE(e.r != nullptr);
        E6_NUM(e, k_same, -1);
        if (mode == 2) {
            embi_js_gc_set_incremental(e.rt, 4096, 1.0);
            embi_js_gc_set_stress_incremental(e.rt, 13);
        } else {
            embi_js_gc_set_stress(e.rt, mode == 0 ? 1u : 8u);
        }
        E6_NUM(e, "var bad = -1; for (var n = 0; n < 4 && bad < 0; n++) bad = check(); bad", -1);
        embi_js_gc_set_stress(e.rt, 0);
        es6_env_free(e);
    }
    EMB_CHECK(embi_mem_live() == base);
}

/* Which arrays get the storage: the sizes known at creation, up to EMBI_JS_ARRAY_INLINE_MAX. */
EMB_TEST(js_array_inline_where_the_size_is_known)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_BOOL(e,
            "function rest(...r) { return r; }"
            "var en = Object.entries({a: 1, b: 2}); var pair = en[0]; var lit = [1, 2, 3]; var empty = [];"
            "var big = [1,2,3,4,5,6,7,8,9,10,11,12,13,14,15]; var rs = rest(1, 2); var mp = [1, 2].map(function (v) { return v; });"
            "var fl = [[1], 2].flat(); var keys = Object.keys({x: 1}); var made = new Array(); made.push(1);"
            "true",
            true);
    uint32_t cap = 0;
    EMB_CHECK(global_inline(e, "en", &cap) && cap == 2);
    EMB_CHECK(global_inline(e, "pair", &cap) && cap == 2);
    EMB_CHECK(global_inline(e, "lit", &cap) && cap == 3);
    EMB_CHECK(global_inline(e, "rs", &cap) && cap == 2);
    EMB_CHECK(global_inline(e, "mp", &cap) && cap == 2);
    EMB_CHECK(global_inline(e, "fl", &cap) && cap == 2);
    EMB_CHECK(global_inline(e, "keys", &cap) && cap == 1);
    EMB_CHECK(!global_inline(e, "empty", &cap) && cap == 0);
    EMB_CHECK(!global_inline(e, "big", &cap) && cap >= 15);
    EMB_CHECK(!global_inline(e, "made", &cap));
    /* Growth past the cell moves the elements out, and the values stay. */
    E6_BOOL(e, "lit.push(4); lit.join() === '1,2,3,4'", true);
    EMB_CHECK(!global_inline(e, "lit", &cap) && cap >= 4);
    /* A change to sparse storage drops the block without freeing it. */
    E6_BOOL(e, "pair[100000000] = 1; pair.length === 100000001 && pair[0] === 'a' && pair[1] === 1", true);
    EMB_CHECK(!global_inline(e, "pair", &cap) && cap == 0);
    es6_env_free(e);
}

/* The live bytes outside the cell heap's chunks (the chunk records themselves are under 128 bytes each). */
static size_t live_outside_chunks(embi_js_runtime *rt, uint32_t *nchunks)
{
    size_t chunks = 0;
    *nchunks = rt->heap.chunks.len;
    for (uint32_t i = 0; i < rt->heap.chunks.len; i++) {
        uintptr_t base = 0;
        uint32_t npages = 0;
        uint32_t pooled = 0;
        embi_js_heap_chunk_info(&rt->heap, i, &base, &npages, &pooled);
        chunks += ((size_t)npages + 1u) * EMBI_JS_PAGE_BYTES;
    }
    return embi_mem_live() - chunks;
}

/* Small arrays made with their size known need no allocation of their own: a thousand Object.entries results (four
 * arrays each) kept alive add cells to the heap's chunks and almost nothing outside them. Separate blocks would add
 * 4000 allocations of 32 to 40 bytes (about 150 KB). */
EMB_TEST(js_array_inline_needs_no_external_storage)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_BOOL(e, "var keep = []; var o = {a: 1, b: 2, c: 3}; for (var i = 0; i < 1000; i++) keep.push(null); keep.length = 0; true",
            true);
    embi_js_gc(e.rt);
    uint32_t n0 = 0;
    uint32_t n1 = 0;
    size_t out0 = live_outside_chunks(e.rt, &n0);
    /* The collector's tally of the storage outside the cells (live_after_gc counts the marked cells and that tally). */
    size_t ext0 = e.rt->heap.live_after_gc - e.rt->heap.live_bytes;
    E6_BOOL(e, "for (var i = 0; i < 1000; i++) keep.push(Object.entries(o)); keep.length === 1000 && keep[999][2][1] === 3", true);
    embi_js_gc(e.rt);
    size_t out1 = live_outside_chunks(e.rt, &n1);
    size_t ext1 = e.rt->heap.live_after_gc - e.rt->heap.live_bytes;
    EMB_CHECK(out1 < out0 + 16u * 1024u + (size_t)(n1 - n0) * 128u);
    EMB_CHECK(ext1 < ext0 + 16u * 1024u);
    E6_BOOL(e, "keep = null; true", true);
    es6_env_free(e);
}

EMB_TEST_MAIN()
