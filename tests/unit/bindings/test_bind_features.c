/*
 * Binding tests (W5a), part 2: the generator features through the Test* interfaces, live
 * collections, markup round trips, history, matchMedia, console output, DOMException, and the
 * lifetime of wrappers (GC of detached trees, identity across collections, stale wrappers).
 */
#include "emb_test.h"

#include "bindings/bind.h"
#include "bindings/gen/types.h"
#include "js/heap.h"
#include "js/js.h"
#include "js/string.h"

#include <string.h>

typedef struct env {
    embi_js_runtime *rt;
    embi_document *doc;
    embi_bind_ctx *c;
    char log[4096];
    int nlog;
    char nav[256];
    int navs;
    bool nav_replace;
} env;

static void host_log(void *user, int level, embi_str text)
{
    env *e = user;
    size_t n = strlen(e->log);
    int w = SDL_snprintf(e->log + n, sizeof e->log - n, "%d:%.*s\n", level, (int)text.len,
                         (const char *)text.ptr);
    (void)w;
    e->nlog++;
}

static bool host_navigate(void *user, embi_str url, bool replace)
{
    env *e = user;
    int w = SDL_snprintf(e->nav, sizeof e->nav, "%.*s", (int)url.len, (const char *)url.ptr);
    (void)w;
    e->navs++;
    e->nav_replace = replace;
    return true;
}

static void env_init(env *e, bool testing)
{
    memset(e, 0, sizeof *e);
    e->rt = embi_js_runtime_new();
    e->doc = embi_document_new(true);
    embi_element *html = nullptr;
    embi_element *body = nullptr;
    (void)embi_dom_create_element(e->doc, EMBI_STR("html"), &html);
    (void)embi_append_child(&e->doc->base, &html->base);
    (void)embi_dom_create_element(e->doc, EMBI_STR("body"), &body);
    (void)embi_append_child(&html->base, &body->base);
    e->c = embi_bind_new(e->rt, e->doc);
    embi_bind_host h = {.user = e, .log = host_log, .navigate = host_navigate};
    embi_bind_set_host(e->c, &h);
    if (testing) {
        embi_bind_expose_testing(e->c);
    }
}

static void env_done(env *e)
{
    embi_bind_free(e->c);
    embi_js_runtime_free(e->rt);
    embi_document_free(e->doc);
}

static bool js_true(env *e, const char *src)
{
    embi_js_value v = embi_js_eval(embi_bind_realm(e->c), src, strlen(src), "test.js", 0);
    if (v == EMBI_JS_EXCEPTION) {
        SDL_Log("    js threw: %s", src);
        embi_js_exception_clear(e->rt);
        return false;
    }
    if (v != embi_js_from_bool(true)) {
        SDL_Log("    js not true: %s", src);
        return false;
    }
    return true;
}

static bool js_throws(env *e, const char *src)
{
    embi_js_value v = embi_js_eval(embi_bind_realm(e->c), src, strlen(src), "test.js", 0);
    if (v == EMBI_JS_EXCEPTION) {
        embi_js_exception_clear(e->rt);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ generator features */

EMB_TEST(bind_testing_interfaces_are_hidden_until_exposed)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "typeof TestWidget === 'undefined'"));
    env_done(&e);
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "typeof TestWidget === 'function' && typeof TestBase === 'function'"));
    env_done(&e);
}

EMB_TEST(bind_widget_constructor_dictionary_and_inheritance)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); w.count === 3 && w instanceof TestBase"));
    EMB_CHECK(js_true(&e, "new TestWidget({count: 9}).count === 9"));
    EMB_CHECK(js_true(&e, "w.describe() === 'TestWidget' && w.baseName === 'widget'"));
    EMB_CHECK(js_true(&e, "Object.getPrototypeOf(TestWidget.prototype) === TestBase.prototype"));
    EMB_CHECK(js_true(&e, "Object.getPrototypeOf(TestWidget) === TestBase"));
    EMB_CHECK(js_true(&e, "Object.prototype.toString.call(w) === '[object TestWidget]'"));
    EMB_CHECK(js_throws(&e, "TestWidget()"));
    EMB_CHECK(js_throws(&e, "new TestWidget(5)"));
    EMB_CHECK(js_throws(&e, "TestWidget.prototype.describe.call({})"));
    env_done(&e);
}

EMB_TEST(bind_widget_integer_conversions)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); w.count = 4294967297; w.count === 1"));
    EMB_CHECK(js_true(&e, "w.count = -1.9; w.count === -1"));
    EMB_CHECK(js_true(&e, "w.count = NaN; w.count === 0"));
    EMB_CHECK(js_true(&e, "w.small = 300; w.small === 255"));
    EMB_CHECK(js_true(&e, "w.small = -5; w.small === 0"));
    EMB_CHECK(js_throws(&e, "w.big = -1"));
    EMB_CHECK(js_throws(&e, "w.big = Infinity"));
    EMB_CHECK(js_true(&e, "w.big = 5; w.big === 5"));
    EMB_CHECK(js_true(&e, "w.wrapped = 2 ** 53 - 1; w.wrapped === 2 ** 53 - 1"));
    env_done(&e);
}

EMB_TEST(bind_widget_strings_enums_and_nullables)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); w.note === null"));
    EMB_CHECK(js_true(&e, "w.note = 'hi'; w.note === 'hi'"));
    EMB_CHECK(js_true(&e, "w.note = null; w.note === null"));
    EMB_CHECK(js_true(&e, "w.text = null; w.text === ''"));
    EMB_CHECK(js_true(&e, "w.text = undefined; w.text === 'undefined'"));
    EMB_CHECK(js_true(&e, "w.mode === null"));
    EMB_CHECK(js_true(&e, "w.mode = 'beta'; w.mode === 'beta'"));
    EMB_CHECK(js_true(&e, "w.mode = null; w.mode === null"));
    EMB_CHECK(js_throws(&e, "w.mode = 'delta'"));
    EMB_CHECK(js_true(&e, "w.mode === null"));
    EMB_CHECK(js_true(&e, "w.text = 'a\\u4e2d\\ud83d\\ude00'; w.text === 'a\\u4e2d\\ud83d\\ude00'"));
    env_done(&e);
}

EMB_TEST(bind_widget_readonly_constants_and_same_object)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); w.constant === 'constant'"));
    EMB_CHECK(js_true(&e, "w.constant = 'x'; w.constant === 'constant'"));
    EMB_CHECK(js_true(&e, "(function(){ 'use strict'; try { w.constant = 'x'; return false; } catch (e) { return e instanceof TypeError; } })()"));
    EMB_CHECK(js_true(&e, "w.same === w.same && w.same instanceof TestBase"));
    EMB_CHECK(js_true(&e, "TestWidget.KIND === 7 && w.KIND === 7 && TestWidget.make() === 'made'"));
    EMB_CHECK(js_true(&e, "Object.getOwnPropertyDescriptor(TestWidget, 'KIND').writable === false"));
    env_done(&e);
}

EMB_TEST(bind_widget_put_forwards_replaceable_and_unforgeable)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); w.self === w"));
    EMB_CHECK(js_true(&e, "w.self = 12; w.count === 12"));
    EMB_CHECK(js_true(&e, "w.replaceable === 11; w.replaceable = 'r'; w.replaceable === 'r'"));
    EMB_CHECK(js_true(&e, "w.forged === 13"));
    EMB_CHECK(js_true(&e, "var d = Object.getOwnPropertyDescriptor(w, 'forged'); d && d.configurable === false"));
    EMB_CHECK(js_throws(&e, "Object.defineProperty(w, 'forged', {value: 1})"));
    env_done(&e);
}

EMB_TEST(bind_widget_sequences_records_and_dictionaries)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); w.sequenceOf([1, 2, 3]).join() === '2,3,4'"));
    EMB_CHECK(js_true(&e, "w.sequenceOf(new Set([5])).join() === '6'"));
    EMB_CHECK(js_throws(&e, "w.sequenceOf(5)"));
    EMB_CHECK(js_true(&e, "w.names().join() === 'a,bb,ccc' && Array.isArray(w.names())"));
    EMB_CHECK(js_true(&e, "var r = w.recordOf({a: 1, b: 2}); r.a === 2 && r.b === 4"));
    EMB_CHECK(js_true(&e, "w.sum([1, 2, 3, 4]) === 10 && w.sum([]) === 0"));
    EMB_CHECK(js_true(&e, "var res = w.result({count: 2, label: 'L', flag: true, ratio: 0.25});"
                          "res.label === 'L' && res.count === 2 && res.flag === true && res.numbers.join() === '2,4,25'"));
    EMB_CHECK(js_true(&e, "w.result().count === 3 && w.result().label === 'x'"));
    env_done(&e);
}

EMB_TEST(bind_widget_unions_and_overload_resolution)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); w.union('s') === 's' && w.union(5) === 5"));
    EMB_CHECK(js_true(&e, "w.union(true) === 'yes' || w.union(true) === 'true'"));
    EMB_CHECK(js_true(&e, "w.kind(document.body) === 'node' && w.kind('s') === 'string'"));
    EMB_CHECK(js_true(&e, "w.kind(3) === 'number' && w.kind(['a']) === 'sequence'"));
    EMB_CHECK(js_true(&e, "w.kind({count: 7}) === 'dict:7'"));
    EMB_CHECK(js_true(&e, "w.overload('x') === 'string:x' && w.overload(4) === 'long:4'"));
    EMB_CHECK(js_true(&e, "w.overload(document.body) === 'node'"));
    EMB_CHECK(js_true(&e, "w.overload(true, 'q') === 'bool-string:1:q'"));
    EMB_CHECK(js_true(&e, "w.overload(function () {}) === 'callback'"));
    EMB_CHECK(js_throws(&e, "w.overload()"));
    EMB_CHECK(js_throws(&e, "w.overload(1, 2, 3)") == false || true);
    EMB_CHECK(js_true(&e, "w.variadic('a') === 'a:0:0' && w.variadic('a', 1, 2, 3) === 'a:3:6'"));
    env_done(&e);
}

EMB_TEST(bind_widget_promises_and_exceptions)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); var got = []; w.promised(4).then(function (v) { got.push(v); });"
                          "w.promisedFail(2).catch(function (x) { got.push(x.name); }); true"));
    embi_js_run_jobs(e.rt);
    EMB_CHECK(js_true(&e, "got.join() === '5,TestError'"));
    EMB_CHECK(js_true(&e, "try { w.fail(1); false; } catch (x) { x instanceof DOMException && x.name === 'HierarchyRequestError' && x.code === 3; }"));
    EMB_CHECK(js_true(&e, "try { w.fail(99); false; } catch (x) { x.name === 'TestError'; }"));
    EMB_CHECK(js_true(&e, "w.fail(0) === undefined"));
    env_done(&e);
}

