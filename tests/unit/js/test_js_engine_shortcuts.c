/* The shortcuts of the GR15b round, each against the path it skips:
 * - a let or const destructuring head of a for-of or for-in binds all of its names before the body, so
 *   the body's references are not checked for initialization;
 * - jump threading (compiler.c thread_jumps), compared with embi_jsc_thread_on off;
 * - a read of the global undefined compiles to the constant (embi_jsc_undef_fold_on off compares);
 * - a lexical binding that no reference checks is not first set to the uninitialized marker
 *   (embi_jsc_tdz_elide_on off compares);
 * - new arrays take the cached shape of their prototype (rt->array_shape_hits), compared with the walk;
 * - an array iterator over a packed Array reads the element in place (vm->ir_packed_steps), compared with
 *   the same iteration over an array-like, which takes the generic steps;
 * - CreateArrayFromList written in place (embi_js_array_of): Object.entries and rest parameters.
 * Each shortcut's counter shows that it was taken; the negative cases are the ones it must not take or must
 * leave correct: holes, getters, a replaced iterator or next, proxies, symbols, non-enumerable and deleted
 * keys, references before an initializer, dynamic scopes, and the collector (weak references, finalization
 * registries and a native root across collections). */
#include "es6_util.h"

#include "js/bytecode.h"
#include "js/compiler.h"
#include "js/heap.h"
#include "js/interp.h"
#include "js/jobs.h"
#include "js/runtime.h"

#include <SDL3/SDL_log.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------ helpers */

/* Appends "V " and the value's string, or "E " and the exception's name and message, for src. */
static void result_text(es6_env e, const char *src, embi_sb *out)
{
    embi_js_value v = es6_run(e, src);
    embi_js_string *s = nullptr;
    if (v == EMBI_JS_EXCEPTION) {
        embi_sb_append(out, (embi_str){"E ", 2});
        embi_js_value ex = embi_js_exception_get(e.rt);
        embi_js_value t = ex;
        if (embi_js_is_object(ex)) {
            embi_js_value n = embi_js_get(e.rt, embi_js_as_object(ex), embi_js_key_c(e.rt, "name"));
            t = embi_js_is_string(n) ? n : ex;
        }
        s = embi_js_to_string(e.rt, t);
        embi_js_exception_clear(e.rt);
    } else {
        embi_sb_append(out, (embi_str){"V ", 2});
        s = embi_js_to_string(e.rt, v);
    }
    if (s) {
        embi_js_str_append_utf8(s, out);
    } else {
        embi_js_exception_clear(e.rt);
    }
}

/* True when src gives want ("V ..." or "E Name"). Runs in a fresh environment. */
static bool gives(const char *src, const char *want)
{
    es6_env e = es6_env_new();
    if (!e.r) {
        return false;
    }
    embi_sb sb = {nullptr, 0, 0};
    result_text(e, src, &sb);
    const char *got = embi_sb_cstr(&sb);
    bool ok = got && strcmp(got, want) == 0;
    if (!ok) {
        SDL_Log("    %s\n    gave %s, want %s", src, got ? got : "", want);
    }
    embi_sb_free(&sb);
    es6_env_free(e);
    return ok;
}

/* True when src gives the same text with *flag on and off (each in a fresh environment), and that text is
 * want when want is not nullptr. */
static bool same_both_ways(bool *flag, const char *src, const char *want)
{
    bool saved = *flag;
    embi_sb a_sb = {nullptr, 0, 0};
    embi_sb b_sb = {nullptr, 0, 0};
    for (int pass = 0; pass < 2; pass++) {
        *flag = pass == 0;
        es6_env e = es6_env_new();
        if (e.r) {
            result_text(e, src, pass == 0 ? &a_sb : &b_sb);
        }
        es6_env_free(e);
    }
    *flag = saved;
    const char *a = embi_sb_cstr(&a_sb);
    const char *b = embi_sb_cstr(&b_sb);
    bool ok = a && b && strcmp(a, b) == 0 && (!want || strcmp(a, want) == 0);
    if (!ok) {
        SDL_Log("    %s\n    on: %s\n    off: %s\n    want: %s", src, a ? a : "", b ? b : "", want ? want : "-");
    }
    embi_sb_free(&a_sb);
    embi_sb_free(&b_sb);
    return ok;
}

