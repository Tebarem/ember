/* The pool of fast iterator records (interp.c IR_POOL): for-of loops and array patterns over unmodified arrays and
 * strings, and the spread of an array literal, give their record back when they are done with it, and the next one takes
 * it instead of allocating. The results must be those of fresh records in every way a loop can end, with loops nested,
 * suspended in generators and async functions, and across collections (which empty the pool). */
#include "es6_util.h"
#include "js/heap.h"
#include "js/interp.h"
#include "js/jobs.h"
#include "js/runtime.h"

static uint64_t reused(es6_env e)
{
    return e.rt->vm->ir_reused;
}

static uint32_t pooled(es6_env e)
{
    return e.rt->vm->nir_pool;
}

/* A loop run again and again takes the record the last run gave back. */
EMB_TEST(iter_pool_loop_reuses_records)
{
    size_t mem0 = embi_mem_live();
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_NUM(e, "function sum(a) { let s = 0; for (const x of a) s += x; return s; } sum([1, 2, 3])", 6);
    uint64_t r0 = reused(e);
    E6_NUM(e, "var t = 0; for (let i = 0; i < 100; i++) t += sum([i, 1]); t", 5050);
    EMB_CHECK(reused(e) - r0 >= 99u);
    EMB_CHECK(pooled(e) >= 1u);
    /* strings too */
    r0 = reused(e);
    E6_TEXT(e, "var o = ''; for (let i = 0; i < 3; i++) for (const ch of 'ab') o += ch; o", "ababab");
    EMB_CHECK(reused(e) - r0 >= 2u);
    es6_env_free(e);
    EMB_CHECK(embi_mem_live() == mem0);
}

/* Array patterns, the pairs of Object.entries, a rest element and the spread of an array literal. */
EMB_TEST(iter_pool_patterns_and_spread)
{
    size_t mem0 = embi_mem_live();
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    uint64_t r0 = reused(e);
    E6_TEXT(e, "var out = []; for (let i = 0; i < 20; i++) { for (const [k, v] of Object.entries({ a: i, b: i + 1 }))"
               " out.push(k + v); } out.slice(-2).join()", "a19,b20");
    EMB_CHECK(reused(e) - r0 >= 40u);
    E6_NUM(e, "var [p, q, ...rest] = [1, 2, 3, 4]; p * 1000 + q * 100 + rest.length * 10 + rest[1]", 1224);
    E6_NUM(e, "var [d1 = 5, d2 = 6] = [undefined]; d1 * 10 + d2", 56);
    E6_TEXT(e, "var sp = []; for (let i = 0; i < 5; i++) sp = [...sp, ...[i], ...'x']; sp.join('')", "0x1x2x3x4x");
    /* a pattern whose default runs a loop of its own while the pattern's record is in use */
    E6_NUM(e, "function dflt() { let s = 0; for (const y of [1, 2]) s += y; return s; }"
              "var [m = dflt(), n = dflt()] = [undefined, 7]; m * 10 + n", 37);
    /* a pattern that closes its record before the end gives it back too */
    r0 = reused(e);
    E6_NUM(e, "var acc2 = 0; for (let i = 0; i < 50; i++) { var [p1, p2] = [i, 1, 2]; acc2 += p1 + p2; } acc2", 1275);
    EMB_CHECK(reused(e) - r0 >= 45u);
    /* nested patterns */
    E6_NUM(e, "var [[a1, a2], [b1]] = [[1, 2], [3]]; a1 + a2 * 10 + b1 * 100", 321);
    es6_env_free(e);
    EMB_CHECK(embi_mem_live() == mem0);
}

/* Every way out of a loop: the end, break, continue to an outer label, return and throw. The records of the loops still
 * running are never taken by another loop. */
EMB_TEST(iter_pool_loop_exits)
{
    size_t mem0 = embi_mem_live();
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_NUM(e, "var acc = 0; for (const a of [1, 2, 3]) { for (const b of [10, 20]) { for (const c of [100]) acc += a * b * c; } } acc",
           18000);
    /* a loop left by break or return gives its record back as well */
    uint64_t r0 = reused(e);
    E6_NUM(e, "var z = 0; for (let k = 0; k < 40; k++) { for (const v of [1, 2, 3, 4]) { if (v === 3) break; z += v; } } z", 120);
    EMB_CHECK(reused(e) - r0 >= 39u);
    E6_NUM(e, "var w = 0; outer: for (const i of [1, 2, 3]) { for (const j of [1, 2]) { if (j === 2) continue outer; w += i; } } w",
           6);
    E6_NUM(e, "function find(a, x) { for (const v of a) { if (v === x) return v * 2; } return -1; }"
              "var f = 0; for (let k = 0; k < 40; k++) f += find([1, 2, 3], 2); f", 160);
    E6_NUM(e, "var caught = 0; for (let k = 0; k < 5; k++) { try { for (const v of [1, 2]) { if (v === 2) throw k; } }"
              " catch (x) { caught += x; } } caught", 10);
    E6_NUM(e, "var fin = 0; function g2() { for (const v of [1, 2]) { try { return v; } finally { fin++; } } } g2() + g2() + fin",
           4);
    /* the body changes the array: the record follows the array's length, as a fresh one does */
    E6_NUM(e, "var grow = [1, 2]; var seen = 0; for (const v of grow) { seen++; if (grow.length < 5) grow.push(v); } seen", 5);
    es6_env_free(e);
    EMB_CHECK(embi_mem_live() == mem0);
}