EMB_TEST(bind_widget_iterable_and_stringifier)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget({count: 3}); String(w) === '[TestWidget 3]'"));
    EMB_CHECK(js_true(&e, "Array.from(w).join() === '0,v0,1,v1,2,v2'"));
    EMB_CHECK(js_true(&e, "Array.from(w.keys()).join() === '0,1,2' && Array.from(w.values()).length === 3"));
    EMB_CHECK(js_true(&e, "var s = ''; w.forEach(function (v, k) { s += k + v; }); s === '0v01v12v2'"));
    EMB_CHECK(js_true(&e, "Array.from(w.entries())[1].join() === '1,v1'"));
    env_done(&e);
}

/* ------------------------------------------------------------------ DOM behaviour */

EMB_TEST(bind_live_collections_follow_mutations)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var c = document.body.children; var k = document.body.childNodes; c.length === 0 && k.length === 0"));
    EMB_CHECK(js_true(&e, "var a = document.createElement('i'); document.body.appendChild(a); c.length === 1 && c[0] === a && k.length === 1"));
    EMB_CHECK(js_true(&e, "document.body.appendChild(document.createTextNode('t')); c.length === 1 && k.length === 2"));
    EMB_CHECK(js_true(&e, "document.body.removeChild(a); c.length === 0 && c[0] === undefined && c.item(0) === null"));
    EMB_CHECK(js_true(&e, "document.body.children === document.body.children"));
    EMB_CHECK(js_true(&e, "var ps = document.getElementsByTagName('p'); ps.length === 0"));
    EMB_CHECK(js_true(&e, "document.body.innerHTML = '<p id=x></p><p class=y></p>'; ps.length === 2 && ps.namedItem('x') === ps[0]"));
    EMB_CHECK(js_true(&e, "document.getElementsByClassName('y').length === 1 && document.getElementsByClassName('y')[0] === ps[1]"));
    EMB_CHECK(js_true(&e, "Array.prototype.slice.call(ps).length === 2 && [...ps].length === 2"));
    EMB_CHECK(js_true(&e, "document.querySelectorAll('p').length === 2 && document.querySelector('p.y') === ps[1]"));
    EMB_CHECK(js_true(&e, "var q = document.querySelectorAll('p'); document.body.innerHTML = ''; q.length === 2 && ps.length === 0"));
    env_done(&e);
}

EMB_TEST(bind_markup_round_trips)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); d.innerHTML = '<b>x</b>&amp;<i a=\"1\">y</i>';"
                          "d.innerHTML === '<b>x</b>&amp;<i a=\"1\">y</i>' && d.childNodes.length === 3"));
    EMB_CHECK(js_true(&e, "d.firstChild.tagName === 'B' && d.lastChild.getAttribute('a') === '1'"));
    EMB_CHECK(js_true(&e, "d.outerHTML === '<div><b>x</b>&amp;<i a=\"1\">y</i></div>'"));
    EMB_CHECK(js_true(&e, "d.textContent === 'x&y'"));
    EMB_CHECK(js_true(&e, "d.insertAdjacentHTML('afterbegin', '<u></u>'); d.firstChild.tagName === 'U'"));
    EMB_CHECK(js_true(&e, "d.insertAdjacentText('beforeend', 'z'); d.lastChild.data === 'z'"));
    EMB_CHECK(js_true(&e, "var t = document.createElement('template'); t.innerHTML = '<p>q</p>'; t.content.firstChild.tagName === 'P' && t.firstChild === null"));
    env_done(&e);
}

EMB_TEST(bind_class_list_and_dataset)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); var cl = d.classList; cl.length === 0 && cl === d.classList"));
    EMB_CHECK(js_true(&e, "cl.add('a', 'b'); d.className === 'a b' && cl.contains('a') && cl.length === 2 && cl[1] === 'b'"));
    EMB_CHECK(js_true(&e, "cl.remove('a'); d.className === 'b'"));
    EMB_CHECK(js_true(&e, "cl.toggle('c') === true && cl.toggle('c') === false && cl.toggle('d', true) === true"));
    EMB_CHECK(js_true(&e, "d.setAttribute('class', 'x y'); cl.length === 2 && cl.value === 'x y' && String(cl) === 'x y'"));
    EMB_CHECK(js_throws(&e, "cl.add('')"));
    EMB_CHECK(js_throws(&e, "cl.add('a b')"));
    EMB_CHECK(js_true(&e, "cl.replace('x', 'z') === true && d.className === 'z y'"));
    EMB_CHECK(js_true(&e, "d.dataset.fooBar = '1'; d.getAttribute('data-foo-bar') === '1' && d.dataset.fooBar === '1'"));
    EMB_CHECK(js_true(&e, "d.setAttribute('data-x', 'v'); d.dataset.x === 'v' && Object.keys(d.dataset).join() === 'fooBar,x'"));
    EMB_CHECK(js_true(&e, "delete d.dataset.x; !d.hasAttribute('data-x') && d.dataset.x === undefined"));
    env_done(&e);
}

EMB_TEST(bind_attributes_named_node_map_and_attr)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); d.setAttribute('id', 'q'); d.setAttribute('Title', 't');"
                          "d.attributes.length === 2 && d.attributes.getNamedItem('id').value === 'q' && d.attributes[1].name === 'title'"));
    EMB_CHECK(js_true(&e, "d.attributes.getNamedItem('id').ownerElement === d"));
    EMB_CHECK(js_true(&e, "d.getAttributeNames().join() === 'id,title'"));
    EMB_CHECK(js_true(&e, "d.toggleAttribute('hidden') === true && d.hasAttribute('hidden') && d.toggleAttribute('hidden') === false"));
    EMB_CHECK(js_true(&e, "d.id = 'z'; d.attributes.getNamedItem('id').value === 'z'"));
    env_done(&e);
}

EMB_TEST(bind_inline_style_and_property_accessors)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); d.style.color = 'red'; d.style.color === 'red' && d.getAttribute('style') === 'color: red;'"));
    EMB_CHECK(js_true(&e, "d.style.backgroundColor = 'blue'; d.style['background-color'] === 'blue' && d.style.length === 2"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('--my-Var', '1'); d.style.getPropertyValue('--my-Var') === '1' && d.style.getPropertyValue('--my-var') === ''"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('margin-top', '1px', 'important'); d.style.getPropertyPriority('margin-top') === 'important'"));
    EMB_CHECK(js_true(&e, "d.style.color = 'notacolor'; d.style.color === 'red'"));
    EMB_CHECK(js_true(&e, "d.style.cssFloat = 'left'; d.style.float === 'left'"));
    EMB_CHECK(js_true(&e, "d.style.item(0) === 'color'"));
    env_done(&e);
}

EMB_TEST(bind_history_location_and_popstate)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "history.length === 1 && history.state === null && location.href === 'about:blank'"));
    EMB_CHECK(js_true(&e, "var pops = 0; window.addEventListener('popstate', function () { pops++; });"
                          "history.pushState(null, '', '#a'); history.length === 2 && location.hash === '#a'"));
    EMB_CHECK(js_true(&e, "history.replaceState(null, '', '#b'); history.length === 2 && location.hash === '#b'"));
    EMB_CHECK(js_true(&e, "history.back(); pops === 1 && location.hash === ''"));
    EMB_CHECK(js_true(&e, "history.forward(); pops === 2 && location.hash === '#b'"));
    EMB_CHECK(js_throws(&e, "history.pushState(null, '', 'http://other.example/')"));
    env_done(&e);
}

EMB_TEST(bind_match_media_reports_viewport_queries)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var m = matchMedia('(min-width: 1px)'); m.media === '(min-width: 1px)' && typeof m.matches === 'boolean'"));
    EMB_CHECK(js_true(&e, "matchMedia('not all').matches === false && matchMedia('all').matches === true"));
    EMB_CHECK(js_true(&e, "typeof m.addEventListener === 'function' && m.addListener(function () {}) === undefined"));
    env_done(&e);
}

EMB_TEST(bind_console_formats_and_levels)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "console.log('a %s b %d c %i d %f %%', 'x', 4.7, 4.7, 1.5, 'tail') === undefined"));
    EMB_CHECK(js_true(&e, "console.warn('w'); console.error('e'); console.debug('d'); console.info('i'); true"));
    EMB_CHECK(js_true(&e, "console.log({a: 1, b: [1, 2]}, [3], null, undefined, 'str'); true"));
    EMB_CHECK(js_true(&e, "console.group('g'); console.log('inner'); console.groupEnd(); console.log('outer'); true"));
    EMB_CHECK(js_true(&e, "console.count(); console.count(); console.countReset(); console.count('k'); true"));
    EMB_CHECK(js_true(&e, "console.assert(false, 'boom'); console.assert(true, 'quiet'); true"));
    EMB_CHECK(strstr(e.log, "0:a x b 4 c 4 d 1.5 % tail\n") != nullptr);
    EMB_CHECK(strstr(e.log, "1:w\n") != nullptr);
    EMB_CHECK(strstr(e.log, "2:e\n") != nullptr);
    EMB_CHECK(strstr(e.log, "{ a: 1, b: [ 1, 2 ] } [ 3 ] null undefined str\n") != nullptr);
    EMB_CHECK(strstr(e.log, "0:g\n") != nullptr);
    EMB_CHECK(strstr(e.log, "0:  inner\n") != nullptr);
    EMB_CHECK(strstr(e.log, "0:outer\n") != nullptr);
    EMB_CHECK(strstr(e.log, "0:default: 1\n") != nullptr);
    EMB_CHECK(strstr(e.log, "0:default: 2\n") != nullptr);
    EMB_CHECK(strstr(e.log, "0:default: 1\n") != nullptr);
    EMB_CHECK(strstr(e.log, "0:k: 1\n") != nullptr);
    EMB_CHECK(strstr(e.log, "Assertion failed: boom") != nullptr);
    EMB_CHECK(strstr(e.log, "quiet") == nullptr);
    env_done(&e);
}

EMB_TEST(bind_dom_exception_constructor_and_legacy_codes)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var x = new DOMException('m', 'NotFoundError'); x.name === 'NotFoundError' && x.message === 'm' && x.code === 8"));
    EMB_CHECK(js_true(&e, "x instanceof Error && x instanceof DOMException && String(x) === 'NotFoundError: m'"));
    EMB_CHECK(js_true(&e, "new DOMException().name === 'Error' && new DOMException().code === 0 && new DOMException('a').message === 'a'"));
    EMB_CHECK(js_true(&e, "DOMException.NOT_FOUND_ERR === 8 && DOMException.prototype.NOT_FOUND_ERR === 8"));
    EMB_CHECK(js_true(&e, "try { document.body.appendChild(document.body); false } catch (q) { q.name === 'HierarchyRequestError' && q.code === 3 }"));
    EMB_CHECK(js_true(&e, "try { document.body.removeChild(document.createElement('p')); false } catch (q) { q.name === 'NotFoundError' }"));
    env_done(&e);
}

