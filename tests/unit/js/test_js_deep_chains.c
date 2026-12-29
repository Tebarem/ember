/*
 * Chains that a script can make as long as it likes, and that the engine walks by recursion: the stack budget ends the walk
 * with a RangeError instead of overflowing the native stack.
 */
#include "emb_test.h"

#include "js/js.h"

#include <stdio.h>
#include <string.h>

/* Runs `setup` and then `use`, which must throw a RangeError (or, with may_finish, may also finish), and the engine must
 * still work after it. */
static void check_deep(const char *setup, const char *use, bool may_finish)
{
    embi_js_runtime *rt = embi_js_runtime_new();
    embi_js_realm *r = rt != nullptr ? embi_js_realm_new(rt) : nullptr;
    EMB_REQUIRE(r != nullptr);
    EMB_REQUIRE(embi_js_eval(r, setup, strlen(setup), "setup.js", 0) != EMBI_JS_EXCEPTION);
    char src[512];
    int n = snprintf(src, sizeof src, "var ok = %s; try { %s } catch (e) { ok = e instanceof RangeError } ok",
                     may_finish ? "true" : "false", use);
    EMB_REQUIRE(n > 0 && (size_t)n < sizeof src);
    embi_js_value v = embi_js_eval(r, src, (size_t)n, "use.js", 0);
    if (v != EMBI_JS_TRUE) {
        EMB_CHECK(false);
        fprintf(stderr, "no RangeError: %s\n", use);
    }
    static const char after[] = "[1, 2, 3].map(x => x * 2)[2] === 6";
    EMB_CHECK(embi_js_eval(r, after, sizeof after - 1, "after.js", 0) == EMBI_JS_TRUE);
    embi_js_realm_free(r);
    embi_js_runtime_free(rt);
}

static void check_range_error(const char *setup, const char *use)
{
    check_deep(setup, use, false);
}

EMB_TEST(js_deep_proxy_chain_does_not_overflow)
{
    static const char chain[] = "var p = {}; for (let i = 0; i < 100000; i++) p = new Proxy(p, {}); 0";
    /* An operation without a trap ends in the same operation on the target, which an optimizing compiler can turn into a
     * loop: it then finishes. */
    check_deep(chain, "p.x", true);
    check_deep(chain, "p.x = 1", true);
    check_deep(chain, "'x' in p", true);
    check_deep(chain, "delete p.x", true);
    check_deep(chain, "Object.keys(p)", true);
    check_deep(chain, "Object.getPrototypeOf(p)", true);
    check_deep(chain, "Object.isExtensible(p)", true);
}

EMB_TEST(js_deep_bind_chain_throws_range_error)
{
    /* the name is reset at each step: "bound bound bound ..." would grow with the square of the length */
    static const char chain[] = "var f = function () { return 1 }, F = f;"
                                "for (let i = 0; i < 20000; i++) {"
                                "  f = f.bind(null); F = F.bind(null);"
                                "  Object.defineProperty(f, 'name', { value: '' }); Object.defineProperty(F, 'name', { value: '' }) } 0";
    check_range_error(chain, "f()");
    check_range_error(chain, "new F()");
}

EMB_TEST(js_deep_values_throw_range_error)
{
    static const char nest[] = "var a = []; for (let i = 0; i < 100000; i++) a = [a]; 0";
    check_range_error(nest, "JSON.stringify(a)");
    check_range_error(nest, "String(a)");
    check_range_error(nest, "a.flat(Infinity)");
    check_range_error("0", "JSON.parse('['.repeat(100000) + ']'.repeat(100000))");
}

EMB_TEST_MAIN()