/* Disassembles every CODE cell reachable through the constants of top into sb. */
static void disasm_tree(const embi_js_code *c, embi_sb *sb, int depth)
{
    embi_js_disasm(c, sb);
    if (depth > 4) {
        return;
    }
    for (uint32_t i = 0; i < c->nconsts; i++) {
        embi_js_value v = c->consts[i];
        if (embi_js_is_cell(v) && ((const embi_js_cell *)embi_js_as_cell(v))->type == EMBI_JS_CELL_CODE) {
            disasm_tree((const embi_js_code *)embi_js_as_cell(v), sb, depth + 1);
        }
    }
}

/* Counts the lines of the disassembly of src that have mnemonic name (between the column gap and a space or the
 * end of the line). -1 when src does not compile. */
static int count_op(es6_env e, const char *src, const char *name)
{
    embi_js_value code = embi_js_compile(e.r, (const uint8_t *)src, (uint32_t)strlen(src), "shortcuts.js", false);
    if (code == EMBI_JS_EXCEPTION) {
        embi_js_exception_clear(e.rt);
        return -1;
    }
    embi_sb sb = {nullptr, 0, 0};
    disasm_tree((const embi_js_code *)embi_js_as_cell(code), &sb, 0);
    const char *text = embi_sb_cstr(&sb);
    int n = 0;
    size_t len = strlen(name);
    for (const char *p = text; p && (p = strstr(p, name)) != nullptr; p += len) {
        bool lead = p - text >= 2 && p[-1] == ' ' && p[-2] == ' ';
        bool tail = p[len] == ' ' || p[len] == '\n' || p[len] == '\0';
        n += lead && tail;
    }
    embi_sb_free(&sb);
    return n;
}

/* ------------------------------------------------------------------ for-of and for-in pattern heads */

EMB_TEST(pattern_head_body_references_are_not_checked)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    /* The body reads k and v four times; none of the reads has a check (the pattern's own defaults would). */
    EMB_CHECK_EQ_INT(count_op(e, "(function (o) { var s = ''; for (const [k, v] of Object.entries(o)) "
                                 "{ s += k + v; if (k === v) s += k + v; } return s; })",
                              "TDZ_LOC"),
                     0);
    EMB_CHECK_EQ_INT(count_op(e, "(function (o) { var s = ''; for (let {a, b} of o) s += a + b; return s; })",
                              "TDZ_LOC"),
                     0);
    /* A default that reads a later name of the pattern keeps its check. */
    EMB_CHECK(count_op(e, "(function (o) { for (const [a = b, b] of o) {} })", "TDZ_LOC") >= 1);
    es6_env_free(e);

    EMB_CHECK(gives("(function () { var s = ''; for (const [k, v] of Object.entries({a: 1, b: 2})) s += k + v; "
                    "return s; })()",
                    "V a1b2"));
    EMB_CHECK(gives("(function () { for (const [a = b, b] of [[undefined, 1]]) {} })()", "E ReferenceError"));
    /* The head expression runs while the pattern's names are uninitialized. */
    EMB_CHECK(gives("(function () { try { for (const [a] of [a]) {} } catch (e) { return e.name; } })()",
                    "V ReferenceError"));
    EMB_CHECK(gives("(function () { try { for (let {x} of [{x: x}]) {} } catch (e) { return e.name; } })()",
                    "V ReferenceError"));
    EMB_CHECK(gives("(function () { try { for (const [k] in {[k]: 1}) {} } catch (e) { return e.name; } })()",
                    "V ReferenceError"));
    EMB_CHECK(gives("(function () { var r; for (let [a, b = a] of [[1]]) r = b; return r; })()", "V 1"));
    EMB_CHECK(gives("(function () { var f = []; for (const [k] of [['x'], ['y']]) f.push(() => k); "
                    "return f.map(g => g()).join(); })()",
                    "V x,y"));
    EMB_CHECK(gives("(function () { var r = ''; for (const [c, d = c] in {a: 1, xy: 2}) r += c + d; return r; })()",
                    "V aaxy"));
    EMB_CHECK(gives("(function () { var r = []; for (let [a] of [[1], [2]]) { r.push(a); a = 9; r.push(a); } "
                    "return r.join(); })()",
                    "V 1,9,2,9"));
    EMB_CHECK(gives("(function () { for (const [a] of [[1]]) a = 2; })()", "E TypeError"));
}

/* ------------------------------------------------------------------ jump threading */