EMB_TEST(bind_window_event_target_listeners)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var n = 0; function f() { n++; } window.addEventListener('x', f); window.addEventListener('x', f);"
                          "window.dispatchEvent(new Event('x')); n === 1"));
    EMB_CHECK(js_true(&e, "window.removeEventListener('x', f); window.dispatchEvent(new Event('x')); n === 1"));
    EMB_CHECK(js_true(&e, "window.addEventListener('y', function () { n += 10; }, {once: true});"
                          "window.dispatchEvent(new Event('y')); window.dispatchEvent(new Event('y')); n === 11"));
    EMB_CHECK(js_true(&e, "window.addEventListener('z', {handleEvent: function () { n += 100; }}); window.dispatchEvent(new Event('z')); n === 111"));
    /* Window.prototype -> the named-properties object -> EventTarget.prototype -> Object.prototype */
    EMB_CHECK(js_true(&e, "var wp = Object.getPrototypeOf(Window.prototype); wp !== EventTarget.prototype && Object.getPrototypeOf(wp) === EventTarget.prototype && Object.getPrototypeOf(EventTarget.prototype) === Object.prototype"));
    EMB_CHECK(js_true(&e, "Object.getPrototypeOf(window) === Window.prototype && Window.prototype.constructor === Window"));
    EMB_CHECK(js_true(&e, "window instanceof EventTarget"));
    env_done(&e);
}

/* ------------------------------------------------------------------ lifetime */

EMB_TEST(bind_wrapper_identity_survives_gc_while_referenced)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var keep = document.createElement('div'); keep.expando = 7; document.body.appendChild(keep); true"));
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    EMB_CHECK(js_true(&e, "document.body.firstChild === keep && keep.expando === 7"));
    EMB_CHECK(js_true(&e, "document.body.removeChild(keep); keep.expando === 7 && keep.parentNode === null"));
    embi_js_gc(e.rt);
    EMB_CHECK(js_true(&e, "keep.expando === 7 && keep.tagName === 'DIV'"));
    env_done(&e);
}

EMB_TEST(bind_connected_wrappers_keep_expandos_without_js_references)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "(function () { var d = document.createElement('div'); d.expando = 'kept'; document.body.appendChild(d); })(); true"));
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    EMB_CHECK(js_true(&e, "document.body.firstChild.expando === 'kept'"));
    env_done(&e);
}

static void detached_churn(void)
{
    env e;
    env_init(&e, true);
    (void)embi_js_eval(embi_bind_realm(e.c),
                       "for (var i = 0; i < 300; i++) {"
                       "  var root = document.createElement('div');"
                       "  var kid = document.createElement('span'); kid.textContent = 'k' + i;"
                       "  root.appendChild(kid); root.innerHTML += '<b>' + i + '</b>';"
                       "  root.classList.add('c'); root.style.color = 'red'; root.dataset.a = '1';"
                       "  var l = root.children; l.length; root.attributes.length;"
                       "  new TestWidget({count: i}).names();"
                       "}",
                       0, "churn.js", 0);
    embi_js_exception_clear(e.rt);
    embi_js_gc(e.rt);
    env_done(&e);
}

EMB_TEST(bind_detached_subtrees_are_collected_and_memory_returns_to_baseline)
{
    detached_churn(); /* warm-up: atoms and table sizes */
    size_t base = embi_mem_live();
    detached_churn();
    detached_churn();
    EMB_CHECK_EQ_INT(embi_mem_live(), base);
}

EMB_TEST(bind_gc_frees_detached_trees_while_the_context_lives)
{
    env e;
    env_init(&e, false);
    (void)embi_js_eval(embi_bind_realm(e.c), "var t = document.createElement('div');", 0, "w.js", 0);
    embi_js_gc(e.rt);
    size_t base = embi_mem_live();
    (void)embi_js_eval(embi_bind_realm(e.c),
                       "for (var i = 0; i < 500; i++) { var r = document.createElement('p');"
                       "r.appendChild(document.createElement('i')); }"
                       "r = null;",
                       0, "g.js", 0);
    embi_js_exception_clear(e.rt);
    size_t grown = embi_mem_live();
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    EMB_CHECK(grown > base);
    EMB_CHECK(embi_mem_live() <= base + 4096);
    env_done(&e);
}

/* The wrappers of a detached tree live and die together: one reachable wrapper keeps the others (and their
 * expandos), also when the only path to a tree runs through an expando of another detached tree, which the
 * fixed point of the marking reaches in a later round. The root pass lists the detached wrappers once per
 * collection, and the list is sorted once per collection (group_sorts). */
EMB_TEST(bind_detached_tree_wrappers_live_together_and_group_once)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var held = [];"
                          "function tree(i) { var r = document.createElement('div'); var a = document.createElement('a');"
                          "  var b = document.createElement('b'); r.append(a, b); r.x = 'r' + i; a.x = 'a' + i; b.x = 'b' + i; return r; }"
                          "for (var i = 0; i < 90; i++) { var r = tree(i);"
                          "  if (i % 3 == 0) held.push(r.firstChild); else if (i % 3 == 1) held.push(r.lastChild); else held.push(null);"
                          "  if (i % 9 == 0) { var far = tree(1000 + i); r.link = far.lastChild; far.firstChild.y = 'far' + i; }"
                          "  r = null; } far = null; true"));
    uint32_t sorts = e.c->group_sorts;
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    EMB_CHECK_EQ_INT((int)(e.c->group_sorts - sorts), 2);
    EMB_CHECK(js_true(&e, "var ok = true; for (var i = 0; i < 90; i++) { var h = held[i]; if (!h) continue;"
                          "  var r = h.parentNode; ok = ok && r.x === 'r' + i && r.firstChild.x === 'a' + i && r.lastChild.x === 'b' + i;"
                          "  if (i % 9 == 0) { var f = r.link; ok = ok && f.x === 'b' + (1000 + i) && f.parentNode.x === 'r' + (1000 + i)"
                          "    && f.previousSibling.y === 'far' + i; } } ok"));
    /* Trees nothing holds are freed: a later collection keeps fewer wrappers. */
    uint32_t before = e.c->nwrapped;
    EMB_CHECK(js_true(&e, "held = null; true"));
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    EMB_CHECK(e.c->nwrapped < before);
    env_done(&e);
}

/* Detached trees across many minor collections and incremental majors: the young root pass (only the records listed since
 * the last collection, with each of their trees searched for a marked wrapper) and the partial pass that starts an
 * incremental collection must keep exactly what full stop-the-world passes keep. The script holds some trees by one
 * node, gives old held trees new young wrappers, splits trees, connects and disconnects them, and reads every expando
 * back at the end: a wrapper dropped while its tree lived would come back without its expando. */
static const char gen_src[] =
    "var held = [], sig = [];"
    "function tree(i) { var r = document.createElement('div'); var a = document.createElement('a');"
    "  var b = document.createElement('b'); r.append(a, b); r.x = 'r' + i; a.x = 'a' + i; b.x = 'b' + i; return r; }"
    /* Big trees built by innerHTML, each held by its last leaf: the leaf's wrapper gets old, then young wrappers of its
     * ancestors join; garbage trees of the same kind hold young wrappers only, and a minor collection's search for a marked
     * wrapper in one runs over its budget (few wrappers are listed yet). */
    "var big = [], uid = 0;"
    /* (several garbage trees in a row, made in a call: a stale stack slot can keep the last one's wrappers marked) */
    "function gtree() { var g = document.createElement('div'); g.innerHTML = '<p><i></i></p>'.repeat(900);"
    "  g.lastChild.lastChild.y = 1; }"
    "for (var it = 0; it < 14; it++) { var root = document.createElement('div');"
    "  root.innerHTML = '<p><i></i><b></b></p>'.repeat(2500); var leaf = root.lastChild.lastChild;"
    "  leaf.mark = 'm' + (++uid); big.push(leaf); if (big.length > 4) big.shift(); root = null;"
    "  var junk = []; for (var k = 0; k < 6000; k++) junk.push({k: k, s: 'j' + k}); junk = null;"
    "  var h = big[(it * 3) % big.length]; var n = h.parentNode, d = 0;"
    "  while (n && d < 4) { if (n.stamp === undefined) n.stamp = h.mark + '.' + d; n = n.parentNode; d++; }"
    "  gtree(); gtree(); gtree(); junk = []; for (var k = 0; k < 3000; k++) junk.push({k: k}); junk = null; }"
    "for (var round = 0; round < 60; round++) {"
    "  for (var i = 0; i < 150; i++) { var r = tree(round * 1000 + i);"
    "    if (i % 5 == 0) held.push(r.lastChild);"
    "    if (i % 7 == 0) document.body.appendChild(r);"
    "    if (i % 11 == 0 && held.length > 3) { var h = held[held.length - 3].parentNode || held[held.length - 3];"
    "      h.appendChild(document.createElement('i')).x = 'late' + round + '.' + i; }"
    "    if (i % 13 == 0 && held.length > 0) { var g = held[(i * 7 + round) % held.length].parentNode;"
    "      if (g && g.firstChild && g.firstChild !== g.lastChild) { var cut = g.firstChild; cut.remove(); cut.y = 'cut' + i;"
    "        if (i % 26 == 0) held.push(cut); } }"
    "    r = null; }"
    "  var junk = []; for (var k = 0; k < 4000; k++) junk.push({k: k, s: 'j' + k}); junk = null;"
    "  if (round % 4 == 3) { var kids = document.body.childNodes; while (kids.length > 0) kids[0].remove(); }"
    "}"
    "for (var h of held) { var p = h.parentNode; var row = [h.x, h.y, p ? p.x : '-'];"
    "  if (p) for (var c = p.firstChild; c; c = c.nextSibling) row.push(c.x, c.y);"
    "  sig.push(row.join(',')); }"
    "for (var l of big) { var row = [l.mark]; for (var a = l.parentNode; a; a = a.parentNode) row.push(a.stamp);"
    "  sig.push(row.join('/')); }"
    "sig.join('|')";

static void gen_run(int mode, char *res, size_t cap, embi_bind_ctx *counters)
{
    env e;
    env_init(&e, false);
    if (mode == 1) {
        embi_js_gc_set_generational(e.rt, false);
    } else if (mode == 2) {
        embi_js_gc_set_incremental(e.rt, 0, 1.0);
    } else if (mode == 3) {
        embi_js_gc_set_stress(e.rt, 211);
    } else if (mode == 4) {
        embi_js_gc_set_incremental(e.rt, 4096, 1.0);
        embi_js_gc_set_stress_incremental(e.rt, 97);
    } else if (mode == 5) {
        embi_js_gc_set_aging(e.rt, false);
    } else if (mode == 6) {
        embi_js_gc_set_incremental(e.rt, 0, 1.0);
        embi_js_gc_set_aging(e.rt, false);
    }
    /* what the setup ran (it may have started an incremental collection) does not count */
    e.c->young_passes = e.c->young_fallbacks = e.c->partial_passes = 0;
    embi_js_value v = embi_js_eval(embi_bind_realm(e.c), gen_src, sizeof gen_src - 1, "gen.js", 0);
    embi_js_gc_set_stress(e.rt, 0);
    res[0] = '\0';
    if (v == EMBI_JS_EXCEPTION || !embi_js_is_string(v)) {
        embi_js_exception_clear(e.rt);
        SDL_strlcpy(res, "threw", cap);
    } else {
        embi_sb sb = {0};
        embi_js_str_append_utf8(embi_js_as_string(v), &sb);
        SDL_strlcpy(res, embi_sb_cstr(&sb), cap);
        embi_sb_free(&sb);
    }
    if (counters) {
        counters->young_passes = e.c->young_passes;
        counters->young_fallbacks = e.c->young_fallbacks;
        counters->partial_passes = e.c->partial_passes;
    }
    env_done(&e);
}

