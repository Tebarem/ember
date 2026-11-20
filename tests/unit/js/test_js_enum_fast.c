/* The fast paths of Object.keys / values / entries (an ordinary object whose own properties are data
 * properties in shape storage), of GetIterator on a plain Array, and of LengthOfArrayLike on an Array. The
 * C probe says which objects take the fast enumeration; every case compares the result with the same call
 * on a transparent Proxy of the object, whose traps fall through to the generic internal methods. */
#include "es6_util.h"

#include "js/interp.h"
#include "js/object.h"

#include <string.h>

/* The probe on the value of the global expression src: the count, or -1 for the generic path. */
static int probe(es6_env e, const char *src)
{
    embi_js_value v = es6_run(e, src);
    if (!embi_js_is_object(v)) {
        return -2;
    }
    embi_js_key keys[EMBI_JS_SHAPE_MAX_CHAIN];
    embi_js_value vals[EMBI_JS_SHAPE_MAX_CHAIN];
    return embi_js_obj_plain_enum_props(embi_js_as_object(v), keys, vals);
}

static const char *k_cases =
    "var sym = Symbol('s');"
    "function mkObjs() {"
    "  var big = {}; for (var i = 0; i < 80; i++) big['k' + i] = i;"
    "  var hidden = {a: 1, b: 2}; Object.defineProperty(hidden, 'h', {value: 3, enumerable: false}); hidden.c = 4;"
    "  var withSym = {a: 1}; withSym[sym] = 2; withSym.b = 3;"
    "  var withIdx = {b: 1, 2: 'two', a: 3, 0: 'zero'};"
    "  var getter = {a: 1, get b() { delete this.c; return 2; }, c: 3, d: 4};"
    "  var proto = Object.create({inherited: 1}); proto.own = 2;"
    "  var nul = Object.create(null); nul.x = 'x'; nul.y = undefined;"
    "  var deleted = {a: 1, b: 2, c: 3}; delete deleted.b; deleted.d = 4;"
    "  var frozen = Object.freeze({f: 1, g: [2]});"
    "  var fn = function named() {}; fn.extra = 1;"
    "  var arr = [1, 2, 3]; arr.prop = 'p';"
    "  var cls = new (class { constructor() { this.x = 1; this.y = 2; } })();"
    "  var numKey = {'4294967295': 'big', 'z': 1, '-1': 'neg', '1.5': 'frac'};"
    "  return {empty: {}, plain: {class: 'row', html: 'x', title: 't'}, big: big, hidden: hidden, withSym: withSym,"
    "    withIdx: withIdx, getter: getter, proto: proto, nul: nul, deleted: deleted, frozen: frozen, fn: fn, arr: arr,"
    "    cls: cls, numKey: numKey, str: new String('ab'), args: (function () { return arguments; })(7, 8)};"
    "}"
    "function show(x) { return JSON.stringify(x, function (k, v) { return v === undefined ? 'U' : v; }); }"
    "function same(name) {"
    "  var a = mkObjs()[name], b = new Proxy(mkObjs()[name], {});"
    "  var ra = [show(Object.keys(a)), show(Object.values(a)), show(Object.entries(a))].join(' ');"
    "  var rb = [show(Object.keys(b)), show(Object.values(b)), show(Object.entries(b))].join(' ');"
    "  if (ra !== rb) throw new Error(name + ': ' + ra + ' vs ' + rb);"
    "  return ra;"
    "}";

EMB_TEST(js_enum_fast_probe_takes_plain_objects_only)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    es6_run(e, k_cases);
    es6_run(e, "var O = mkObjs();");
    EMB_CHECK_EQ_INT(probe(e, "O.empty"), 0);
    EMB_CHECK_EQ_INT(probe(e, "O.plain"), 3);
    EMB_CHECK_EQ_INT(probe(e, "O.hidden"), 3);
    EMB_CHECK_EQ_INT(probe(e, "O.withSym"), 2);
    EMB_CHECK_EQ_INT(probe(e, "O.proto"), 1);
    EMB_CHECK_EQ_INT(probe(e, "O.nul"), 2);
        EMB_CHECK_EQ_INT(probe(e, "O.cls"), 2);
    EMB_CHECK_EQ_INT(probe(e, "O.numKey"), 4);
    /* The generic path: a dictionary, index properties, an accessor, elements, exotic hooks. */
    EMB_CHECK_EQ_INT(probe(e, "O.big"), -1);
    EMB_CHECK_EQ_INT(probe(e, "O.frozen"), -1);
    EMB_CHECK_EQ_INT(probe(e, "O.withIdx"), -1);
    EMB_CHECK_EQ_INT(probe(e, "O.getter"), -1);
    EMB_CHECK_EQ_INT(probe(e, "O.arr"), -1);
    EMB_CHECK_EQ_INT(probe(e, "O.str"), -1);
    EMB_CHECK_EQ_INT(probe(e, "new Proxy({a: 1}, {})"), -1);
    es6_env_free(e);
}