/* A generator suspended inside a loop keeps its record (it is not given back), while other loops run and take records
 * from the pool; an async function suspended at an await the same. */
EMB_TEST(iter_pool_suspended_loops)
{
    size_t mem0 = embi_mem_live();
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_TEXT(e, "function* gen(a) { for (const x of a) yield x; }"
               "var g1 = gen([1, 2, 3]), g2 = gen(['a', 'b']); var s = '';"
               "s += g1.next().value; for (const y of [7, 8]) s += y; s += g2.next().value;"
               "for (const y of 'pq') s += y; s += g1.next().value + g2.next().value + g1.next().value;"
               "s += g1.next().done + ',' + g2.next().done; s",
           "178apq2b3true,true");
    E6_TEXT(e, "function* gen2(a) { for (const x of a) { try { yield x; } finally { } } }"
               "var g3 = gen2([5, 6]); var t = '' + g3.next().value; t += g3.return(9).value; for (const y of [1]) t += y;"
               "t += g3.next().done; t",
           "591true");
    E6_NUM(e, "var log = 0; async function af(a) { for (const x of a) { await null; log = log * 10 + x; } }"
              "af([1, 2, 3]); af([4, 5]); for (const z of [9]) log += 0; log", 0);
    embi_js_run_jobs(e.rt);
    E6_NUM(e, "log", 14253);
    es6_env_free(e);
    EMB_CHECK(embi_mem_live() == mem0);
}

/* Records the loops do not own are never pooled: iterators of the protocol, and a loop over an array whose iteration a
 * script changed. */
EMB_TEST(iter_pool_protocol_not_pooled)
{
    size_t mem0 = embi_mem_live();
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_NUM(e, "var it = { [Symbol.iterator]() { let i = 0; return { next() { return { value: i, done: i++ > 2 }; } }; } };"
              "var s = 0; for (const v of it) s += v; s", 3);
    uint64_t r0 = reused(e);
    uint32_t p0 = pooled(e);
    E6_NUM(e, "var s2 = 0; for (let k = 0; k < 10; k++) for (const v of it) s2 += v; s2", 30);
    EMB_CHECK(reused(e) == r0);
    EMB_CHECK(pooled(e) == p0);
    E6_NUM(e, "var m = new Map([[1, 2]]); var s3 = 0; for (let k = 0; k < 4; k++) for (const [a, b] of m) s3 += a + b; s3", 12);
    es6_env_free(e);
    EMB_CHECK(embi_mem_live() == mem0);
}

/* A collection empties the pool: the records in it are garbage like any other. */
EMB_TEST(iter_pool_collection_empties_pool)
{
    size_t mem0 = embi_mem_live();
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_NUM(e, "var s = 0; for (const a of [1, 2]) for (const b of [3, 4]) s += a * b; s", 21);
    EMB_CHECK(pooled(e) >= 2u);
    embi_js_gc(e.rt);
    EMB_CHECK(pooled(e) == 0u);
    embi_js_gc_minor(e.rt);
    EMB_CHECK(pooled(e) == 0u);
    E6_NUM(e, "var s4 = 0; for (const a of [1, 2]) s4 += a; s4", 3);
    EMB_CHECK(pooled(e) >= 1u);
    embi_js_gc_minor(e.rt);
    EMB_CHECK(pooled(e) == 0u);
    es6_env_free(e);
    EMB_CHECK(embi_mem_live() == mem0);
}

/* The same loops with a collection at every allocation, and with incremental majors at every step. */
EMB_TEST(iter_pool_gc_stress)
{
    size_t mem0 = embi_mem_live();
    for (int mode = 0; mode < 2; mode++) {
        es6_env e = es6_env_new();
        EMB_REQUIRE(e.r != nullptr);
        if (mode == 0) {
            embi_js_gc_set_stress(e.rt, 1);
        } else {
            embi_js_gc_set_generational(e.rt, true);
            embi_js_gc_set_stress_incremental(e.rt, 1);
        }
        E6_TEXT(e, "function el(tag, props = {}, ...kids) { const out = [tag]; for (const [k, v] of Object.entries(props))"
                   " out.push(k + '=' + v); for (const c of kids.flat()) out.push(c); return out.join(' '); }"
                   "var r = ''; for (let i = 0; i < 30; i++) r = el('div', { a: i, b: 'x' }, ['p', i], 'q'); r",
               "div a=29 b=x p 29 q");
        E6_TEXT(e, "function* g(a) { for (const x of a) yield [...'ab', x]; } var o = []; for (const v of g([1, 2]))"
                   " { const [c1, , c3] = v; o.push(c1 + c3); } o.join()",
               "a1,a2");
        embi_js_gc_set_stress(e.rt, 0);
        embi_js_gc_set_stress_incremental(e.rt, 0);
        es6_env_free(e);
    }
    EMB_CHECK(embi_mem_live() == mem0);
}

EMB_TEST_MAIN()