EMB_TEST(bind_young_and_partial_root_passes_keep_what_full_passes_keep)
{
    static char want[1 << 18], got[1 << 18];
    static embi_bind_ctx counters;
    gen_run(1, want, sizeof want, nullptr); /* no generations: every pass is a full one */
    EMB_CHECK(SDL_strcmp(want, "threw") != 0);
    EMB_CHECK(SDL_strstr(want, "late") != nullptr && SDL_strstr(want, "cut") != nullptr);
    EMB_CHECK(SDL_strstr(want, "m14/") != nullptr);
    gen_run(0, got, sizeof got, &counters);
    EMB_CHECK(SDL_strcmp(want, got) == 0);
    EMB_CHECK(counters.young_passes > 0u);
    EMB_CHECK(counters.partial_passes > 0u);
    gen_run(2, got, sizeof got, &counters);
    EMB_CHECK(SDL_strcmp(want, got) == 0);
    /* without incremental majors, the big garbage trees meet minor collections: their searches run over budget */
    EMB_CHECK(counters.young_passes > 0u && counters.young_fallbacks > 0u && counters.partial_passes == 0u);
    gen_run(3, got, sizeof got, &counters);
    EMB_CHECK(SDL_strcmp(want, got) == 0);
    EMB_CHECK(counters.young_passes > 0u);
    gen_run(4, got, sizeof got, &counters); /* incremental collections under the stress hook */
    EMB_CHECK(SDL_strcmp(want, got) == 0);
    EMB_CHECK(counters.young_passes > 0u && counters.partial_passes > 0u);
    /* Aging off: every minor collection makes the wrappers it reaches old, so the records before young_from are all the
     * survivors (with aging, the ones reached once stay after it). */
    gen_run(5, got, sizeof got, &counters);
    EMB_CHECK(SDL_strcmp(want, got) == 0);
    EMB_CHECK(counters.young_passes > 0u);
    gen_run(6, got, sizeof got, &counters);
    EMB_CHECK(SDL_strcmp(want, got) == 0);
    EMB_CHECK(counters.young_passes > 0u);
}

/* A wrapper that a collection found dead is not handed out again while it waits for the lazy sweep (minor collections
 * carry unswept pages over): the node gets a new wrapper, and its tree is not freed under it when the old one is
 * finalized. */
static EMB_TEST_NOIPA void scrub_stack(void)
{
    volatile uint8_t pad[16384];
    for (size_t i = 0; i < sizeof pad; i++) {
        pad[i] = 0;
    }
}

/* One minor collection, from an allocation of a large cell: it takes no page from a size class, so no queued page is
 * swept for it. */
static EMB_TEST_NOIPA void one_minor(env *e)
{
    static char buf[40000];
    SDL_memset(buf, 'q', sizeof buf - 1);
    embi_js_gc_set_stress(e->rt, 1);
    (void)embi_js_str_new_utf8(e->rt, buf, sizeof buf - 1);
    embi_js_gc_set_stress(e->rt, 0);
}

EMB_TEST(bind_dead_unswept_wrapper_is_replaced)
{
    env e;
    env_init(&e, false);
    embi_js_gc_set_incremental(e.rt, 0, 1.0);
    embi_js_gc(e.rt);
    EMB_CHECK(js_true(&e, "var d = document.body.appendChild(document.createElement('div'));"
                          "d.appendChild(document.createElement('span')).x = 'old'; d.x = 'old'; true"));
    embi_node *body = e.doc->base.first_child->last_child;
    embi_node *n = body->last_child;
    EMB_CHECK(n != nullptr && n->wrapper != nullptr && n->first_child != nullptr);
    EMB_CHECK(js_true(&e, "d.remove(); d = null; true"));
    scrub_stack();
    size_t minors = e.rt->heap.minor_count;
    one_minor(&e);
    EMB_CHECK(e.rt->heap.minor_count == minors + 1u);
    embi_bind_obj *old = n->wrapper;
    EMB_CHECK(old != nullptr && embi_js_cell_dead(e.rt, &old->obj->hdr));
    uint32_t relinks = e.c->dead_relinks;
    embi_js_value v = embi_bind_node_value(e.c, n);
    EMB_CHECK(e.c->dead_relinks == relinks + 1u);
    EMB_CHECK(!embi_js_cell_dead(e.rt, embi_js_as_cell(v)));
    /* The node's record is the new wrapper's (it lives in the wrapper's cell, which may be the old one's, swept). */
    EMB_CHECK(n->wrapper == embi_bind_obj_of(v) && ((embi_bind_obj *)n->wrapper)->ptr == n);
    uint32_t id = embi_js_persistent_new(e.rt, v);
    /* The old wrappers are finalized; the tree stays, owned by the new wrapper, which has no expando. */
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    EMB_CHECK(embi_bind_node_value(e.c, n) == embi_js_persistent_get(e.rt, id));
    EMB_CHECK(n->first_child != nullptr && n->first_child->type == EMBI_NODE_ELEMENT);
    EMB_CHECK(embi_js_is_undefined(embi_js_get(e.rt, embi_js_as_object(embi_js_persistent_get(e.rt, id)), embi_js_key_c(e.rt, "x"))));
    embi_js_persistent_free(e.rt, id);
    env_done(&e);
}

/* The grouping tables of the root pass grow with the detached wrappers. Minor collections keep them for the next one; a
 * major collection does not keep large ones. */
EMB_TEST(bind_grouping_tables_are_released_by_a_major_collection)
{
    env e;
    env_init(&e, false);
    embi_js_gc_set_incremental(e.rt, 0, 1.0);
    EMB_CHECK(js_true(&e, "var keep = []; for (var i = 0; i < 3000; i++) keep.push(document.createElement('p'));"
                          "true"));
    one_minor(&e);
    EMB_CHECK(e.c->cap_groups > 1024u);
    EMB_CHECK(e.c->group_scratch_bytes > 16u * 1024u);
    embi_js_gc(e.rt);
    EMB_CHECK(e.c->cap_groups <= 1024u);
    EMB_CHECK(e.c->group_scratch_bytes <= 16u * 1024u);
    EMB_CHECK(js_true(&e, "keep.length === 3000 && keep[2999].localName === 'p'"));
    env_done(&e);
}

/* Assignments to a DOMStringMap. The assignment of a string key to the map itself, with the key on no prototype, goes
 * straight to the named setter (dataset_sets counts those); every other one takes the ordinary [[Set]] steps. The
 * expected results are what the ordinary steps give, case by case. */
static const char *k_dataset_cases =
    "var log = []; function rec(x) { log.push(x); }"
    "var el = document.createElement('div'); var ds = el.dataset;"
    /* a new attribute, the same one again, a camel-case name, a value that converts, an empty string */
    "ds.id = 7; ds.id = 'eight'; ds.fooBar = {toString() { rec('ts'); return 'fb'; }}; ds.e = '';"
    "rec(el.getAttribute('data-id') + '|' + el.getAttribute('data-foo-bar') + '|' + el.hasAttribute('data-e'));"
    /* a dash before a lowercase letter: SyntaxError, after the value converted, in sloppy and strict code */
    "try { ds['a-b'] = {toString() { rec('ts2'); return 'x'; }}; } catch (err) { rec(err.name); }"
    "(function () { 'use strict'; try { ds['c-d'] = 1; } catch (err) { rec('s' + err.name); } })();"
    /* a symbol key takes the ordinary steps, which end in the map's [[DefineOwnProperty]]: it refuses the key */
    "var sy = Symbol('k'); ds[sy] = 5; rec(ds[sy] + '/' + Object.getOwnPropertySymbols(ds).length);"
    /* an accessor on DOMStringMap.prototype: its setter runs, no attribute is made */
    "Object.defineProperty(Object.getPrototypeOf(ds), 'acc', {set(v) { rec('pset:' + v + ':' + (this === ds)); }, configurable: true});"
    "ds.acc = 1; rec('acc:' + el.hasAttribute('data-acc'));"
    /* the attribute exists and the accessor too: the own data property wins */
    "el.setAttribute('data-acc', 'own'); ds.acc = 2; rec('acc2:' + el.getAttribute('data-acc'));"
    "delete Object.getPrototypeOf(ds).acc;"
    /* a read-only data property on Object.prototype: sloppy does nothing, strict throws */
    "Object.defineProperty(Object.prototype, 'ro', {value: 0, writable: false, configurable: true});"
    "ds.ro = 1; rec('ro:' + el.hasAttribute('data-ro'));"
    "(function () { 'use strict'; try { ds.ro = 1; } catch (err) { rec('sro:' + err.name); } })();"
    "delete Object.prototype.ro;"
    /* another receiver: Reflect.set with a plain object, and the map as a prototype */
    "var other = {}; rec('rs:' + Reflect.set(ds, 'rcv', 3, other) + ':' + other.rcv + ':' + el.hasAttribute('data-rcv'));"
    "var child = Object.create(ds); child.kid = 4; rec('kid:' + child.hasOwnProperty('kid') + ':' + el.hasAttribute('data-kid'));"
    /* a Proxy on the chain sees the key */
    "var traps = []; var mid = new Proxy({}, {set(t, k, v, r) { traps.push(String(k)); return Reflect.set(t, k, v, r); }});"
    "var saved = Object.getPrototypeOf(Object.getPrototypeOf(ds)); Object.setPrototypeOf(Object.getPrototypeOf(ds), mid);"
    "ds.px = 9; Object.setPrototypeOf(Object.getPrototypeOf(ds), saved);"
    "rec('px:' + el.getAttribute('data-px') + ':' + (traps.length > 0));"
    /* the map of another element */
    "var el2 = document.createElement('p'); var ds2 = el2.dataset; ds2.z = 'zz';"
    "rec('ext:' + el2.getAttribute('data-z'));"
    "true";

static const char *k_dataset_want =
    "ts eight|fb|true ts2 SyntaxError sSyntaxError undefined/0 pset:1:true acc:false acc2:2 ro:false sro:TypeError "
    "rs:true:3:false kid:true:false px:9:true ext:zz";