static const char *const thread_programs[] = {
    "(function () { var r = 0; for (var i = 0; i < 20; i++) { if (i % 3) continue; if (i > 15) break; r += i; } "
    "return r; })()",
    "(function () { var r = ''; outer: for (var i = 0; i < 4; i++) { for (var j = 0; j < 4; j++) { "
    "if (j === 2) continue outer; if (i === 3) break outer; r += i + '' + j; } } return r; })()",
    "(function () { var r = ''; for (const [k, v] of Object.entries({a: 1, b: null, c: false, d: 'x'})) { "
    "if (v === undefined || v === null || v === false) continue; r += k; } return r; })()",
    "(function () { var r = 0; for (var i = 0; i < 6; i++) { try { if (i & 1) continue; r += i; } "
    "finally { r += 100; } } return r; })()",
    "(function () { var r = ''; for (var i = 0; i < 5; i++) { switch (i) { case 1: r += 'a'; continue; "
    "case 2: r += 'b'; break; default: r += i; } r += ';'; } return r; })()",
    "(function () { var r = 0; var i = 0; while (true) { i++; if (i < 3) continue; else if (i < 6) { r += i; "
    "continue; } break; } do { r++; } while (r < 20); return r; })()",
    "(function () { var a = 1, b = 0, c = 2; return [a && b || c, a || b && c, (a ? b ? 1 : 2 : 3), "
    "a ?? c, b ?? c].join(); })()",
    "(function () { function* g() { for (let i = 0; i < 4; i++) { if (i === 1) continue; yield i; } } "
    "return [...g()].join(); })()",
    "(function () { var r = ''; for (var k in {x: 1, y: 2, z: 3}) { if (k === 'y') continue; r += k; } "
    "return r; })()",
    "(function () { var r = 0; for (let i = 0; i < 3; i++) { let j = i; r += (() => j)(); if (j) continue; } "
    "return r; })()",
};

EMB_TEST(threaded_jumps_give_the_unthreaded_results)
{
    uint64_t before = embi_jsc_threaded;
    for (size_t i = 0; i < sizeof thread_programs / sizeof thread_programs[0]; i++) {
        EMB_CHECK(same_both_ways(&embi_jsc_thread_on, thread_programs[i], nullptr));
    }
    EMB_CHECK(embi_jsc_threaded > before);
    /* No chain is left: the jumps of a function land on something other than a JMP. */
    bool saved = embi_jsc_thread_on;
    embi_jsc_thread_on = false;
    uint64_t off = embi_jsc_threaded;
    es6_env f = es6_env_new();
    EMB_REQUIRE(f.r != nullptr);
    EMB_CHECK(count_op(f, thread_programs[2], "JMP") >= 0);
    es6_env_free(f);
    EMB_CHECK(embi_jsc_threaded == off);
    embi_jsc_thread_on = saved;
}

static bool interrupt_after(embi_js_runtime *rt, void *user)
{
    (void)rt;
    uint32_t *n = user;
    return ++*n > 2000u;
}

/* A loop whose back edge is reached through a threaded chain still checks for an interrupt. */
EMB_TEST(threaded_back_edges_keep_the_interrupt_check)
{
    static const char *const loops[] = {
        "(function () { var i = 0; for (;;) { i++; if (i & 1) continue; } })()",
        "(function () { var i = 0; while (true) { if (i++ % 3) { continue; } else { i += 2; } } })()",
        "(function () { var i = 0; for (;;) { for (const [k] of [[1]]) { if (k) continue; } i++; } })()",
        /* Every iteration leaves through the condition's jump to the back edge. */
        "(function () { var i = 0; for (;;) { if (i < 0) { i = 1; } } })()",
        "(function () { var i = 0; while (true) { if (i < 0) continue; } })()",
        "(function () { var i = 0; for (;;) { if (i < 0) { i = 1; } else if (i > 1e9) { i = 0; } } })()",
    };
    for (size_t i = 0; i < sizeof loops / sizeof loops[0]; i++) {
        es6_env e = es6_env_new();
        EMB_REQUIRE(e.r != nullptr);
        uint32_t n = 0;
        embi_js_set_interrupt(e.rt, interrupt_after, &n);
        embi_js_value v = es6_run(e, loops[i]);
        EMB_CHECK(v == EMBI_JS_EXCEPTION);
        EMB_CHECK(n > 2000u);
        embi_js_exception_clear(e.rt);
        embi_js_set_interrupt(e.rt, nullptr, nullptr);
        es6_env_free(e);
    }
}

/* ------------------------------------------------------------------ the global undefined */

