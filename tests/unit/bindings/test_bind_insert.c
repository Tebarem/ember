/*
 * Binding tests: ParentNode.append, prepend and replaceChildren, and ChildNode.before, after and
 * replaceWith, with several arguments. Those first move their node arguments into a new
 * DocumentFragment, so every check has to run before anything moves: a call that throws must
 * leave the tree, live collections and mutation records as they were.
 */
#include "emb_test.h"

#include "bindings/bind.h"
#include "js/js.h"

#include <string.h>

typedef struct env {
    embi_js_runtime *rt;
    embi_document *doc;
    embi_bind_ctx *c;
} env;

/* The shared script: t() builds body > [p > [s, b, q > "x"], o] and observes the document;
 * same(t) checks that nothing changed and no record was queued; bad collects failed cases. */
static const char prelude[] =
    "var bad = [];"
    "var M = ['append', 'prepend', 'replaceChildren'];"
    "function hre(f) {"
    "  try { f(); } catch (e) { return e instanceof DOMException && e.name === 'HierarchyRequestError'; }"
    "  return false;"
    "}"
    "function t() {"
    "  while (document.body.firstChild) document.body.removeChild(document.body.firstChild);"
    "  var r = {p: document.createElement('div'), s: document.createElement('span'),"
    "           b: document.createElement('b'), q: document.createElement('div'),"
    "           o: document.createElement('i')};"
    "  r.q.appendChild(document.createTextNode('x'));"
    "  r.p.appendChild(r.s); r.p.appendChild(r.b); r.p.appendChild(r.q);"
    "  document.body.appendChild(r.p); document.body.appendChild(r.o);"
    "  r.kids = r.p.childNodes;"
    "  r.mo = new MutationObserver(function () {});"
    "  r.mo.observe(document, {childList: true, subtree: true, characterData: true});"
    "  return r;"
    "}"
    "function same(r) {"
    "  var recs = r.mo.takeRecords().length; r.mo.disconnect();"
    "  return recs === 0 && r.kids.length === 3 && r.kids[0] === r.s && r.kids[1] === r.b &&"
    "    r.kids[2] === r.q && r.p.parentNode === document.body && r.q.childNodes.length === 1 &&"
    "    r.q.firstChild.data === 'x' && document.body.childNodes.length === 2 &&"
    "    document.body.firstChild === r.p && document.body.lastChild === r.o &&"
    "    document.documentElement.lastChild === document.body;"
    "}"
    /* Runs target[m](...args) for the named nodes of a fresh t() ('P' is r.p and so on, other
     * strings stay strings) and expects a HierarchyRequestError that changes nothing. */
    "function throws(target, m, args) {"
    "  var r = t();"
    "  var a = args.map(function (x) { return x.length === 1 && x >= 'A' && x <= 'Z' ?"
    "    r[x.toLowerCase()] : x === 'BODY' ? document.body : x; });"
    "  var ok = hre(function () { r[target][m].apply(r[target], a); }) && same(r);"
    "  if (!ok) bad.push(target + '.' + m + '(' + args + ')');"
    "}"
    "function done() {"
    "  if (bad.length) console.log('failed: ' + bad.join(' '));"
    "  return bad.length === 0;"
    "}";

static env env_new(void)
{
    env e = {0};
    e.rt = embi_js_runtime_new();
    e.doc = embi_document_new(true);
    embi_element *html = nullptr;
    embi_element *body = nullptr;
    (void)embi_dom_create_element(e.doc, EMBI_STR("html"), &html);
    (void)embi_append_child(&e.doc->base, &html->base);
    (void)embi_dom_create_element(e.doc, EMBI_STR("body"), &body);
    (void)embi_append_child(&html->base, &body->base);
    e.c = embi_bind_new(e.rt, e.doc);
    return e;
}

/* The binding context goes first, then the runtime, then the document (see bind.h). */
static void env_free(env e)
{
    embi_bind_free(e.c);
    embi_js_runtime_free(e.rt);
    embi_document_free(e.doc);
}