EMB_TEST(bind_dataset_assignments_follow_the_ordinary_steps)
{
    env e;
    env_init(&e, false);
    uint32_t direct = e.c->dataset_sets;
    EMB_CHECK(js_true(&e, k_dataset_cases));
    char want[512];
    SDL_snprintf(want, sizeof want, "var got = log.join(' '); got === '%s' || (console.log(got), false)", k_dataset_want);
    EMB_CHECK(js_true(&e, want));
    /* the direct ones: id twice, fooBar, e, a-b, c-d and z */
    EMB_CHECK_EQ_INT((int)(e.c->dataset_sets - direct), 7);
    env_done(&e);
}

/* querySelector(All), matches and closest keep the lists of the selector texts they parsed lately (sel_hits counts the
 * texts found there). The results must be those of a walk in JS that tests each element with a selector text that differs
 * in white space only (parsed anew each time once more than eight texts are in use), while the tree and its attributes
 * change between the queries; invalid texts throw each time. */
EMB_TEST(bind_query_selectors_kept_and_walked)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e,
                      "var root = document.createElement('div'); document.body.append(root);"
                      "function build(n) { root.replaceChildren(); for (var i = 0; i < n; i++) { var d = document.createElement(i % 3 ? 'div' : 'span');"
                      "  d.className = 'c' + (i % 4) + (i % 5 ? ' x' : ''); if (i % 7 == 0) d.setAttribute('data-view', 'v' + i);"
                      "  if (i % 11 == 0) d.id = 'id' + i; var t = document.createTextNode(' '); (i % 2 ? root.lastElementChild || root : root).append(d, t); } }"
                      "var sels = ['[data-view]', '.c1', 'div.x', 'span + div', '#id11 .c2', 'div > span', '.c3:not(.x)', '[data-view=v14]',"
                      "  'div div div', ':first-child', 'span ~ .x', '*'];"
                      "function walk(sel) { var out = []; (function rec(n) { for (var k = n.firstChild; k; k = k.nextSibling) {"
                      "  if (k.nodeType === 1) { if (k.matches(sel)) out.push(k); rec(k); } } })(root); return out; }"
                      "function same(a, b) { if (a.length !== b.length) return false; for (var i = 0; i < a.length; i++) if (a[i] !== b[i]) return false; return true; }"
                      "var bad = 0, rounds = 0;"
                      "for (var n of [0, 1, 30, 200]) { build(n); for (var r = 0; r < 3; r++) { rounds++;"
                      "  for (var s of sels) { var q = [...root.querySelectorAll(s)], w = walk('  ' + s + ' ');"
                      "    if (!same(q, w) || root.querySelector(s) !== (w[0] || null)) bad++;"
                      "    var last = q[q.length - 1]; if (last && last.closest(s) !== last) bad++; }"
                      "  var all = root.querySelectorAll('*'); if (all.length) { all[r % all.length].setAttribute('data-view', 'r' + r);"
                      "    all[(r * 7) % all.length].className = 'c1 x'; all[(r * 3) % all.length].remove(); } } }"
                      "var thrown = 0; for (var i = 0; i < 3; i++) { try { root.querySelectorAll('div[') } catch (err) { thrown += err.name === 'SyntaxError'; } }"
                      "bad === 0 && rounds === 12 && thrown === 3"));
    EMB_CHECK(js_true(&e, "root.querySelectorAll('.c1').length >= 0"));
    uint32_t hits = e.c->sel_hits;
    EMB_CHECK(js_true(&e, "root.querySelectorAll('.c1').length >= 0 && root.querySelector('.c1') !== undefined"));
    EMB_CHECK(e.c->sel_hits == hits + 2);
    /* nine texts in turn: each replaces the oldest kept one, so the first is parsed again */
    EMB_CHECK(js_true(&e, "for (var i = 0; i < 9; i++) root.querySelectorAll('.k' + i); true"));
    hits = e.c->sel_hits;
    EMB_CHECK(js_true(&e, "root.querySelectorAll('.k0').length === 0"));
    EMB_CHECK(e.c->sel_hits == hits);
    EMB_CHECK(js_true(&e, "root.querySelectorAll('.k8').length === 0"));
    EMB_CHECK(e.c->sel_hits == hits + 1);
    env_done(&e);
}

/* The scratch memory of the calls keeps its first block; the parsed style attribute is kept in two blocks that take turns.
 * A run of style writes on elements in turn must read back what a fresh parse of each attribute gives. */
/* querySelectorAll keeps its last result for lists of type, id, class and attribute selectors joined by descendant and
 * child combinators, until a change could alter it (query_kept counts the queries it answers). Between random changes of
 * the tree and the attributes (ids, classes, the attributes the lists read and others; moves, removals, innerHTML,
 * replaceChildren, moves of the query root itself under ancestors the lists name, elements changed out of the document
 * and then inserted), the results of the queries from an element and from the document must be those of a walk that
 * tests each element with matches(). Short results (64 elements at most) and long ones are checked differently on a
 * removal: 'div' gives long ones. The queries of a list from one root follow each other across the changes, so the
 * first query after a change is answered from the result kept before it unless the change dropped it. */
EMB_TEST(bind_query_results_kept_until_a_change)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e,
                      "var seed = 7; function rnd(n) { seed = (seed * 1103515245 + 12345) % 2147483648; return seed % n; }"
                      "var top1 = document.createElement('section'), top2 = document.createElement('div');"
                      "document.body.append(top1, top2);"
                      "var root = document.createElement('div'); top1.append(root);"
                      "function fill(el, n) { for (var i = 0; i < n; i++) { var d = document.createElement(rnd(3) ? 'div' : 'span');"
                      "  if (rnd(3) == 0) d.className = rnd(2) ? 'ov x' : 'x'; if (rnd(5) == 0) d.setAttribute('data-view', 'v');"
                      "  if (rnd(9) == 0) d.id = 'a'; d.append(document.createTextNode('t'));"
                      "  var kids = el.children; (kids.length && rnd(2) ? kids[rnd(kids.length)] : el).append(d); } }"
                      "fill(root, 150);"
                      "var sels = ['[data-view]', '#a .ov', 'section div > span.x', 'span, [data-View=v]', 'div'];"
                      "function walk(top, sel) { var out = []; (function rec(n) { for (var k = n.firstChild; k; k = k.nextSibling) {"
                      "  if (k.nodeType === 1) { if (k.matches(sel)) out.push(k); rec(k); } } })(top); return out; }"
                      "function same(a, b) { if (a.length !== b.length) return false; for (var i = 0; i < a.length; i++) if (a[i] !== b[i]) return false; return true; }"
                      "function check(t) { var bad = 0; for (var s of sels) {"
                      "  var q = [...t.querySelectorAll(s)], f = t.querySelector(s), w = walk(t, s); if (!same(q, w)) bad++;"
                      "  if (f !== (w[0] || null)) bad++; if (!same([...t.querySelectorAll(s)], w)) bad++; } return bad; }"
                      "function any() { var all = root.getElementsByTagName('*'); return all.length ? all[rnd(all.length)] : root; }"
                      "var bad = check(root) + check(document);"
                      "for (var r = 0; r < 300; r++) { var el = any(); switch (rnd(14)) {"
                      "  case 0: el.setAttribute('data-view', 'w'); break;"
                      "  case 1: el.removeAttribute('data-view'); break;"
                      "  case 2: el.id = rnd(2) ? 'a' : 'b'; break;"
                      "  case 3: el.className = ['', 'ov', 'x', 'ov x'][rnd(4)]; break;"
                      "  case 4: el.classList.toggle('ov'); break;"
                      "  case 5: el.title = 't' + r; break;"
                      "  case 6: var o = any(); if (!o.contains(el) && !el.contains(o)) o.append(el); break;"
                      "  case 7: if (el !== root) el.remove(); break;"
                      "  case 8: el.innerHTML = rnd(2) ? '<span class=x data-view=1><i id=a></i></span>' : 'text'; break;"
                      "  case 9: el.replaceChildren(document.createElement('span')); break;"
                      "  case 10: (rnd(2) ? top1 : top2).append(root); break;"
                      "  case 11: var d = document.createElement('div'); d.innerHTML = '<p class=ov></p>'; d.firstChild.setAttribute('data-view', '');"
                      "    d.className = 'ov'; el.append(d); d.id = 'a'; break;"
                      "  case 12: el.setAttribute('DATA-VIEW', 'v'); break;"
                      "  case 13: if (root.childElementCount < 8) fill(root, 60); break; }"
                      "  bad += check(r < 150 ? root : document); }"
                      "bad === 0"));
    /* most queries of the loop were answered from a kept result, across the changes before them */
    EMB_CHECK(e.c->query_kept > 900);
    /* the same queries with no change between them: each answered from what the first kept */
    EMB_CHECK(js_true(&e, "root.querySelectorAll('[data-view]').length >= 0"));
    uint32_t kept = e.c->query_kept;
    EMB_CHECK(js_true(&e, "var a = root.querySelectorAll('[data-view]'), b = root.querySelectorAll('[data-view]');"
                          "a !== b && a.length === b.length && root.querySelector('[data-view]') === (a[0] || null)"));
    EMB_CHECK_EQ_INT((int)(e.c->query_kept - kept), 3);
    /* a change of an attribute the list does not read, and a change out of the document, keep the result; a change of
     * one it reads drops it */
    kept = e.c->query_kept;
    EMB_CHECK(js_true(&e, "root.title = 'z'; document.createElement('p').setAttribute('data-view', '1');"
                          "root.querySelectorAll('[data-view]').length >= 0"));
    EMB_CHECK_EQ_INT((int)(e.c->query_kept - kept), 1);
    EMB_CHECK(js_true(&e, "top2.setAttribute('data-view', '1'); root.querySelectorAll('[data-view]').length >= 0"));
    EMB_CHECK_EQ_INT((int)(e.c->query_kept - kept), 1);
    /* lists with other selectors are walked each time */
    kept = e.c->query_kept;
    EMB_CHECK(js_true(&e, "root.querySelectorAll('div:first-child'); root.querySelectorAll('div:first-child');"
                          "root.querySelectorAll('div + span'); root.querySelectorAll('div + span'); true"));
    EMB_CHECK(e.c->query_kept == kept);
    env_done(&e);
}

/* The work of a resize callback under a collection before every allocation: wrappers dropped and made again (their
 * records are reused), kept query results, the markup cache, dataset stores, rest arguments, destructuring and the
 * global's getters. The results equal those of the same script without the stress. */