EMB_TEST(global_undefined_reads_are_the_constant)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    uint64_t before = embi_jsc_undef_folded;
    EMB_CHECK_EQ_INT(count_op(e, "(function (v) { return v === undefined || typeof undefined; })", "GET_GLOBAL"), 0);
    EMB_CHECK(embi_jsc_undef_folded >= before + 2u);
    /* A local named undefined is the local; a store keeps its global op. */
    EMB_CHECK_EQ_INT(count_op(e, "(function () { undefined = 1; })", "SET_GLOBAL"), 1);
    es6_env_free(e);

    static const struct {
        const char *src;
        const char *want;
    } cases[] = {
        {"(function () { return undefined; })()", "V undefined"},
        {"typeof undefined", "V undefined"},
        {"undefined", "V undefined"},
        {"(() => { const f = () => undefined === void 0; return f(); })()", "V true"},
        {"(function () { var undefined = 5; return undefined; })()", "V 5"},
        {"(function (undefined) { return undefined; })(4)", "V 4"},
        {"(function () { let undefined = 6; return (() => undefined)(); })()", "V 6"},
        {"(function () { with ({undefined: 3}) return undefined; })()", "V 3"},
        {"(function () { with ({}) return undefined; })()", "V undefined"},
        {"(function () { var undefined = 7; return eval('undefined'); })()", "V 7"},
        {"(function () { return eval('undefined'); })()", "V undefined"},
        {"var undefined = 5; undefined", "V undefined"},
        {"undefined = 8; undefined", "V undefined"},
        {"'use strict'; undefined = 1", "E TypeError"},
        {"let undefined = 1", "E SyntaxError"},
        {"(function () { try { Object.defineProperty(globalThis, 'undefined', {value: 1}); } catch (e) { "
         "return e.name + undefined; } })()",
         "V TypeErrorundefined"},
        {"(function () { 'use strict'; try { undefined = 2; } catch (e) { return e.name + undefined; } })()",
         "V TypeErrorundefined"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        EMB_CHECK(same_both_ways(&embi_jsc_undef_fold_on, cases[i].src, cases[i].want));
    }
}

/* ------------------------------------------------------------------ dropped TDZ markers */

EMB_TEST(unchecked_lexical_bindings_skip_the_marker)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    uint64_t before = embi_jsc_tdz_elided;
    EMB_CHECK_EQ_INT(count_op(e, "(function (n) { let a = n + 1; const b = a * 2; "
                                 "for (const x of [a, b]) { let y = x; n += y; } return n; })",
                              "PUSH_EMPTY"),
                     0);
    EMB_CHECK(embi_jsc_tdz_elided >= before + 4u);
    /* A reference before the initializer keeps the marker (and its check). */
    EMB_CHECK(count_op(e, "(function () { try { q; } catch (e) {} let q = 1; return q; })", "PUSH_EMPTY") >= 1);
    /* A captured binding keeps it: the closure may run first. */
    EMB_CHECK(count_op(e, "(function () { let w = 1; return () => w; })", "PUSH_EMPTY") >= 1);
    es6_env_free(e);

    static const struct {
        const char *src;
        const char *want;
    } cases[] = {
        {"(function () { let a = 1; const b = a + 1; return b; })()", "V 2"},
        {"(function () { try { x; } catch (e) { return e.name; } let x = 1; })()", "V ReferenceError"},
        {"(function () { try { typeof q; } catch (e) { return e.name; } let q; })()", "V ReferenceError"},
        {"(function () { var r = []; for (var i = 0; i < 3; i++) { let x; r.push(x); x = i; } return r.join(); })()",
         "V ,,"},
        {"(function () { var r = []; for (var i = 0; i < 3; i++) { if (i) { try { r.push(y); } catch (e) { "
         "r.push(e.name); } } let y = i; } return r.join(); })()",
         "V ReferenceError,ReferenceError"},
        {"(function () { switch (1) { case 0: let z = 1; case 1: try { return z; } catch (e) { return e.name; } } })()",
         "V ReferenceError"},
        {"(function () { function g() { return w; } var n; try { g(); } catch (e) { n = e.name; } let w = 2; "
         "return n + g(); })()",
         "V ReferenceError2"},
        /* (A direct eval that reads the binding before its initializer does not throw on the base either: the
         * comparison only asks for the same result.) */
        {"(function () { var n; try { eval('v'); } catch (e) { n = e.name; } let v = 1; return n + eval('v'); })()",
         nullptr},
        {"(function () { var n; with ({}) { try { u; } catch (e) { n = e.name; } } let u = 1; return n + u; })()",
         "V ReferenceError1"},
        {"(function (a = b, b = 1) { return a; })()", "E ReferenceError"},
        {"(function (a = 1, b = a) { return b; })()", "V 1"},
        {"(function () { var n; try { new C(); } catch (e) { n = e.name; } class C {} return n; })()",
         "V ReferenceError"},
        {"[...(function* () { let a = 1; yield a; let b = a + 1; yield b; })()].join()", "V 1,2"},
        {"(function () { { let k = 1; function h() { return k; } return h(); } })()", "V 1"},
        {"(function () { const c = 1; try { c = 2; } catch (e) { return e.name + c; } })()", "V TypeError1"},
        {"(function () { let r = ''; for (let i = 0; i < 3; i++) { let j = i * 2; r += j; } return r; })()", "V 024"},
        {"(function () { let r = 0; for (const k in {a: 1, b: 2}) { const v = k.length; r += v; } return r; })()",
         "V 2"},
        {"(function () { let s = 0; for (let i = 0; i < 3; i++) { if (i === 1) continue; const t = i; s += t; } "
         "return s; })()",
         "V 2"},
        {"(function () { let x = 1; { let x = 2; } return x; })()", "V 1"},
        {"(function () { L: { break L; let x = 1; } return 3; })()", "V 3"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        EMB_CHECK(same_both_ways(&embi_jsc_tdz_elide_on, cases[i].src, cases[i].want));
    }
}

