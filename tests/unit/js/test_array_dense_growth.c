#include "emb_test.h"

#include "js/js.h"

#include <SDL3/SDL_timer.h>
#include <string.h>

typedef struct env {
    embi_js_runtime *rt;
    embi_js_realm *r;
} env;

static env env_new(void)
{
    env e;
    e.rt = embi_js_runtime_new();
    e.r = e.rt ? embi_js_realm_new(e.rt) : nullptr;
    return e;
}

static void env_free(env e)
{
    embi_js_realm_free(e.r);
    embi_js_runtime_free(e.rt);
}

/* Runs src and returns the object it evaluates to, or nullptr. */
static embi_js_object *obj_of(env e, const char *src)
{
    embi_js_value v = embi_js_eval(e.r, src, strlen(src), "test.js", 0);
    if (v == EMBI_JS_EXCEPTION) {
        embi_js_exception_clear(e.rt);
        return nullptr;
    }
    return embi_js_is_object(v) ? embi_js_as_object(v) : nullptr;
}

static double num_of(env e, const char *src)
{
    embi_js_value v = embi_js_eval(e.r, src, strlen(src), "test.js", 0);
    if (v == EMBI_JS_EXCEPTION) {
        embi_js_exception_clear(e.rt);
        return -1.0;
    }
    return embi_js_is_number(v) ? embi_js_as_double(v) : -1.0;
}

/* The doubling pattern of test262 S15.4_A1.1_T10 (values at indices 2^n - 2) must not allocate slots up to
 * the last index. 24 doublings keep a regression to a 128 MB block instead of the test's 16 GiB. */
EMB_TEST(doubling_gap_writes_go_sparse)
{
    env e = env_new();
    EMB_REQUIRE(e.r != nullptr);
    embi_js_object *x = obj_of(e, "(function () { var x = [], k = 1;"
                                  "for (var i = 0; i < 24; i++) { k = k * 2; x[k - 2] = k; } return x; })()");
    EMB_REQUIRE(x != nullptr);
    EMB_CHECK(embi_js_obj_sparse(x) != nullptr);
    EMB_CHECK_EQ_INT(x->elements_len, 0);
    EMB_CHECK(num_of(e, "(function () { var x = [], k = 1;"
                        "for (var i = 0; i < 24; i++) { k = k * 2; x[k - 2] = k; }"
                        "return x.length === 16777215 && x[16777214] === 16777216 && x[2] === 4 &&"
                        "x[1] === undefined && !(1 in x) && Object.keys(x).length === 24 ? 1 : 0; })()") == 1.0);
    env_free(e);
}

/* A nearly empty array that writes far past a large block turns sparse, whatever its capacity. */
EMB_TEST(gap_write_past_a_mostly_empty_block_goes_sparse)
{
    env e = env_new();
    EMB_REQUIRE(e.r != nullptr);
    embi_js_object *x = obj_of(e, "(function () { var x = []; for (var i = 0; i < 2000; i++) { x[i] = i; }"
                                  "x[3900] = 1; x[7800] = 2; x[15600] = 3; return x; })()");
    EMB_REQUIRE(x != nullptr);
    EMB_CHECK(embi_js_obj_sparse(x) != nullptr);
    EMB_CHECK(num_of(e, "(function () { var x = []; for (var i = 0; i < 2000; i++) { x[i] = i; }"
                        "x[3900] = 1; x[7800] = 2; x[15600] = 3;"
                        "return x.length === 15601 && x[1999] === 1999 && x[7800] === 2 ? 1 : 0; })()") == 1.0);
    env_free(e);
}

/* A large every-other-index fill stays dense and does not take quadratic time. */
EMB_TEST(every_other_index_fill_is_dense_and_linear)
{
    env e = env_new();
    EMB_REQUIRE(e.r != nullptr);
    uint64_t t0 = SDL_GetTicksNS();
    embi_js_object *x = obj_of(e, "(function () { var x = []; for (var i = 0; i < 400000; i += 2) { x[i] = i; } return x; })()");
    uint64_t dt = SDL_GetTicksNS() - t0;
    EMB_REQUIRE(x != nullptr);
    EMB_CHECK(embi_js_obj_sparse(x) == nullptr);
    EMB_CHECK_EQ_INT(x->elements_len, 399999);
    EMB_CHECK(!embi_js_obj_is_packed(x));
    EMB_CHECK(dt < 5000ull * 1000000ull);
    /* A stride of 3 (a third full) stays dense as well. */
    embi_js_object *z = obj_of(e, "(function () { var z = []; for (var i = 0; i < 300000; i += 3) { z[i] = i; } return z; })()");
    EMB_REQUIRE(z != nullptr);
    EMB_CHECK(embi_js_obj_sparse(z) == nullptr);
    /* A stride of 16 (a sixteenth full) goes sparse and stays correct. */
    EMB_CHECK(num_of(e, "(function () { var s = []; for (var i = 0; i < 160000; i += 16) { s[i] = i; }"
                        "var t = 0; for (var j = 0; j < 160000; j += 16) { t += s[j]; } return t; })()") ==
              (double)(16.0 * 10000.0 * 9999.0 / 2.0));
    env_free(e);
}

/* Sequential fills, push, small gaps and literals keep the dense and packed storage they had. */
EMB_TEST(ordinary_arrays_stay_dense_and_packed)
{
    env e = env_new();
    EMB_REQUIRE(e.r != nullptr);
    embi_js_object *a = obj_of(e, "(function () { var a = []; for (var i = 0; i < 100000; i++) { a[i] = i; } return a; })()");
    EMB_REQUIRE(a != nullptr);
    EMB_CHECK(embi_js_obj_sparse(a) == nullptr);
    EMB_CHECK(embi_js_obj_is_packed(a));
    embi_js_object *p = obj_of(e, "(function () { var a = []; for (var i = 0; i < 100000; i++) { a.push(i); } return a; })()");
    EMB_REQUIRE(p != nullptr);
    EMB_CHECK(embi_js_obj_sparse(p) == nullptr);
    EMB_CHECK(embi_js_obj_is_packed(p));
    embi_js_object *l = obj_of(e, "[1, 2, 3, 4, 5]");
    EMB_REQUIRE(l != nullptr);
    EMB_CHECK(embi_js_obj_sparse(l) == nullptr);
    EMB_CHECK(embi_js_obj_is_packed(l));
    embi_js_object *g = obj_of(e, "(function () { var a = [1]; a[5] = 2; a[40] = 3; a[200] = 4; return a; })()");
    EMB_REQUIRE(g != nullptr);
    EMB_CHECK(embi_js_obj_sparse(g) == nullptr);
    EMB_CHECK(!embi_js_obj_is_packed(g));
    /* A gap write on a big packed array within the old bound stays dense (it is far more than a quarter full). */
    embi_js_object *b = obj_of(e, "(function () { var a = []; for (var i = 0; i < 50000; i++) { a.push(i); }"
                                  "a[60000] = 1; return a; })()");
    EMB_REQUIRE(b != nullptr);
    EMB_CHECK(embi_js_obj_sparse(b) == nullptr);
    /* new Array(n) filled in order. */
    embi_js_object *f = obj_of(e, "(function () { var a = new Array(30000); for (var i = 0; i < 30000; i++) { a[i] = i; } return a; })()");
    EMB_REQUIRE(f != nullptr);
    EMB_CHECK(embi_js_obj_sparse(f) == nullptr);
    EMB_CHECK(embi_js_obj_is_packed(f));
    env_free(e);
}

EMB_TEST_MAIN()