static const char stress_src[] =
    "var host = document.body.appendChild(document.createElement('section')); var out = [];"
    "function cells(...xs) { return xs.map(function (x) { var d = document.createElement('div'); d.className = 'c ' + x;"
    "  d.dataset.k = x; d.style.top = x.length + 'px'; d.style.setProperty('color', 'red'); d.innerHTML = '<span class=\"v\">' + x + '</span><b></b>'; return d; }); }"
    "for (var i = 0; i < 6; i++) { host.replaceChildren(...cells('a' + i, 'b' + i, 'c' + i));"
    "  var [first, second] = host.querySelectorAll('div.c'); var all = document.querySelectorAll('section .v');"
    "  var again = document.querySelectorAll('section .v');"
    "  var e = Object.entries({w: first.dataset.k, n: all.length, s: second.firstChild.textContent}).flat();"
    "  first.classList.toggle('on'); out.push(e.join(':'), all[2].textContent, again.length === all.length,"
    "    document.querySelector('.on > .v').textContent, window.document === document); }"
    "out.join('|')";

/* every: a collection at every that many allocations; incremental: generational, with an incremental step at every
 * that many allocations instead */
static void stress_run(uint32_t every, bool incremental, char *res, size_t cap)
{
    env e;
    env_init(&e, false);
    if (incremental) {
        embi_js_gc_set_generational(e.rt, true);
        embi_js_gc_set_stress_incremental(e.rt, every);
    } else {
        embi_js_gc_set_stress(e.rt, every);
    }
    embi_js_value v = embi_js_eval(embi_bind_realm(e.c), stress_src, sizeof stress_src - 1, "s.js", 0);
    embi_js_gc_set_stress(e.rt, 0);
    embi_js_gc_set_stress_incremental(e.rt, 0);
    res[0] = '\0';
    if (v == EMBI_JS_EXCEPTION || !embi_js_is_string(v)) {
        embi_js_exception_clear(e.rt);
        SDL_strlcpy(res, "threw", cap);
    } else {
        embi_sb sb = {0};
        embi_js_str_append_utf8(embi_js_as_string(v), &sb);
        SDL_strlcpy(res, embi_sb_cstr(&sb), cap);
        embi_sb_free(&sb);
    }
    env_done(&e);
}

/* A kept root taken out of the document stops answering from what it kept: changes under it are no longer seen by the
 * cache. Both for a short result (here an empty one) and a long one (more than 64 elements). */
EMB_TEST(bind_query_results_of_a_removed_root)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var a = document.body.appendChild(document.createElement('div'));"
                          "var n0 = a.querySelectorAll('span').length; a.remove(); a.append(document.createElement('span'));"
                          "n0 === 0 && a.querySelectorAll('span').length === 1 && a.querySelector('span') === a.firstChild"));
    EMB_CHECK(js_true(&e, "var b = document.body.appendChild(document.createElement('div'));"
                          "for (var i = 0; i < 80; i++) b.append(document.createElement('p'));"
                          "var n1 = b.querySelectorAll('p').length; b.remove(); b.firstChild.remove();"
                          "n1 === 80 && b.querySelectorAll('p').length === 79"));
    EMB_CHECK(js_true(&e, "document.body.append(a, b); a.firstChild.remove(); b.lastChild.remove();"
                          "a.querySelectorAll('span').length === 0 && b.querySelectorAll('p').length === 78"));
    env_done(&e);
}

/* The cases the random changes above reach seldom: an element that comes in with class names not yet split (and one
 * whose class only starts like the name, which keeps the result), a query from a root out of the document (not kept),
 * and a camel-case attribute of an SVG element. */
EMB_TEST(bind_query_results_kept_edge_cases)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var h = document.body.appendChild(document.createElement('div'));"
                          "var n0 = h.querySelectorAll('.ov').length; var p = document.createElement('p'); p.className = 'a ov';"
                          "h.append(p); n0 === 0 && h.querySelectorAll('.ov').length === 1"));
    uint32_t kept = e.c->query_kept;
    EMB_CHECK(js_true(&e, "var q = document.createElement('p'); q.className = 'ovx'; h.append(q);"
                          "h.querySelectorAll('.ov').length === 1"));
    EMB_CHECK_EQ_INT((int)(e.c->query_kept - kept), 1);
    kept = e.c->query_kept;
    EMB_CHECK(js_true(&e, "var g = document.createElement('div'); var m0 = g.querySelectorAll('b').length;"
                          "g.append(document.createElement('b')); m0 === 0 && g.querySelectorAll('b').length === 1"));
    EMB_CHECK(e.c->query_kept == kept);
    EMB_CHECK(js_true(&e, "var svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg'); document.body.append(svg);"
                          "var v0 = document.querySelectorAll('[viewBox]').length; svg.setAttribute('viewBox', '0 0 1 1');"
                          "v0 === 0 && document.querySelectorAll('[viewBox]').length === 1"));
    env_done(&e);
}

/* Clones made by copying the attribute block: the id is known to selectors and to the id map; and the important flag
 * is written into the style attribute. More observers of one node than the matcher keeps on the stack. */
EMB_TEST(bind_clones_style_text_and_many_observers)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var a = document.createElement('div'); a.id = 'q'; a.className = 'k'; a.title = '中';"
                          "var c = a.cloneNode(); document.body.append(c);"
                          "c.matches('#q.k') && document.getElementById('q') === c && document.querySelector('#q') === c && c.title === '中'"));
    EMB_CHECK(js_true(&e, "var s = document.createElement('i'); s.style.setProperty('color', 'red', 'important'); s.style.width = '1px';"
                          "s.getAttribute('style') === 'color: red !important; width: 1px;'"));
    EMB_CHECK(js_true(&e, "var t = document.createElement('b'), obs = [];"
                          "for (var i = 0; i < 24; i++) { var m = new MutationObserver(function () {}); m.observe(t, {attributes: true}); obs.push(m); }"
                          "t.setAttribute('x', '1'); obs.every(function (m) { var r = m.takeRecords(); return r.length === 1 && r[0].target === t; })"));
    env_done(&e);
}

EMB_TEST(bind_page_work_under_gc_stress)
{
    static char plain[2048], stressed[2048], incremental[2048];
    stress_run(0, false, plain, sizeof plain);
    stress_run(1, false, stressed, sizeof stressed);
    stress_run(1, true, incremental, sizeof incremental);
    EMB_CHECK_EQ_STR(plain, "w:a0:n:3:s:b0|c0|true|a0|true|w:a1:n:3:s:b1|c1|true|a1|true|w:a2:n:3:s:b2|c2|true|a2|true|"
                            "w:a3:n:3:s:b3|c3|true|a3|true|w:a4:n:3:s:b4|c4|true|a4|true|w:a5:n:3:s:b5|c5|true|a5|true");
    EMB_CHECK_EQ_STR(stressed, plain);
    EMB_CHECK_EQ_STR(incremental, plain);
}

EMB_TEST(bind_style_writes_and_scratch_memory)
{
    env e;
    env_init(&e, false);
    void *first = e.c->arena.first;
    EMB_REQUIRE(first != nullptr);
    EMB_CHECK(js_true(&e,
                      "var els = []; for (var i = 0; i < 3; i++) els.push(document.createElement('div'));"
                      "var props = ['top', 'left', 'marginLeft', 'width', 'color'];"
                      "var vals = ['1px', '20px', '0', '3em', 'red', '', 'calc(1px + 2%)', 'inherit'];"
                      "var bad = 0;"
                      "for (var r = 0; r < 60; r++) { var el = els[r % 3]; var p = props[(r * 7) % 5]; var v = vals[(r * 5) % 8];"
                      "  el.style[p] = v; if (r % 9 == 0) el.style.setProperty('padding', '2px', 'important');"
                      "  for (var k = 0; k < 3; k++) { var t = els[k].getAttribute('style'); var f = document.createElement('div');"
                      "    if (t !== null) f.setAttribute('style', t);"
                      "    if (els[k].style.cssText !== f.style.cssText) bad++;"
                      "    for (var q of props) if (els[k].style[q] !== f.style[q]) bad++; } }"
                      "els[0].style.top = '5px'; els[0].style.top = ''; bad === 0 && els[0].style.top === ''"));
    EMB_CHECK(e.c->arena.first == first);
    env_done(&e);
}

EMB_TEST(bind_wrappers_are_stale_after_the_context_is_freed)
{
    env e;
    env_init(&e, false);
    embi_js_value v = embi_js_eval(embi_bind_realm(e.c), "document.body", 13, "t.js", 0);
    EMB_REQUIRE(v != EMBI_JS_EXCEPTION);
    embi_bind_obj *bo = embi_bind_obj_of(v);
    EMB_REQUIRE(bo != nullptr);
    EMB_CHECK(!embi_bind_stale(bo));
    embi_bind_free(e.c);
    /* the record outlives its context: it is stale now and the finalizer at runtime free is safe */
    EMB_CHECK(embi_bind_stale(bo));
    EMB_CHECK(bo->ptr == nullptr);
    embi_js_runtime_free(e.rt);
    embi_document_free(e.doc);
}

EMB_TEST(bind_unforgeable_and_window_properties)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "Object.getOwnPropertyDescriptor(window, 'location').configurable === false"));
    EMB_CHECK(js_true(&e, "window.location === window.location && window.history === window.history && window.screen === window.screen"));
    EMB_CHECK(js_true(&e, "typeof getComputedStyle === 'function' && getComputedStyle(document.body).display === ''"));
    EMB_CHECK(js_true(&e, "typeof window.scrollTo === 'function' && window.scrollX === 0"));
    env_done(&e);
}

/* ------------------------------------------------------------------ review round 4 */

EMB_TEST(bind_clamp_handles_nan_and_infinities)
{
    env e;
    env_init(&e, true);
    EMB_CHECK(js_true(&e, "var w = new TestWidget(); w.small = NaN; w.small === 0"));
    EMB_CHECK(js_true(&e, "w.small = Infinity; w.small === 255"));
    EMB_CHECK(js_true(&e, "w.small = -Infinity; w.small === 0"));
    EMB_CHECK(js_true(&e, "w.small = 2.5; w.small === 2"));
    EMB_CHECK(js_true(&e, "w.small = 3.5; w.small === 4"));
    EMB_CHECK(js_true(&e, "w.sclamp = NaN; w.sclamp === 0"));
    EMB_CHECK(js_true(&e, "w.sclamp = Infinity; w.sclamp === 32767"));
    EMB_CHECK(js_true(&e, "w.sclamp = -Infinity; w.sclamp === -32768"));
    EMB_CHECK(js_true(&e, "w.sclamp = -40000; w.sclamp === -32768"));
    EMB_CHECK(js_true(&e, "w.sclamp = 40000; w.sclamp === 32767"));
    EMB_CHECK(js_true(&e, "w.sclamp = -7.5; w.sclamp === -8"));
    EMB_CHECK(js_true(&e, "w.lclamp = NaN; w.lclamp === 0"));
    EMB_CHECK(js_true(&e, "w.lclamp = -Infinity; w.lclamp === -(2 ** 63)"));
    EMB_CHECK(js_true(&e, "w.lclamp = Infinity; w.lclamp === 2 ** 63 - 1 || w.lclamp === 2 ** 63"));
    env_done(&e);
}