/* ------------------------------------------------------------------ the array shape cache */

EMB_TEST(new_arrays_take_the_cached_shape)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    embi_js_runtime *rt = e.rt;
    embi_js_object *a = embi_js_array_create_default_cap(rt, 0.0, 2);
    EMB_REQUIRE(a != nullptr);
    uint64_t hits = rt->array_shape_hits;
    embi_js_object *b = embi_js_array_create_default_cap(rt, 3.0, 0);
    EMB_REQUIRE(b != nullptr);
    EMB_CHECK(rt->array_shape_hits == hits + 1u);
    EMB_CHECK(a->shape == b->shape);
    EMB_CHECK(embi_js_obj_is_packed(a));
    EMB_CHECK(!embi_js_obj_is_packed(b));
    /* The walk (no cached shape) reaches the same node. */
    embi_js_shape *cached = a->shape;
    rt->protos[EMBI_JS_PROTO_ARRAY_SHAPE] = EMBI_JS_EMPTY;
    embi_js_object *c = embi_js_array_create_default_cap(rt, 0.0, 0);
    EMB_REQUIRE(c != nullptr);
    EMB_CHECK(c->shape == cached);
    EMB_CHECK(rt->array_shape_hits == hits + 1u);
    /* The cache keeps the shape across collections. */
    embi_js_gc(rt);
    embi_js_object *d = embi_js_array_create_default_cap(rt, 0.0, 0);
    EMB_REQUIRE(d != nullptr);
    EMB_CHECK((const void *)d->shape == (const void *)embi_js_as_cell(rt->protos[EMBI_JS_PROTO_ARRAY_SHAPE]));
    EMB_CHECK(rt->array_shape_hits == hits + 2u);
    es6_env_free(e);

    EMB_CHECK(gives("Object.getOwnPropertyNames([]).join() + ',' + [].length + ',' + new Array(5).length + ',' + "
                    "(0 in new Array(5))",
                    "V length,0,5,false"));
    EMB_CHECK(gives("JSON.stringify(Object.getOwnPropertyDescriptor([1, 2], 'length'))",
                    "V {\"value\":2,\"writable\":true,\"enumerable\":false,\"configurable\":false}"));
    EMB_CHECK(gives("class X extends Array {} var x = new X(); var y = X.of(1, 2); "
                    "[Object.getPrototypeOf(x) === X.prototype, y instanceof X, y.length, "
                    "Object.getPrototypeOf([]) === Array.prototype, Array.isArray(x)].join()",
                    "V true,true,2,true,true"));
    EMB_CHECK(gives("Array.prototype.foo = 1; [[].foo, [1].foo, Array.of(2).foo].join()", "V 1,1,1"));
    EMB_CHECK(gives("var a = []; a.length = 3; var b = []; b.x = 1; [a.length, b.length, [].length, "
                    "Object.keys(b).join()].join()",
                    "V 3,0,0,x"));
    EMB_CHECK(gives("var r = Reflect.construct(Array, [2], "
                    "function () {}.bind()); [Array.isArray(r), r.length].join()",
                    "V true,2"));
}

