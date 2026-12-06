/*
 * Binding tests: rows built from scratch and swapped in, as a page's tree view does on each frame (createElement,
 * className, innerHTML, dataset, classList.toggle, style setters, addEventListener, append, replaceChildren). Each
 * shortcut those calls take is checked twice: its counter shows it was taken, and the page that results (the tree,
 * the attributes as read back, the style text, the listeners, the mutation records) equals what calls that cannot take
 * it give. Then the cases where it must not be taken: an observer, a NodeIterator, focus, a node script keeps, live
 * collections of the inserted elements, form control state, and the style attribute after each kind of setter.
 */
#include "emb_test.h"

#include "bindings/bind.h"
#include "bindings/impl_input.h"
#include "dom/dom.h"
#include "dom/mutation.h"
#include "js/js.h"

#include <string.h>

typedef struct env {
    embi_js_runtime *rt;
    embi_document *doc;
    embi_bind_ctx *c;
} env;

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
    embi_impl_input_ready();
    return e;
}

/* The binding context goes first, then the runtime, then the document (see bind.h). */
static void env_free(env e)
{
    embi_bind_free(e.c);
    embi_js_runtime_free(e.rt);
    embi_document_free(e.doc);
}

/* The shared script. build(slow) makes 32 rows in a fragment the way the page does, or with calls that take none of the
 * shortcuts (appendChild one node at a time, setAttribute, setProperty, contains then add or remove), and swaps them
 * into #spacer; snap() describes #spacer: its markup, each element's style text and dataset, and the clicks heard. */
static const char prelude[] =
    "var bad = [];"
    "function eq(what, a, b) { if (a !== b) bad.push(what + ': ' + a + ' / ' + b); }"
    "function done() { if (bad.length) console.log('failed: ' + bad.join(' | ')); return bad.length === 0; }"
    "var spacer = document.createElement('div'); spacer.id = 'spacer'; document.body.append(spacer);"
    "var heard = [];"
    "function icon(cls) {"
    "  return '<svg class=\"icon ' + cls + '\" viewBox=\"0 0 16 16\" aria-hidden=\"true\"><path d=\"M2 2h12v12H2z\"/></svg>';"
    "}"
    "function row(i, slow) {"
    "  var r = document.createElement('div');"
    "  r.className = 'tree-row' + (i % 3 ? '' : ' alt');"
    "  var ic = document.createElement('span'); ic.className = 'ic'; ic.innerHTML = icon('k' + (i % 4));"
    "  var label = document.createElement('span'); label.className = 'label';"
    "  var t = document.createTextNode('node ' + i);"
    "  var badge = document.createElement('i');"
    "  if (slow) {"
    "    r.setAttribute('data-id', 'n' + i); r.setAttribute('data-depth', String(i % 5));"
    "    var has = r.classList.contains('alt');"
    "    if (i % 2 && !has) r.classList.add('alt'); else if (!(i % 2) && has) r.classList.remove('alt');"
    "    r.style.setProperty('top', (i * 22) + 'px'); r.style.setProperty('margin-left', (i % 5 * 12) + 'px');"
    "    label.appendChild(t); r.appendChild(ic); r.appendChild(label); r.appendChild(badge);"
    "  } else {"
    "    r.dataset.id = 'n' + i; r.dataset.depth = String(i % 5);"
    "    r.classList.toggle('alt', i % 2 === 1);"
    "    r.style.top = (i * 22) + 'px'; r.style.marginLeft = (i % 5 * 12) + 'px';"
    "    label.append(t); r.append(ic, label, badge);"
    "  }"
    "  var n = i % 7 === 0 ? 6 : 1;"
    "  for (var k = 0; k < n; k++) (function (k) {"
    "    r.addEventListener('click', function () { heard.push(i + '.' + k); });"
    "  })(k);"
    "  return r;"
    "}"
    "function build(slow) {"
    "  var rows = [];"
    "  for (var i = 0; i < 32; i++) rows.push(row(i, slow));"
    "  if (slow) { var f = document.createDocumentFragment(); rows.forEach(function (r) { f.appendChild(r); });"
    "             spacer.replaceChildren(f); }"
    "  else spacer.replaceChildren.apply(spacer, rows);"
    "  return rows;"
    "}"
    "function snap() {"
    "  heard = [];"
    "  var out = [spacer.innerHTML];"
    "  spacer.querySelectorAll('*').forEach(function (x) {"
    "    out.push(x.localName + '{' + (x.style ? x.style.cssText : '') + '}' + JSON.stringify(Object.assign({}, x.dataset)));"
    "  });"
    "  for (var c = spacer.firstChild; c; c = c.nextSibling) c.dispatchEvent(new Event('click'));"
    "  out.push(heard.join(','));"
    "  return out.join('\\n');"
    "}"
    "function recs(list) {"
    "  return list.map(function (r) { return r.type + ':' + r.target.localName + ':' + r.addedNodes.length + ':' +"
    "    r.removedNodes.length + ':' + (r.attributeName || ''); }).join(' ');"
    "}";