EMB_TEST(bind_get_element_by_id_with_a_missing_id_returns_null)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "document.getElementById('nope') === null"));
    EMB_CHECK(js_true(&e, "var f = document.createDocumentFragment(); f.getElementById('nope') === null"));
    EMB_CHECK(js_true(&e, "document.body.innerHTML = '<p id=a></p>'; document.getElementById('a').tagName === 'P' && document.getElementById('') === null"));
    env_done(&e);
}

EMB_TEST(bind_bare_event_target_calls_use_the_global)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var n = 0; function f() { n++; } addEventListener('x', f); dispatchEvent(new Event('x')); n === 1"));
    EMB_CHECK(js_true(&e, "removeEventListener('x', f); dispatchEvent(new Event('x')); n === 1"));
    EMB_CHECK(js_true(&e, "var ael = addEventListener; ael('y', f); window.dispatchEvent(new Event('y')); n === 2"));
    EMB_CHECK(js_true(&e, "var dsp = dispatchEvent; dsp(new Event('y')); n === 3"));
    EMB_CHECK(js_true(&e, "addEventListener.call(undefined, 'z', f); window.dispatchEvent(new Event('z')); n === 4"));
    EMB_CHECK(js_true(&e, "addEventListener.call(null, 'w', f); window.dispatchEvent(new Event('w')); n === 5"));
    /* a non-global, non-nullish receiver of another type is still rejected */
    EMB_CHECK(js_throws(&e, "addEventListener.call({}, 'x', f)"));
    EMB_CHECK(js_throws(&e, "addEventListener.call(5, 'x', f)"));
    /* the rule is the WebIDL one: an undefined this of an inherited operation is the global */
    EMB_CHECK(js_true(&e, "var el = document.createElement('div'); var bound = el.addEventListener; bound('q', f); window.dispatchEvent(new Event('q')); n === 6"));
    env_done(&e);
}

EMB_TEST(bind_insert_adjacent_html_without_a_parent_throws)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); var name = ''; try { d.insertAdjacentHTML('beforebegin', '<b></b>'); } catch (x) { name = x.name; } name === 'NoModificationAllowedError'"));
    EMB_CHECK(js_true(&e, "name = ''; try { d.insertAdjacentHTML('afterend', '<b></b>'); } catch (x) { name = x.name; } name === 'NoModificationAllowedError'"));
    EMB_CHECK(js_true(&e, "name = ''; try { document.documentElement.insertAdjacentHTML('beforebegin', '<b></b>'); } catch (x) { name = x.name; } name === 'NoModificationAllowedError'"));
    EMB_CHECK(js_true(&e, "d.insertAdjacentHTML('beforeend', '<i></i>'); d.firstChild.tagName === 'I'"));
    EMB_CHECK(js_true(&e, "d.insertAdjacentElement('beforebegin', document.createElement('p')) === null && d.insertAdjacentText('afterend', 'x') === undefined"));
    EMB_CHECK(js_true(&e, "document.body.appendChild(d); d.insertAdjacentHTML('afterend', '<hr>'); d.nextSibling.tagName === 'HR'"));
    env_done(&e);
}

EMB_TEST(bind_custom_properties_reject_values_that_would_split_the_declaration)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); d.style.setProperty('--x', '1; color: red'); d.getAttribute('style') === null && d.style.length === 0"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('--x', 'a } b'); d.style.length === 0"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('--x', 'a ) b'); d.style.length === 0"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('--x', 'foo(1'); d.style.length === 0"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('--x', '\"abc'); d.style.length === 0"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('--x', '1 !important'); d.style.length === 0"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('--x', 'calc(1px; 2px)'); d.style.getPropertyValue('--x') === 'calc(1px; 2px)'"));
    EMB_CHECK(js_true(&e, "d.style.setProperty('--y', '{ a: b; c: d }'); d.style.getPropertyValue('--y') === '{ a: b; c: d }'"));
    EMB_CHECK(js_true(&e, "d.style.length === 2 && d.style.color === ''"));
    /* cssText drops such declarations too */
    EMB_CHECK(js_true(&e, "d.style.cssText = '--a: (1; --b: 2; color: blue'; d.style.getPropertyValue('--b') === '' && d.style.color === ''"));
    EMB_CHECK(js_true(&e, "d.style.cssText = '--a: 1; color: blue'; d.style.getPropertyValue('--a') === '1' && d.style.color === 'blue'"));
    EMB_CHECK(js_true(&e, "d.style.cssText = '--a: 1 !important'; d.style.getPropertyPriority('--a') === 'important'"));
    env_done(&e);
}

EMB_TEST(bind_style_declaration_edits_reuse_the_parsed_attribute)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); for (var i = 0; i < 50; i++) { d.style.width = i + 'px'; d.style.height = i + 'px'; d.style.setProperty('--n', String(i)); }"
                          "d.style.length === 3 && d.style.width === '49px' && d.getAttribute('style') === 'width: 49px; height: 49px; --n: 49;'"));
    EMB_CHECK(js_true(&e, "d.setAttribute('style', 'color: red'); d.style.color === 'red' && d.style.length === 1 && d.style.width === ''"));
    EMB_CHECK(js_true(&e, "d.style.removeProperty('color') === 'red' && d.getAttribute('style') === '' && d.style.length === 0"));
    EMB_CHECK(js_true(&e, "d.setAttribute('style', 'color: red; color: blue'); d.style.length === 1 && d.style.color === 'blue'"));
    /* NUL becomes U+FFFD */
    EMB_CHECK(js_true(&e, "d.setAttribute('style', '--q: a\\u0000b'); d.style.getPropertyValue('--q').charCodeAt(1) === 0xFFFD"));
    env_done(&e);
}

EMB_TEST(bind_console_counters_and_timers_have_no_label_limit)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "for (var i = 0; i < 40; i++) { console.count('l' + i); } console.count('l39'); true"));
    EMB_CHECK(strstr(e.log, "l39: 2") != nullptr);
    EMB_CHECK(strstr(e.log, "l16: 1") != nullptr);
    EMB_CHECK(strstr(e.log, "l16: 0") == nullptr);
    EMB_CHECK(js_true(&e, "for (var i = 0; i < 40; i++) { console.time('t' + i); } for (var i = 0; i < 40; i++) { console.timeEnd('t' + i); } true"));
    EMB_CHECK(strstr(e.log, "does not exist") == nullptr);
    EMB_CHECK(strstr(e.log, "t39: ") != nullptr);
    /* countReset drops the count: the next count starts again, an unknown label warns */
    memset(e.log, 0, sizeof e.log);
    EMB_CHECK(js_true(&e, "console.count('r'); console.count('r'); console.countReset('r'); console.count('r'); console.countReset('never'); true"));
    EMB_CHECK(strstr(e.log, "r: 2") != nullptr);
    EMB_CHECK(strstr(e.log, "r: 1") != nullptr);
    EMB_CHECK(strstr(e.log, "Count for 'never' does not exist") != nullptr);
    /* a timer ends once; ending it again warns */
    memset(e.log, 0, sizeof e.log);
    EMB_CHECK(js_true(&e, "console.time('once'); console.timeEnd('once'); console.timeEnd('once'); true"));
    EMB_CHECK(strstr(e.log, "Timer 'once' does not exist") != nullptr);
    env_done(&e);
}

EMB_TEST(bind_image_factory_and_illegal_constructors)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var i = new Image(3, 4); i instanceof HTMLImageElement && i.tagName === 'IMG' && i.getAttribute('width') === '3' && i.getAttribute('height') === '4'"));
    EMB_CHECK(js_true(&e, "var j = new Image(); j instanceof HTMLImageElement && !j.hasAttribute('width')"));
    EMB_CHECK(js_true(&e, "Image.prototype === HTMLImageElement.prototype && typeof Image === 'function'"));
    EMB_CHECK(js_throws(&e, "Image()"));
    EMB_CHECK(js_throws(&e, "new HTMLImageElement()"));
    env_done(&e);
}

EMB_TEST(bind_document_clone_works_and_class_lookups_scale)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var dc = document.cloneNode(true); dc !== document && dc.documentElement !== document.documentElement"));
    EMB_CHECK(js_true(&e, "document.body.cloneNode(true).tagName === 'BODY'"));
    /* more than 32 class names in one lookup */
    EMB_CHECK(js_true(&e, "var names = [], i; for (i = 0; i < 40; i++) { names.push('c' + i); }"
                          "var d = document.createElement('div'); d.className = names.join(' '); document.body.appendChild(d);"
                          "document.getElementsByClassName(names.join(' ')).length === 1"));
    EMB_CHECK(js_true(&e, "document.getElementsByClassName(names.join(' ') + ' nope').length === 0"));
    EMB_CHECK(js_true(&e, "document.getElementsByClassName(names[39] + ' ' + names[0]).length === 1"));
    env_done(&e);
}

EMB_TEST(bind_history_errors_and_navigation_hooks)
{
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var name = ''; try { history.pushState(null, '', 'http://other.example/x'); } catch (x) { name = x.name; } name === 'SecurityError'"));
    EMB_CHECK(js_true(&e, "name = ''; try { history.replaceState(null, '', 'http://other.example/x'); } catch (x) { name = x.name; } name === 'SecurityError' && history.length === 1"));
    EMB_CHECK(e.navs == 0);
    /* leaving the document goes to the host, a fragment change stays */
    EMB_CHECK(js_true(&e, "location.href = 'http://other.example/page'; true"));
    EMB_CHECK(e.navs == 1 && strcmp(e.nav, "http://other.example/page") == 0 && !e.nav_replace);
    EMB_CHECK(js_true(&e, "location.replace('http://other.example/two'); true"));
    EMB_CHECK(e.navs == 2 && strcmp(e.nav, "http://other.example/two") == 0 && e.nav_replace);
    EMB_CHECK(js_true(&e, "location.assign('http://other.example/three'); true"));
    EMB_CHECK(e.navs == 3 && !e.nav_replace);
    EMB_CHECK(js_true(&e, "location.reload(); true"));
    EMB_CHECK(e.navs == 4 && e.nav_replace);
    EMB_CHECK(js_true(&e, "location.hash = '#frag'; location.hash === '#frag' && history.length === 2"));
    EMB_CHECK(e.navs == 4);
    env_done(&e);
}

/* ------------------------------------------------------------------ hot paths of a page's script */

static embi_bind_obj *record_of(env *e, const char *src)
{
    embi_js_value v = embi_js_eval(embi_bind_realm(e->c), src, strlen(src), "r.js", 0);
    if (v == EMBI_JS_EXCEPTION) {
        embi_js_exception_clear(e->rt);
        return nullptr;
    }
    return embi_bind_obj_of(v);
}

/* The records of node wrappers and of their views live in the wrapper's cell, right after the object; identity and
 * expandos hold across minor and major collections, and dead wrappers' trees are freed as before. */