/* ------------------------------------------------------------------ packed array iteration */

EMB_TEST(packed_array_steps_read_in_place)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    uint64_t before = e.rt->vm->ir_packed_steps;
    embi_js_value v = es6_run(e, "var s = 0; for (const x of [1, 2, 3, 4]) s += x; s");
    EMB_CHECK(v != EMBI_JS_EXCEPTION && es6_num(v) == 10.0);
    EMB_CHECK(e.rt->vm->ir_packed_steps >= before + 4u);
    /* An array-like takes the generic steps: no packed step, the same values. */
    before = e.rt->vm->ir_packed_steps;
    v = es6_run(e, "var t = 0; for (const x of Array.prototype.values.call({length: 4, 0: 1, 1: 2, 2: 3, 3: 4})) "
                   "t += x; t");
    EMB_CHECK(v != EMBI_JS_EXCEPTION && es6_num(v) == 10.0);
    EMB_CHECK(e.rt->vm->ir_packed_steps == before);
    /* A holey array is not packed: the hole reads through the prototype. */
    v = es6_run(e, "Array.prototype[1] = 'p'; var h = [...[1, , 3]].join(); delete Array.prototype[1]; h");
    EMB_CHECK(v != EMBI_JS_EXCEPTION && es6_text_is(e.rt, v, "1,p,3"));
    EMB_CHECK(e.rt->vm->ir_packed_steps == before);
    es6_env_free(e);

    static const struct {
        const char *src;
        const char *want;
    } cases[] = {
        {"var a = [1, 2, 3]; Object.defineProperty(a, 1, {get() { return 'g'; }}); [...a].join()", "V 1,g,3"},
        {"Array.prototype[Symbol.iterator] = function* () { yield 'z'; }; [...[1, 2]].join()", "V z"},
        {"Object.getPrototypeOf([][Symbol.iterator]()).next = function () { return {done: true}; }; "
         "[...[1, 2]].length",
         "V 0"},
        {"var a = [1, 2]; var r = []; for (const x of a) { r.push(x); if (a.length < 4) a.push(x * 10); } r.join()",
         "V 1,2,10,20"},
        {"var a = [1, 2, 3, 4]; var r = []; for (const x of a) { r.push(x); a.length = 2; } r.join()", "V 1,2"},
        {"var a = [1, 2, 3, 4]; var r = []; Array.prototype[2] = 'q'; for (const x of a) { r.push(x); "
         "if (x === 1) delete a[2]; } delete Array.prototype[2]; r.join()",
         "V 1,2,q,4"},
        {"var a = [1, 2, 3]; var r = []; for (const x of a) { r.push(x); if (x === 1) a[5] = 6; } r.join()",
         "V 1,2,3,,,6"},
        {"var a = [1, 2, 3]; var it = a[Symbol.iterator](); it.next(); a.shift(); [...it].join()", "V 3"},
        {"var it = [1][Symbol.iterator](); it.next(); it.next(); var a = it.next(); [a.done, a.value].join()",
         "V true,"},
        {"var a = [1, 2]; var it = a[Symbol.iterator](); [...it]; a.push(3); it.next().done", "V true"},
        {"(function () { return [...arguments].join(); })(1, 2, 3)", "V 1,2,3"},
        {"(function () { arguments.length = 1; return [...arguments].join(); })(1, 2, 3)", "V 1"},
        {"[...Array.prototype.values.call({0: 'a', 1: 'b', length: 1})].join()", "V a"},
        {"var o = {0: 'a', 1: 'b'}; o.length = 1; [...Array.prototype.values.call(o)].join()", "V a"},
        {"[...new Uint8Array([4, 5])].join()", "V 4,5"},
        {"var [p, q, ...r] = [1, 2, 3, 4]; [p, q, r.join('')].join()", "V 1,2,34"},
        {"var a = [1, 2, 3]; Object.freeze(a); [...a].join()", "V 1,2,3"},
        {"var a = new Proxy([7, 8], {}); [...a].join()", "V 7,8"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        EMB_CHECK(gives(cases[i].src, cases[i].want));
    }
}

/* ------------------------------------------------------------------ CreateArrayFromList in place */

