/*
 * Values nested as deep as the page likes: past EMBI_CSS_MAX_NEST the value is invalid, so what reads the tree by recursion
 * (calc(), colors, custom properties) never overflows the stack.
 */
#include "emb_test.h"

#include "css/props.h"

#include <stdio.h>
#include <string.h>

/* open repeated n times, the middle, close repeated n times */
static embi_str nested(embi_arena *a, const char *open, const char *mid, const char *close, uint32_t n)
{
    size_t lo = strlen(open), lm = strlen(mid), lc = strlen(close);
    char *s = embi_arena_alloc(a, n * (lo + lc) + lm + 1u, 1);
    size_t at = 0;
    for (uint32_t i = 0; i < n; i++, at += lo) {
        memcpy(s + at, open, lo);
    }
    memcpy(s + at, mid, lm);
    at += lm;
    for (uint32_t i = 0; i < n; i++, at += lc) {
        memcpy(s + at, close, lc);
    }
    return (embi_str){s, at};
}

static uint32_t depth_of(embi_css_slice s)
{
    uint32_t d = 0;
    while (s.n > 0 && s.p[0].nkids > 0) {
        s = (embi_css_slice){s.p[0].kids, s.p[0].nkids};
        d++;
    }
    return d;
}

static bool math_ok(embi_arena *a, embi_str text)
{
    embi_css_slice in = embi_css_parse_cvs(a, text);
    const embi_calc *node = nullptr;
    uint8_t type = 0;
    return in.n == 1 && embi_calc_parse_cv(a, &in.p[0], &node, &type);
}

EMB_TEST(value_nesting_tree_is_capped)
{
    embi_arena a;
    embi_arena_init(&a, 4096);
    EMB_CHECK(depth_of(embi_css_parse_cvs(&a, nested(&a, "(", "1px", ")", EMBI_CSS_MAX_NEST))) == EMBI_CSS_MAX_NEST);

    embi_css_slice s = embi_css_parse_cvs(&a, nested(&a, "(", "1px", ")", 100000));
    EMB_CHECK(s.n == 1);
    EMB_CHECK(depth_of(s) == EMBI_CSS_MAX_NEST + 1u);
    while (s.p[0].nkids > 0) {
        s = (embi_css_slice){s.p[0].kids, s.p[0].nkids};
    }
    EMB_CHECK(s.n == 1 && s.p[0].tok.type == EMBI_CSS_BAD_STRING);

    /* What follows the deep block is read as usual. */
    embi_css_slice after = embi_css_parse_cvs(&a, nested(&a, "(", "", ")", 1000));
    EMB_CHECK(after.n == 1);
    embi_arena_free(&a);
}

EMB_TEST(value_nesting_math_is_invalid_past_the_cap)
{
    embi_arena a;
    embi_arena_init(&a, 4096);
    EMB_CHECK(math_ok(&a, nested(&a, "calc(", "1px", ")", 100)));
    EMB_CHECK(math_ok(&a, nested(&a, "min(", "1px", ")", 100)));
    EMB_CHECK(!math_ok(&a, nested(&a, "calc(", "1px", ")", 100000)));
    EMB_CHECK(!math_ok(&a, nested(&a, "min(", "1px", ")", 100000)));
    embi_arena_free(&a);
}

/* --x is a hundred parentheses around `next`, whatever it is asked for. */
static bool lookup_chain(void *user, embi_str name, embi_css_slice *out)
{
    embi_arena *a = user;
    char next[24];
    int i = name.ptr[2] - 'a';
    if (i >= 25) {
        *out = embi_css_parse_cvs(a, EMBI_STR("1px"));
        return true;
    }
    snprintf(next, sizeof next, "var(--%c)", 'a' + i + 1);
    *out = embi_css_parse_cvs(a, nested(a, "(", next, ")", 100));
    return true;
}

EMB_TEST(value_nesting_var_adds_up)
{
    embi_arena a;
    embi_arena_init(&a, 4096);
    embi_var_env env;
    memset(&env, 0, sizeof env);
    env.lookup = lookup_chain;
    env.user = &a;
    embi_css_slice out = {nullptr, 0};
    EMB_CHECK(embi_css_substitute_vars(&a, &env, (embi_str){nullptr, 0}, embi_css_parse_cvs(&a, EMBI_STR("var(--y)")), &out)); /* 100 deep */
    EMB_CHECK(!embi_css_substitute_vars(&a, &env, (embi_str){nullptr, 0}, embi_css_parse_cvs(&a, EMBI_STR("var(--a)")), &out)); /* 2500 deep */
    embi_arena_free(&a);
}

EMB_TEST_MAIN()