EMB_TEST(js_enum_fast_equals_the_generic_path)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    es6_run(e, k_cases);
    E6_BOOL(e,
            "var names = Object.keys(mkObjs()); var out = {};"
            "for (var i = 0; i < names.length; i++) out[names[i]] = same(names[i]);"
            "names.length === 17",
            true);
    E6_TEXT(e, "out.plain", "[\"class\",\"html\",\"title\"] [\"row\",\"x\",\"t\"] [[\"class\",\"row\"],[\"html\",\"x\"],[\"title\",\"t\"]]");
    E6_TEXT(e, "out.deleted", "[\"a\",\"c\",\"d\"] [1,3,4] [[\"a\",1],[\"c\",3],[\"d\",4]]");
    E6_TEXT(e, "out.getter", "[\"a\",\"b\",\"c\",\"d\"] [1,2,4] [[\"a\",1],[\"b\",2],[\"d\",4]]");
    /* The new arrays are ordinary, extensible, packed Arrays, distinct on every call. */
    E6_BOOL(e,
            "var p = {a: 1, b: 2}; var e1 = Object.entries(p), e2 = Object.entries(p);"
            "e1 !== e2 && e1[0] !== e2[0] && Array.isArray(e1) && Array.isArray(e1[1]) && e1[1].length === 2 &&"
            "Object.getPrototypeOf(e1[0]) === Array.prototype && Object.isExtensible(e1) && (e1.push(9), e1.length === 3)"
            "&& Object.keys(p).concat(Object.values(p)).join() === 'a,b,1,2'",
            true);
    /* An index setter on Array.prototype is not called: CreateDataProperty defines the elements. */
    E6_BOOL(e,
            "var hit = 0; Object.defineProperty(Array.prototype, 0, {set: function (v) { hit++; }, configurable: true});"
            "var r = Object.entries({x: 1}); var ok = hit === 0 && r[0][0] === 'x' && r.length === 1;"
            "delete Array.prototype[0]; ok && same('plain') !== ''",
            true);
    es6_env_free(e);
}