static bool js_true(env e, const char *src)
{
    embi_js_realm *realm = embi_bind_realm(e.c);
    embi_js_value v = embi_js_eval(realm, src, strlen(src), "test.js", 0);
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

static env env_rows(void)
{
    env e = env_new();
    embi_js_value v = embi_js_eval(embi_bind_realm(e.c), prelude, strlen(prelude), "prelude.js", 0);
    if (v == EMBI_JS_EXCEPTION) {
        SDL_Log("    prelude threw");
        embi_js_exception_clear(e.rt);
    }
    return e;
}

typedef struct counts {
    uint64_t quiet, frag_moves, inserts, unheld, plain;
    uint32_t toggles, style_hits;
} counts;

static counts counts_now(env e)
{
    return (counts){embi_dom_quiet_appends(), embi_dom_unreported_fragment_moves(), embi_dom_unreported_inserts(),
                    embi_mut_unheld_skips(), embi_dom_plain_attr_sets(), e.c->toggle_quick, e.c->style_cache_hits};
}

EMB_TEST(bind_rows_built_with_the_shortcuts_equal_the_slow_calls)
{
    env e = env_rows();
    /* The page watches the body as the editor does: the rows are built out of the document, under no observer. */
    EMB_CHECK(js_true(e, "var mo = new MutationObserver(function () {});"
                         "mo.observe(document.body, {childList: true, subtree: true, attributes: true}); true"));
    EMB_CHECK(js_true(e, "build(true); mo.takeRecords(); true"));
    counts a = counts_now(e);
    EMB_CHECK(js_true(e, "build(true); var slow = snap(); var slow_recs = recs(mo.takeRecords()); true"));
    counts b = counts_now(e);
    EMB_CHECK(js_true(e, "build(false); var fast = snap(); var fast_recs = recs(mo.takeRecords()); true"));
    counts d = counts_now(e);
    /* the slow calls take none of the shortcuts that are theirs to avoid */
    EMB_CHECK_EQ_INT((int)(b.quiet - a.quiet), 0);
    EMB_CHECK_EQ_INT((int)(b.toggles - a.toggles), 0);
    /* the page's calls take each of them */
    EMB_CHECK((d.quiet - b.quiet) >= 32u * 3u);       /* r.append(ic, label, badge) */
    /* the fragments of r.append(ic, label, badge) and spacer.replaceChildren(...rows); innerHTML's in both */
    EMB_CHECK_EQ_INT((int)((d.frag_moves - b.frag_moves) - (b.frag_moves - a.frag_moves)), 32 + 1);
    EMB_CHECK((d.inserts - b.inserts) >= 32u);        /* insertions into the rows before they are connected */
    EMB_CHECK((d.unheld - b.unheld) >= 32u);          /* changes of rows under no observer */
    EMB_CHECK((d.toggles - b.toggles) >= 10u);        /* toggle('alt', force) where alt is as forced */
    EMB_CHECK((d.plain - b.plain) >= 32u * 4u);       /* class, data-*, style */
    EMB_CHECK((d.style_hits - b.style_hits) >= 32u);  /* style.marginLeft after style.top */
    /* and the page is the same */
    EMB_CHECK(js_true(e, "eq('page', fast, slow); eq('records', fast_recs, slow_recs);"
                         "eq('one record', fast_recs, 'childList:div:32:32:'); done()"));
    env_free(e);
}

EMB_TEST(bind_rows_toggle_with_force_leaves_the_text_as_it_is)
{
    /* toggle(token, force) where the token is already as forced changes nothing, not even the white space or the
     * duplicates of the attribute's text, and queues no record; other cases take the full steps. */
    env e = env_rows();
    uint32_t q = e.c->toggle_quick;
    EMB_CHECK(js_true(e, "var x = document.createElement('p'); spacer.append(x);"
                         "x.setAttribute('class', '  a  a\\tb ');"
                         "var mo = new MutationObserver(function () {}); mo.observe(x, {attributes: true});"
                         "var r1 = x.classList.toggle('a', true), r2 = x.classList.toggle('z', false);"
                         "eq('r1', r1, true); eq('r2', r2, false); eq('text', x.getAttribute('class'), '  a  a\\tb ');"
                         "eq('none', mo.takeRecords().length, 0);"
                         "var r3 = x.classList.toggle('z', true); eq('r3', r3, true);"
                         "eq('text2', x.getAttribute('class'), 'a b z'); eq('one', mo.takeRecords().length, 1);"
                         "var r4 = x.classList.toggle('a'); eq('r4', r4, false); eq('text3', x.className, 'b z');"
                         /* no class attribute at all: a false force adds nothing */
                         "var y = document.createElement('p'); y.classList.toggle('q', false);"
                         "eq('absent', y.hasAttribute('class'), false);"
                         /* a token that is a part of one held is not held */
                         "y.className = 'ab ba'; eq('part', y.classList.toggle('a', true), true); eq('added', y.className, 'ab ba a');"
                         "y.classList.toggle('b', false); eq('kept', y.className, 'ab ba a'); done()"));
    EMB_CHECK_EQ_INT((int)(e.c->toggle_quick - q), 4);
    /* a token the quick look cannot judge (white space in it) throws as before */
    EMB_CHECK(js_true(e, "var t = false; try { x.classList.toggle('a b', true); } catch (err) {"
                         "t = err.name === 'InvalidCharacterError'; } t"));
    EMB_CHECK(js_true(e, "var t2 = false; try { x.classList.toggle('', false); } catch (err) {"
                         "t2 = err.name === 'SyntaxError'; } t2"));
    EMB_CHECK_EQ_INT((int)(e.c->toggle_quick - q), 4);
    env_free(e);
}

EMB_TEST(bind_rows_style_read_back_after_each_setter)
{
    /* After each kind of setter, the attribute text and cssText are those a parse of the attribute gives, with the
     * declarations cached or not, for an element in the document and one out of it. */
    env e = env_rows();
    counts a = counts_now(e);
    EMB_CHECK(js_true(e,
                      "var cases = [];"
                      "[true, false].forEach(function (inDoc) {"
                      "  var x = document.createElement('div'); if (inDoc) spacer.append(x);"
                      "  function look(what) {"
                      "    var text = x.getAttribute('style'), css = x.style.cssText;"
                      "    var twin = document.createElement('div'); if (text !== null) twin.setAttribute('style', text);"
                      "    eq(what + ' twin', css, twin.style.cssText); cases.push(what + '=' + text + '|' + css);"
                      "  }"
                      "  x.style.top = '10px'; look('camel');"
                      "  x.style.marginLeft = '4px'; look('camel2');"
                      "  x.style['margin-left'] = '5px'; look('dashed');"
                      "  x.style.setProperty('--left', '7px'); look('custom');"
                      "  x.style.setProperty('color', 'red', 'important'); look('important');"
                      "  x.style.setProperty('Color', 'blue'); look('caseless');"
                      "  eq('color', x.style.color + '/' + x.style.getPropertyPriority('color'), 'blue/');"
                      "  eq('one color', x.getAttribute('style').split('olor').length, 2);"
                      "  x.style.removeProperty('top'); look('removed');"
                      "  x.style.cssText = 'width: 3px; height: 2px'; look('cssText');"
                      "  x.setAttribute('style', 'height: 9px;width:1px'); x.style.height = '8px'; look('attr');"
                      "  x.style.width = ''; look('empty');"
                      "  x.style.top = 'bogus'; look('invalid');"
                      "});"
                      "var want = ['camel=top: 10px;|top: 10px;', 'camel2=top: 10px; margin-left: 4px;|top: 10px; margin-left: 4px;',"
                      "  'dashed=top: 10px; margin-left: 5px;|top: 10px; margin-left: 5px;'];"
                      "for (var i = 0; i < 3; i++) { eq('in ' + i, cases[i], want[i]); eq('out ' + i, cases[i + 11], want[i]); }"
                      "for (var j = 0; j < 11; j++) eq('same ' + j, cases[j], cases[j + 11]);"
                      "done()"));
    counts b = counts_now(e);
    EMB_CHECK((b.style_hits - a.style_hits) > 0u);
    EMB_CHECK((b.plain - a.plain) > 0u);
    env_free(e);
}

EMB_TEST(bind_rows_style_cache_keeps_the_connected_element)
{
    /* Writes to rows out of the document do not push out the parsed style of the element in it that is written on every
     * event; the reads still see the attribute's text when script changes it behind the cache's back. */
    env e = env_rows();
    EMB_CHECK(js_true(e, "var ws = document.createElement('div'); spacer.append(ws); ws.style.setProperty('--left', '1px');"
                         "true"));
    uint32_t h = e.c->style_cache_hits;
    EMB_CHECK(js_true(e, "for (var i = 0; i < 8; i++) { var r = document.createElement('div'); r.style.top = i + 'px';"
                         "  r.style.marginLeft = i + 'px'; }"
                         "ws.style.setProperty('--left', '2px'); eq('ws', ws.getAttribute('style'), '--left: 2px;'); done()"));
    EMB_CHECK_EQ_INT((int)(e.c->style_cache_hits - h), 8 + 1);
    EMB_CHECK(js_true(e, "ws.setAttribute('style', '--left: 1px; top: 3px'); ws.style.setProperty('--left', '5px');"
                         "eq('ws2', ws.getAttribute('style'), '--left: 5px; top: 3px;');"
                         /* texts of the same length, in and out of the document */
                         "var p = document.createElement('p'), q = document.createElement('p'); spacer.append(q);"
                         "[p, q].forEach(function (x) {"
                         "  x.setAttribute('style', 'top: 1px;'); eq('t1', x.style.top, '1px');"
                         "  x.setAttribute('style', 'top: 2px;'); eq('t2', x.style.top, '2px');"
                         "  x.style.left = '3px'; x.setAttribute('style', 'top: 4px; left: 3px;'); eq('t4', x.style.top, '4px');"
                         "}); done()"));
    env_free(e);
}

EMB_TEST(bind_rows_observers_see_what_they_watch)
{
    /* A MutationObserver on a row out of the document, or above it with subtree, gets every record; once rows are taken
     * out, the transient registrations of the observer on #spacer still report changes in them (takeRecords does not end
     * them; the delivery does). */
    env e = env_rows();
    EMB_CHECK(js_true(e,
                      "var old = build(false);"
                      "var r = document.createElement('div'); var mo1 = new MutationObserver(function () {});"
                      "mo1.observe(r, {attributes: true, childList: true, subtree: true});"
                      "r.className = 'a'; r.classList.toggle('b', true); r.classList.toggle('a', true);"
                      "r.style.top = '1px'; r.dataset.k = 'v'; r.append(document.createElement('b'), 'x');"
                      "eq('watched row', recs(mo1.takeRecords()),"
                      "  'attributes:div:0:0:class attributes:div:0:0:class attributes:div:0:0:style attributes:div:0:0:data-k "
                      "childList:div:2:0:');"
                      "var mo2 = new MutationObserver(function () {});"
                      "mo2.observe(spacer, {attributes: true, childList: true, subtree: true});"
                      "build(false);"
                      "old[3].className = 'gone'; old[3].append(document.createElement('u'));"
                      "var got = recs(mo2.takeRecords()).split(' ');"
                      "eq('swap', got[0], 'childList:div:32:32:'); eq('transient attr', got[1], 'attributes:div:0:0:class');"
                      "eq('transient child', got[2], 'childList:div:1:0:'); eq('count', got.length, 3);"
                      "old[4].className = 'later'; eq('after takeRecords', mo2.takeRecords().length, 1);"
                      "done()"));
    env_free(e);
}

EMB_TEST(bind_rows_node_iterator_and_focus_follow_the_swap)
{
    env e = env_rows();
    EMB_CHECK(js_true(e,
                      "build(false);"
                      "var it = document.createNodeIterator(spacer, NodeFilter.SHOW_ELEMENT);"
                      "for (var i = 0; i < 9; i++) it.nextNode();"
                      "var inp = document.createElement('input'); spacer.firstChild.append(inp); inp.focus();"
                      "eq('focused', document.activeElement, inp);"
                      "build(false);"
                      "eq('ref', it.referenceNode, spacer); eq('blurred', document.activeElement, document.body);"
                      "eq('next', it.nextNode(), spacer.firstChild);"
                      "done()"));
    env_free(e);
}

EMB_TEST(bind_rows_nodes_script_keeps_go_on_working)
{
    /* A node of the old rows that script keeps is put back elsewhere: its listeners, attributes and children are
     * intact, and the rows built after it are not disturbed. */
    env e = env_rows();
    EMB_CHECK(js_true(e,
                      "var old = build(false); var kept = old[7]; var label = kept.children[1];"
                      "build(false); document.body.append(kept);"
                      "heard = []; kept.dispatchEvent(new Event('click'));"
                      "eq('listeners', heard.join(','), '7.0,7.1,7.2,7.3,7.4,7.5');"
                      "eq('style', kept.getAttribute('style'), 'top: 154px; margin-left: 24px;');"
                      "eq('label', label.parentNode, kept); eq('text', label.textContent, 'node 7');"
                      "eq('class', kept.className, 'tree-row alt'); eq('data', kept.dataset.id, 'n7');"
                      "eq('icon', kept.querySelector('svg').getAttribute('class'), 'icon k3');"
                      "eq('rows', spacer.children.length, 32); done()"));
    env_free(e);
}

EMB_TEST(bind_rows_inserted_resources_and_form_state)
{
    /* Live collections of the document (scripts, images), <style>, <iframe> and form control state set while the rows
     * are out of the document: the multi-node append and the swap give what the one-node calls give. (The style sheet
     * list and script execution belong to the embedding, which this test does not load.) */
    env e = env_rows();
    EMB_CHECK(js_true(e,
                      "function make(slow) {"
                      "  var r = document.createElement('div');"
                      "  var st = document.createElement('style'); st.textContent = '.q' + (slow ? 1 : 2) + ' { color: red }';"
                      "  var sc = document.createElement('script'); sc.type = 'text/plain'; sc.textContent = 'x';"
                      "  var im = document.createElement('img'); var fr = document.createElement('iframe');"
                      "  var inp = document.createElement('input'); inp.value = 'typed'; var cb = document.createElement('input');"
                      "  cb.type = 'checkbox'; cb.checked = true; var sel = document.createElement('select');"
                      "  var o1 = document.createElement('option'), o2 = document.createElement('option'); sel.append(o1, o2); sel.selectedIndex = 1;"
                      "  if (slow) [st, sc, im, fr, inp, cb, sel].forEach(function (n) { r.appendChild(n); });"
                      "  else r.append(st, sc, im, fr, inp, cb, sel);"
                      "  return r;"
                      "}"
                      "var scripts = document.getElementsByTagName('script'), images = document.getElementsByTagName('img');"
                      "var c0 = scripts.length, i0 = images.length;"
                      "var a = make(true), b = make(false);"
                      "spacer.replaceChildren(a, b);"
                      "eq('scripts', scripts.length - c0, 2);"
                      "eq('images', images.length - i0, 2);"
                      "[a, b].forEach(function (r, k) {"
                      "  var q = r.querySelectorAll('input');"
                      "  eq('value ' + k, q[0].value, 'typed'); eq('checked ' + k, q[1].checked, true);"
                      "  eq('selected ' + k, r.querySelector('select').selectedIndex, 1);"
                      "  eq('frame ' + k, r.querySelector('iframe').isConnected, true);"
                      "});"
                      "eq('markup', a.innerHTML.replace('q1', 'q2'), b.innerHTML);"
                      "spacer.replaceChildren(); eq('scripts gone', scripts.length, c0); done()"));
    env_free(e);
}

EMB_TEST(bind_rows_append_arguments_that_are_not_new)
{
    /* append with nodes that have a parent, repeat, or come from another document takes the full steps: the nodes move,
     * the old parent gets its record, and the order is the arguments' (a repeated node ends at its last place). */
    env e = env_rows();
    uint64_t q0 = embi_dom_quiet_appends();
    EMB_CHECK(js_true(e,
                      "var p = document.createElement('div'); spacer.append(p);"
                      "var a = document.createElement('a'), b = document.createElement('b'), c = document.createElement('i');"
                      "p.append(a, b);"
                      "var mo = new MutationObserver(function () {}); mo.observe(p, {childList: true});"
                      "var host = document.createElement('div');"
                      "var other = document.implementation.createHTMLDocument('').createElement('em');"
                      "host.append(c, a, c, 'txt', other);"
                      "eq('order', host.innerHTML, '<a></a><i></i>txt<em></em>'); eq('left', p.innerHTML, '<b></b>');"
                      "eq('moved', recs(mo.takeRecords()), 'childList:div:0:1:');"
                      "eq('adopted', other.ownerDocument, document);"
                      /* a fragment script holds: its live child list sees it emptied */
                      "var f = document.createDocumentFragment(); f.append(document.createElement('a'), 'y');"
                      "var kids = f.childNodes; eq('before', kids.length, 2); host.append(f);"
                      "eq('emptied', kids.length, 0); eq('first', f.firstChild, null); done()"));
    /* 'txt' and c are new and parentless the first time; a, the second c, and other are not */
    EMB_CHECK(embi_dom_quiet_appends() - q0 >= 2u);
    env_free(e);
}

EMB_TEST_MAIN()