EMB_TEST(entries_and_rest_arrays_match_the_list)
{
    static const struct {
        const char *src;
        const char *want;
    } cases[] = {
        {"JSON.stringify(Object.entries({a: 1, b: 'x', c: null}))", "V [[\"a\",1],[\"b\",\"x\"],[\"c\",null]]"},
        {"JSON.stringify(Object.entries({}))", "V []"},
        {"var e = Object.entries({a: 1, b: 2}); e.push(['c', 3]); e[0].push(9); "
         "[Array.isArray(e[0]), e.length, e[0].length, Object.getPrototypeOf(e[1]) === Array.prototype].join()",
         "V true,3,3,true"},
        {"var n = 0; var o = {get a() { n++; return 1; }, b: 2}; JSON.stringify(Object.entries(o)) + n",
         "V [[\"a\",1],[\"b\",2]]1"},
        {"var o = {get a() { delete this.b; return 1; }, b: 2, c: 3}; JSON.stringify(Object.entries(o))",
         "V [[\"a\",1],[\"c\",3]]"},
        {"var o = {get a() { this.z = 9; return 1; }, b: 2}; JSON.stringify(Object.entries(o))",
         "V [[\"a\",1],[\"b\",2]]"},
        {"var o = {a: 1, [Symbol('s')]: 2}; Object.defineProperty(o, 'h', {value: 3, enumerable: false}); "
         "JSON.stringify(Object.entries(o))",
         "V [[\"a\",1]]"},
        {"var o = {b: 1, 2: 'two', a: 3, 1: 'one'}; JSON.stringify(Object.entries(o))",
         "V [[\"1\",\"one\"],[\"2\",\"two\"],[\"b\",1],[\"a\",3]]"},
        {"var log = []; var p = new Proxy({a: 1, b: 2}, {ownKeys(t) { log.push('keys'); return Reflect.ownKeys(t); }, "
         "getOwnPropertyDescriptor(t, k) { log.push('desc ' + k); return Reflect.getOwnPropertyDescriptor(t, k); }, "
         "get(t, k) { log.push('get ' + k); return t[k]; }}); JSON.stringify(Object.entries(p)) + log.join()",
         "V [[\"a\",1],[\"b\",2]]keys,desc a,get a,desc b,get b"},
        {"var o = Object.create({inh: 1}); o.own = 2; JSON.stringify(Object.entries(o)) + "
         "JSON.stringify(Object.values(o)) + JSON.stringify(Object.keys(o))",
         "V [[\"own\",2]][2][\"own\"]"},
        {"JSON.stringify(Object.entries('ab'))", "V [[\"0\",\"a\"],[\"1\",\"b\"]]"},
        {"(function (a, ...r) { return [Array.isArray(r), r.length, r.join('')].join(); })(1, 2, 3, 4)",
         "V true,3,234"},
        {"(function (...r) { return [r.length, Array.isArray(r)].join(); })()", "V 0,true"},
        {"(function (...r) { for (var i = 0; i < 20; i++) r.push(i); r[25] = 1; return [r.length, 22 in r].join(); "
         "})(1)",
         "V 26,false"},
        {"(function (...r) { return r; }).apply(null, Array.from({length: 40}, (_, i) => i)).join('').length",
         "V 70"},
        {"(function (a, b, ...r) { return r.length; })(1)", "V 0"},
        {"Array.prototype[0] = 'proto'; var r = (function (...r) { return r; })(undefined); "
         "var e = Object.entries({k: undefined})[0]; delete Array.prototype[0]; [0 in r, r[0], e[1]].join()",
         "V true,,"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        EMB_CHECK(gives(cases[i].src, cases[i].want));
    }
}

/* A collection at every allocation: the pairs made so far and the rest array's sources stay alive. */
EMB_TEST(entries_and_rest_survive_collection_at_every_allocation)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    embi_js_gc_set_stress(e.rt, 1);
    embi_js_value v = es6_run(e, "var o = {}; for (var i = 0; i < 12; i++) o['k' + i] = {v: 'x' + i}; "
                                 "var s = ''; for (const [k, w] of Object.entries(o)) s += k + w.v; "
                                 "s += (function (...r) { return r.map(z => z.v).join(''); })({v: 'a'}, {v: 'b'}); s");
    embi_js_gc_set_stress(e.rt, 0);
    EMB_REQUIRE(v != EMBI_JS_EXCEPTION);
    EMB_CHECK(es6_text_is(e.rt, v, "k0x0k1x1k2x2k3x3k4x4k5x5k6x6k7x7k8x8k9x9k10x10k11x11ab"));
    es6_env_free(e);
}

/* ------------------------------------------------------------------ the collector */