/* Evaluates the prelude and then src, which must yield true. Logs the source otherwise. */
static bool js_true(env e, const char *src)
{
    embi_js_realm *realm = embi_bind_realm(e.c);
    embi_js_value v = embi_js_eval(realm, prelude, strlen(prelude), "prelude.js", 0);
    if (v != EMBI_JS_EXCEPTION) {
        v = embi_js_eval(realm, src, strlen(src), "test.js", 0);
    }
    if (v == EMBI_JS_EXCEPTION) {
        SDL_Log("    js threw: %s", src);
        embi_js_exception_clear(e.rt);
        return false;
    }
    bool ok = v == embi_js_from_bool(true);
    if (!ok) {
        SDL_Log("    js not true: %s", src);
    }
    return ok;
}

EMB_TEST(bind_insert_target_itself_throws_and_changes_nothing)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "M.forEach(function (m) {"
                         "  [['a', 'P'], ['P', 'a'], ['O', 'P'], ['S', 'P'], ['a', 'P', 'O'],"
                         "   ['O', 'S', 'P']].forEach(function (a) { throws('p', m, a); });"
                         "}); done()"));
    env_free(e);
}

EMB_TEST(bind_insert_ancestor_throws_and_changes_nothing)
{
    /* p and body are ancestors of q; q keeps its place and its text, p keeps its children. */
    env e = env_new();
    EMB_CHECK(js_true(e, "M.forEach(function (m) {"
                         "  [['a', 'P'], ['P', 'a'], ['O', 'P'], ['S', 'P'], ['a', 'BODY'],"
                         "   ['O', 'BODY', 'a'], ['Q', 'a']].forEach(function (a) { throws('q', m, a); });"
                         "}); done()"));
    env_free(e);
}

EMB_TEST(bind_insert_child_node_methods_throw_and_change_nothing)
{
    /* before, after and replaceWith insert into the parent, p, which an argument contains. */
    env e = env_new();
    EMB_CHECK(js_true(e, "['before', 'after', 'replaceWith'].forEach(function (m) {"
                         "  [['a', 'P'], ['O', 'P'], ['S', 'P', 'a'], ['B', 'BODY']]"
                         "    .forEach(function (a) { throws('b', m, a); });"
                         "}); done()"));
    env_free(e);
}

EMB_TEST(bind_insert_fragment_holding_the_target_throws_and_changes_nothing)
{
    /* A fragment argument that holds the target, and a template whose contents hold it. */
    env e = env_new();
    EMB_CHECK(js_true(e, "M.forEach(function (m) {"
                         "  var r = t(); r.mo.disconnect();"
                         "  var f = document.createDocumentFragment(), c = document.createElement('a');"
                         "  f.appendChild(c); c.appendChild(document.createTextNode('y'));"
                         "  var mo = new MutationObserver(function () {});"
                         "  mo.observe(f, {childList: true, subtree: true});"
                         "  mo.observe(document, {childList: true, subtree: true});"
                         "  if (!(hre(function () { c[m]('a', f); }) && hre(function () { c[m](r.o, f); }) &&"
                         "        f.firstChild === c && c.childNodes.length === 1 && r.o.parentNode === document.body &&"
                         "        mo.takeRecords().length === 0)) bad.push('fragment ' + m);"
                         "  var tpl = document.createElement('template'), d = document.createElement('div');"
                         "  tpl.content.appendChild(d); document.body.appendChild(tpl);"
                         "  mo.takeRecords();"
                         "  if (!(hre(function () { d[m]('a', tpl); }) && hre(function () { d[m](r.o, tpl); }) &&"
                         "        d.parentNode === tpl.content && tpl.parentNode === document.body &&"
                         "        r.o.parentNode === document.body && mo.takeRecords().length === 0))"
                         "    bad.push('template ' + m);"
                         "  mo.disconnect();"
                         "}); done()"));
    env_free(e);
}