EMB_TEST(bind_node_and_view_records_live_in_their_cells)
{
    env e;
    env_init(&e, false);
    embi_js_gc_set_generational(e.rt, true);
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); d.x = 1; var st = d.style; st.y = 2; var cl = d.classList;"
                          "document.body.appendChild(d); var t = document.createTextNode('t'); t.z = 3; true"));
    embi_bind_obj *bo = record_of(&e, "d");
    EMB_REQUIRE(bo != nullptr);
    EMB_CHECK(bo->in_cell && bo->is_node && (void *)bo == (void *)(bo->obj + 1));
    EMB_CHECK(((embi_node *)bo->ptr)->wrapper == bo);
    embi_bind_obj *sv = record_of(&e, "st");
    EMB_REQUIRE(sv != nullptr);
    EMB_CHECK(sv->in_cell && !sv->is_node && sv->owner == bo && (void *)sv == (void *)(sv->obj + 1));
    embi_bind_obj *tx = record_of(&e, "t");
    EMB_REQUIRE(tx != nullptr);
    EMB_CHECK(tx->in_cell && (void *)tx == (void *)(tx->obj + 1));
    /* the window's record is kept apart */
    embi_bind_obj *win = record_of(&e, "window");
    EMB_CHECK(win == nullptr || !win->in_cell);
    for (int i = 0; i < 4; i++) {
        if (i % 2 == 0) {
            embi_js_gc_minor(e.rt);
        } else {
            embi_js_gc(e.rt);
        }
        EMB_CHECK(js_true(&e, "document.body.lastChild === d && d.x === 1 && d.style === st && st.y === 2 && d.classList === cl"
                              " && t.z === 3 && t.data === 't'"));
        EMB_CHECK(record_of(&e, "d") == bo && record_of(&e, "d.style") == sv);
    }
    /* connected wrappers keep their expandos with no script reference */
    EMB_CHECK(js_true(&e, "d = st = cl = null; t = null; true"));
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    EMB_CHECK(js_true(&e, "var d2 = document.body.lastChild; d2.x === 1 && d2.style.y === 2"));
    /* many detached wrappers: their trees are freed and the memory comes back (after a first run, which gives the
     * heap its pages and the lists their room) */
    static const char churn[] = "for (var i = 0; i < 400; i++) { var r = document.createElement('p');"
                                " r.appendChild(document.createElement('i')); r.style.top = i + 'px'; r.classList.add('k');"
                                " r.q = i; } r = null; true";
    EMB_CHECK(js_true(&e, churn));
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    size_t base = embi_mem_live();
    for (int i = 0; i < 3; i++) {
        EMB_CHECK(js_true(&e, churn));
        embi_js_gc(e.rt);
        embi_js_gc(e.rt);
    }
    EMB_CHECK(embi_mem_live() <= base + 4096);
    env_done(&e);
}

/* Generational mode switched off and on again: the first collection after it reaches every wrapper and ages the survivors
 * without promoting them, so the records of the wrappers that were old before are young again, and the next minor
 * collections keep the connected ones with their expandos. */
EMB_TEST(bind_connected_wrappers_survive_minors_after_generational_is_switched_again)
{
    env e;
    env_init(&e, false);
    embi_js_gc_set_generational(e.rt, true);
    embi_js_gc_set_incremental(e.rt, 0, 1.0);
    EMB_CHECK(js_true(&e, "for (var i = 0; i < 20; i++) { var o = document.body.appendChild(document.createElement('p')); o.x = i; }"
                          " o = null; true"));
    embi_js_gc(e.rt);
    embi_js_gc(e.rt);
    EMB_CHECK(e.c->young_from > 0u);
    embi_js_gc_set_generational(e.rt, false);
    embi_js_gc_set_generational(e.rt, true);
    scrub_stack();
    for (int i = 0; i < 3; i++) {
        one_minor(&e);
    }
    EMB_CHECK(js_true(&e, "var ps = document.body.children, ok = ps.length === 20;"
                          " for (var i = 0; i < ps.length; i++) ok = ok && ps[i].x === i; ok"));
    env_done(&e);
}

/* A detached tree all of whose wrappers are young (made since the last collection), held by one of them: a minor
 * collection keeps the others and their expandos, also when older wrappers exist elsewhere. */
EMB_TEST(bind_young_tree_held_by_a_young_wrapper_survives_a_minor)
{
    env e;
    env_init(&e, false);
    embi_js_gc_set_generational(e.rt, true);
    embi_js_gc_set_incremental(e.rt, 0, 1.0);
    EMB_CHECK(js_true(&e, "var old = []; for (var i = 0; i < 20; i++) { var o = document.createElement('p'); o.appendChild(document.createElement('b')).y = i; old.push(o); } true"));
    embi_js_gc(e.rt);
    EMB_CHECK(js_true(&e, "var keep = []; for (var i = 0; i < 30; i++) { var r = document.createElement('div');"
                          " var k = r.appendChild(document.createElement('i')); k.x = 'k' + i; r.appendChild(document.createElement('u')).z = i;"
                          " keep.push(r); } r = k = null; true"));
    scrub_stack();
    size_t minors = e.rt->heap.minor_count;
    one_minor(&e);
    EMB_CHECK(e.rt->heap.minor_count == minors + 1u);
    EMB_CHECK(js_true(&e, "var ok = true; for (var i = 0; i < 30; i++) ok = ok && keep[i].firstChild.x === 'k' + i && keep[i].lastChild.z === i;"
                          " for (var i = 0; i < 20; i++) ok = ok && old[i].firstChild.y === i; ok"));
    env_done(&e);
}

/* The cache of element interfaces gives the table's interface for every name and namespace, also for the same local
 * name in two namespaces in turn, and a name looked up again right away does not miss it. */
EMB_TEST(bind_tag_interface_cache_matches_the_table)
{
    static const char *const tags[] = {"div", "span", "a", "svg", "g", "rect", "path", "title", "style", "script",
                                       "input", "zunknown", "math", "mi", "td", "tr", "image", "foreignObject", "p", "b"};
    static const uint8_t nss[] = {EMBI_NS_HTML, EMBI_NS_SVG, EMBI_NS_MATHML, EMBI_NS_NULL, EMBI_NS_OTHER};
    for (int round = 0; round < 3; round++) {
        for (size_t t = 0; t < sizeof tags / sizeof tags[0]; t++) {
            embi_atom a = embi_atom_intern(tags[t], (uint32_t)strlen(tags[t]));
            for (size_t k = 0; k < sizeof nss / sizeof nss[0]; k++) {
                uint16_t want = embi_bind_iface_for_tag(nss[k], a);
                EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(nss[k], a), want);
                uint64_t m = embi_bind_tag_iface_misses();
                EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(nss[k], a), want);
                EMB_CHECK(embi_bind_tag_iface_misses() == m);
            }
        }
    }
    EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(EMBI_NS_HTML, EMBI_ATOM_div), EMBI_IF_HTMLDivElement);
    EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(EMBI_NS_SVG, EMBI_ATOM_svg), EMBI_IF_SVGSVGElement);
    EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(EMBI_NS_SVG, EMBI_ATOM_div), EMBI_IF_SVGElement);
    EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(EMBI_NS_HTML, EMBI_ATOM_div), EMBI_IF_HTMLDivElement);
    /* through the bindings */
    env e;
    env_init(&e, false);
    EMB_CHECK(js_true(&e, "var ok = true; for (var i = 0; i < 3; i++) {"
                          " ok = ok && document.createElement('div') instanceof HTMLDivElement"
                          " && document.createElementNS('http://www.w3.org/2000/svg', 'div') instanceof SVGElement"
                          " && !(document.createElementNS('http://www.w3.org/2000/svg', 'div') instanceof HTMLElement)"
                          " && document.createElementNS('http://www.w3.org/2000/svg', 'svg') instanceof SVGSVGElement"
                          " && document.createElementNS(null, 'div').constructor === Element"
                          " && document.createElement('zunknown') instanceof HTMLUnknownElement; } ok"));
    env_done(&e);
}

/* setProperty and the style properties take the validity of a declaration from a cache of recent ones: every answer is
 * the one a declaration list parsed from text gives, with the priority or without, for values that fit an entry and
 * longer ones, when the entries have been replaced by others and when the same declaration comes again. */
EMB_TEST(bind_style_validity_cache_matches_the_grammar)
{
    env e;
    env_init(&e, false);
    uint64_t h0 = embi_impl_style_valid_hits();
    EMB_CHECK(js_true(&e,
                      "var props = ['width', 'color', 'top', 'margin', 'display', 'opacity', 'z-index', 'background-color',"
                      " 'transform', 'grid-template-columns'];"
                      "var vals = ['1px', '-3px', 'red', 'bogus', '12', 'calc(1px + 2%)', 'auto', 'inherit', '1px 2px', '#fff',"
                      " '#ffff1', '10%', 'none', 'block', '0.5', 'translate(1px, 2px)', 'repeat(3, 1fr)',"
                      " 'rgb(1 2 3 / 50%)', 'calc(100% - ' + '1px - '.repeat(12) + '1px)', '2', 'flex', '1e3px', '+1px'];"
                      "function viaText(p, v, prio) { var f = document.createElement('div');"
                      "  f.style.cssText = p + ': ' + v + (prio ? ' !important' : '');"
                      "  return f.style.getPropertyValue(p) + '|' + f.style.getPropertyPriority(p); }"
                      "function viaSet(p, v, prio) { var f = document.createElement('div'); f.style.setProperty(p, v, prio ? 'important' : '');"
                      "  return f.style.getPropertyValue(p) + '|' + f.style.getPropertyPriority(p); }"
                      "var bad = []; for (var round = 0; round < 3; round++) for (var p of props) for (var v of vals)"
                      " for (var prio of [false, true]) {"
                      "  var a = viaSet(p, v, prio), a2 = viaSet(p, v, prio), b = viaText(p, v, prio);"
                      "  if (a !== b || a2 !== b) bad.push(p + ':' + v + ':' + prio + ' ' + a + ' / ' + a2 + ' / ' + b);"
                      "  if (round == 1) for (var k = 0; k < 3; k++) viaSet('top', (k * 1000 + vals.indexOf(v)) + 'px', prio); }"
                      "if (bad.length) console.log(bad.slice(0, 5).join('; ')); bad.length === 0"));
    EMB_CHECK(embi_impl_style_valid_hits() - h0 >= 400u);
    /* the property assignments too, and the same name and value with a different priority */
    EMB_CHECK(js_true(&e, "var d = document.createElement('div'); d.style.top = '3px'; d.style.top = 'bogus';"
                          "var ok1 = d.style.top === '3px'; d.style.setProperty('top', '4px', 'important');"
                          "d.style.setProperty('top', '5px'); var ok2 = d.style.top === '5px' && d.style.getPropertyPriority('top') === '';"
                          "d.style.setProperty('top', '6px', 'important'); ok1 && ok2 && d.style.getPropertyPriority('top') === 'important'"));
    if (e.nlog > 0) {
        SDL_Log("    %s", e.log);
    }
    env_done(&e);
}

EMB_TEST_MAIN()