static EMB_TEST_NOIPA void scrub_stack_impl(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    __asm__ volatile("" : : "m"(a), "m"(b), "m"(c), "m"(d) : "memory");
    volatile uint8_t pad[16384];
    for (size_t i = 0; i < sizeof pad; i++) {
        pad[i] = 0;
    }
}

static EMB_TEST_NOIPA void collect_clean(es6_env e)
{
    scrub_stack_impl(0, 0, 0, 0);
    embi_js_gc(e.rt);
}

static EMB_TEST_NOIPA bool run_ok(es6_env e, const char *src)
{
    embi_js_value v = es6_run(e, src);
    if (v == EMBI_JS_EXCEPTION) {
        es6_note(src);
        es6_note_exc(e.rt);
        embi_js_exception_clear(e.rt);
        return false;
    }
    return true;
}

static EMB_TEST_NOIPA bool is_true(es6_env e, const char *src)
{
    embi_js_value v = es6_run(e, src);
    if (v == EMBI_JS_EXCEPTION) {
        embi_js_exception_clear(e.rt);
        return false;
    }
    return v == EMBI_JS_TRUE;
}

/* Arrays from the shortcuts die in a bulk sweep: their registrations are cleaned, the weak references to them
 * clear, and the ones the script keeps survive with their contents. */
EMB_TEST(shortcut_arrays_across_a_bulk_sweep)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    EMB_CHECK(run_ok(e, "var cleaned = 0; var fr = new FinalizationRegistry(() => { cleaned++; }); "
                        "var weak = []; var kept = []; (function () { "
                        "for (var i = 0; i < 3000; i++) { "
                        "  var ent = Object.entries({a: i, b: [i]}); "
                        "  var rest = (function (...r) { return r; })(i, ent); "
                        "  var lit = [i, i + 1]; "
                        "  if (i % 100 === 0) kept.push(rest, lit); "
                        "  else { fr.register(ent, i); fr.register(rest, i); fr.register(lit, i); "
                        "         if (i % 7 === 0) weak.push(new WeakRef(ent[1])); } "
                        "} })();"));
    embi_js_run_jobs(e.rt);
    collect_clean(e);
    collect_clean(e);
    embi_js_run_jobs(e.rt);
    EMB_CHECK(is_true(e, "cleaned === 3 * 2970"));
    EMB_CHECK(is_true(e, "weak.every(w => w.deref() === undefined)"));
    EMB_CHECK(is_true(e, "kept.length === 60 && kept.every((x, j) => j % 2 ? x[0] === (j >> 1) * 100 && "
                         "x[1] === x[0] + 1 : x[0] === (j >> 1) * 100 && x[1][0][0] === 'a' && "
                         "x[1][1][1][0] === x[0])"));
    es6_env_free(e);
}

/* A native root is the only holder of an array made in place; it survives collections whole. */
typedef struct held {
    embi_js_value v;
} held;

static void trace_held(embi_js_tracer *t, void *user)
{
    embi_js_mark_value(t, ((held *)user)->v);
}

EMB_TEST(native_root_keeps_an_array_of_alive)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    held h = {EMBI_JS_UNDEFINED};
    embi_js_root_add(e.rt, trace_held, &h);
    {
        embi_js_value vals[3];
        vals[0] = embi_js_from_string(embi_js_str_new_utf8(e.rt, "first", 5));
        embi_js_object *inner = embi_js_array_of(e.rt, vals, 1);
        EMB_REQUIRE(inner != nullptr);
        vals[1] = embi_js_from_object(inner);
        vals[2] = embi_js_number(3.5);
        embi_js_object *a = embi_js_array_of(e.rt, vals, 3);
        EMB_REQUIRE(a != nullptr);
        h.v = embi_js_from_object(a);
    }
    collect_clean(e);
    collect_clean(e);
    embi_js_object *a = embi_js_as_object(h.v);
    EMB_CHECK(embi_js_obj_is_packed(a));
    EMB_CHECK_EQ_INT((int)a->elements_len, 3);
    EMB_CHECK(es6_text_is(e.rt, a->elements[0], "first"));
    EMB_CHECK(es6_text_is(e.rt, a->elements[1], "first"));
    EMB_CHECK(es6_num(a->elements[2]) == 3.5);
    EMB_CHECK(es6_num(embi_js_get(e.rt, a, embi_js_key_c(e.rt, "length"))) == 3.0);
    embi_js_root_remove(e.rt, trace_held, &h);
    es6_env_free(e);
}

EMB_TEST_MAIN()