/* GetIterator and LengthOfArrayLike on Arrays: the fast steps must see what the generic ones see. */
EMB_TEST(js_enum_fast_array_iteration_follows_changes)
{
    es6_env e = es6_env_new();
    EMB_REQUIRE(e.r != nullptr);
    E6_BOOL(e,
            "function viaOf(a) { var r = []; for (var x of a) r.push(x); return r.join(); }"
            "function viaPat(a) { var [p, q, ...rest] = a; return [p, q, rest.length].join(); }"
            "function viaSpread(a) { return [...a].join(); }"
            "var plain = [1, 2, 3, 4];"
            "viaOf(plain) === '1,2,3,4' && viaPat(plain) === '1,2,2' && viaSpread(plain) === '1,2,3,4'",
            true);
    /* An own @@iterator on the array, a subclass, a changed prototype, extra own properties. */
    E6_BOOL(e,
            "var own = [1, 2, 3]; own[Symbol.iterator] = function* () { yield 'o'; };"
            "class Sub extends Array { *[Symbol.iterator]() { yield 's'; } } var sub = Sub.from([1, 2]);"
            "var moved = [5, 6]; Object.setPrototypeOf(moved, {[Symbol.iterator]: function* () { yield 'm'; }});"
            "var extra = [7, 8]; extra.tag = 1;"
            "viaOf(own) === 'o' && viaOf(sub) === 's' && viaOf(moved) === 'm' && viaOf(extra) === '7,8'"
            "&& viaPat(own) === 'o,,0' && viaSpread(sub) === 's'",
            true);
    /* A length the loop shrinks and grows is read on every step. */
    E6_BOOL(e,
            "var g = [1, 2, 3]; var seen = []; for (var x of g) { seen.push(x); if (x === 1) g.push(4); if (x === 3) g.length = 3; }"
            "seen.join() === '1,2,3'",
            true);
    /* The intrinsic replaced on Array.prototype, then %ArrayIteratorPrototype%.next replaced. */
    E6_BOOL(e,
            "var saved = Array.prototype[Symbol.iterator];"
            "Array.prototype[Symbol.iterator] = function* () { yield 'P'; };"
            "var r1 = viaOf([1, 2]) + '/' + viaPat([1, 2]) + '/' + viaSpread([1, 2]);"
            "Array.prototype[Symbol.iterator] = saved;"
            "var AIP = Object.getPrototypeOf([][Symbol.iterator]()); var nx = AIP.next;"
            "AIP.next = function () { var s = nx.call(this); if (!s.done) s.value = s.value * 10; return s; };"
            "var r2 = viaOf([1, 2]); AIP.next = nx;"
            "r1 === 'P/P,,0/P' && r2 === '10,20' && viaOf([3]) === '3'",
            true);
    /* Array-likes keep the generic length: a getter and a Proxy. */
    E6_BOOL(e,
            "var reads = 0; var al = {get length() { reads++; return 2; }, 0: 'a', 1: 'b'};"
            "var j = Array.prototype.join.call(al, '-'); var px = new Proxy([1, 2, 3], {get: function (t, k, r) {"
            "  if (k === 'length') reads += 10; return Reflect.get(t, k, r); }});"
            "j === 'a-b' && reads === 1 && Array.prototype.includes.call(px, 3) && reads === 11",
            true);
    es6_env_free(e);
}

/* A destructuring that stops before the end closes the array or string iterator. While no `return` is on the chain of
 * those iterators the close calls nothing (the ITER_RETURN protector); once one is defined on %ArrayIteratorPrototype%,
 * %StringIteratorPrototype%, %IteratorPrototype% or Object.prototype (as a value or through a getter), or an object that
 * has one is put in the chain, the close calls it on the iterator. Each case runs in a fresh runtime. */
EMB_TEST(js_enum_fast_iterator_return_follows_changes)
{
    static const struct {
        const char *setup;
        const char *calls;
    } cases[] = {
        {"Object.defineProperty(AIP, 'return', {value: R, configurable: true});", "A,A"},
        {"IP.return = R;", "A,A,S"},
        {"Object.prototype.return = R;", "A,A,S"},
        {"Object.defineProperty(Object.prototype, 'return', {get: function () { return R; }, configurable: true});",
         "A,A,S"},
        {"var P = {return: R}; Object.setPrototypeOf(P, IP); Object.setPrototypeOf(AIP, P);", "A,A"},
        {"Object.getPrototypeOf(''[Symbol.iterator]()).return = R;", "S"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        es6_env e = es6_env_new();
        EMB_REQUIRE(e.r != nullptr);
        E6_BOOL(e,
                "var AIP = Object.getPrototypeOf([][Symbol.iterator]()), IP = Object.getPrototypeOf(AIP);"
                "var calls = []; function R() { calls.push(Object.prototype.toString.call(this) === '[object Array Iterator]' ? 'A'"
                "  : Object.prototype.toString.call(this) === '[object String Iterator]' ? 'S' : '?'); return {}; }"
                "function f(a) { var [x] = a; return x; } function g(s) { var [c] = s; return c; }"
                "var r = []; for (var i = 0; i < 3; i++) r.push(f([1, 2]), g('ab')); r.join() === '1,a,1,a,1,a' && calls.length === 0",
                true);
        EMB_CHECK(e.rt->protect & EMBI_JS_PROTECT_ITER_RETURN);
        embi_js_value v = es6_run(e, cases[i].setup);
        EMB_CHECK(v != EMBI_JS_EXCEPTION);
        EMB_CHECK(!(e.rt->protect & EMBI_JS_PROTECT_ITER_RETURN));
        char src[256];
        SDL_snprintf(src, sizeof src, "calls = []; f([1, 2]) === 1 && f([3]) === 3 && g('xy') === 'x' && calls.join() === '%s'",
                     cases[i].calls);
        E6_BOOL(e, src, true);
        es6_env_free(e);
    }
}

EMB_TEST_MAIN()