EMB_TEST(bind_insert_text_and_fragment_arguments_still_insert)
{
    /* The checks let valid calls through: strings, a moved node and a fragment's children land in order. */
    env e = env_new();
    EMB_CHECK(js_true(e, "var want = {append: 'SPAN B DIV a I b c1 c2', prepend: 'a I b c1 c2 SPAN B DIV',"
                         "            replaceChildren: 'a I b c1 c2'};"
                         "M.forEach(function (m) {"
                         "  var r = t(), f = document.createDocumentFragment();"
                         "  f.appendChild(document.createTextNode('c1')); f.appendChild(document.createTextNode('c2'));"
                         "  r.p[m]('a', r.o, 'b', f);"
                         "  var got = Array.prototype.map.call(r.p.childNodes, function (n) {"
                         "    return n.nodeType === 3 ? n.data : n.nodeName; }).join(' ');"
                         "  if (got !== want[m] || f.firstChild !== null || r.o.parentNode !== r.p ||"
                         "      r.mo.takeRecords().length === 0) bad.push(m + ': ' + got);"
                         "  r.mo.disconnect();"
                         "}); done()"));
    EMB_CHECK(js_true(e, "var r = t(); r.mo.disconnect();"
                         "r.b.before('a', r.o); r.b.after(r.o, 'z');"
                         "Array.prototype.map.call(r.p.childNodes, function (n) {"
                         "  return n.nodeType === 3 ? n.data : n.nodeName; }).join(' ') === 'SPAN a B I z DIV'"));
    env_free(e);
}

EMB_TEST(bind_insert_document_checks_run_before_anything_moves)
{
    env e = env_new();
    /* A document takes one element and no text: o stays in the body. */
    EMB_CHECK(js_true(e, "M.forEach(function (m) {"
                         "  var r = t(), c = document.createComment('c');"
                         "  if (m !== 'replaceChildren' && !(hre(function () { document[m](r.o, c); }) && same(r) &&"
                         "      c.parentNode === null)) bad.push('second element ' + m);"
                         "  r = t();"
                         "  if (!(hre(function () { document[m]('a', c); }) && same(r))) bad.push('text ' + m);"
                         "  r = t();"
                         "  if (!(hre(function () { document[m](r.o, r.s); }) && same(r))) bad.push('two ' + m);"
                         "}); done()"));
    /* The document element among the arguments leaves first, so it does not count twice. */
    EMB_CHECK(js_true(e, "var r = t(); r.mo.disconnect();"
                         "var h = document.documentElement, c = document.createComment('c');"
                         "document.append(h, c); var ok1 = document.firstChild === h && h.nextSibling === c;"
                         "document.prepend(c, h); var ok2 = document.firstChild === c && c.nextSibling === h;"
                         "document.removeChild(c); ok1 && ok2 && document.documentElement === h &&"
                         "  h.lastChild === document.body && document.body.firstChild === r.p"));
    /* No doctype may follow the element: o stays in the body. */
    EMB_CHECK(js_true(e, "var r = t(), d = document.implementation.createHTMLDocument('');"
                         "d.removeChild(d.documentElement);"
                         "var dt = d.firstChild, c = d.createComment('c');"
                         "dt.nodeType === 10 && hre(function () { d.prepend(r.o, c); }) && same(r) &&"
                         "  d.childNodes.length === 1 && c.parentNode === null"));
    /* A doctype argument cannot go into the fragment: s stays in p. */
    EMB_CHECK(js_true(e, "M.forEach(function (m) {"
                         "  var r = t(), dt = document.implementation.createDocumentType('html', '', '');"
                         "  if (!(hre(function () { r.p[m](r.o, dt); }) && same(r))) bad.push('doctype ' + m);"
                         "}); done()"));
    env_free(e);
}

EMB_TEST(bind_insert_single_argument_forms_still_throw)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "M.forEach(function (m) {"
                         "  throws('p', m, ['P']); throws('q', m, ['P']); throws('q', m, ['BODY']);"
                         "}); done()"));
    env_free(e);
}

EMB_TEST_MAIN()
