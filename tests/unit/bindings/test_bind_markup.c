/*
 * Repeated markup and id-scoped queries (impl_element.c): innerHTML set to a string it was set to lately clones the
 * fragment it kept instead of parsing again, when the parse is one a copy reproduces; a query whose selector names a unique
 * id looks at that element's subtree only. Both give what the plain procedures give.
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

static void env_free(env e)
{
    embi_bind_free(e.c);
    embi_js_runtime_free(e.rt);
    embi_document_free(e.doc);
}

static bool js_true(env e, const char *src)
{
    embi_js_value v = embi_js_eval(embi_bind_realm(e.c), src, strlen(src), "test.js", 0);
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

/* The rows of a list, each with the same icon: the first innerHTML parses, the others clone; every row has its own nodes,
 * equal to what a parse gives (names, namespaces, attributes in order with their case, text). */
EMB_TEST(repeated_markup_is_parsed_once_and_cloned)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "var icon = '<svg class=\"icon \" viewBox=\"0 0 16 16\" aria-hidden=\"true\"><path d=\"M5 3.5v9l7-4.5z\" "
                         "fill=\"currentColor\"/><linearGradient id=g><stop offset=0 /></linearGradient>t&amp;x<!--c--></svg>';"
                         "var rows = []; for (var i = 0; i < 20; i++) { var s = document.createElement('span'); s.innerHTML = icon;"
                         " document.body.appendChild(s); rows.push(s); } true"));
    EMB_CHECK(e.c->frag_misses == 1);
    EMB_CHECK(e.c->frag_hits == 19);
    /* the reference: the same markup parsed under a context that is never kept (a template's contents parse anew) */
    EMB_CHECK(js_true(e, "var t = document.createElement('template'); t.innerHTML = icon; var ref = t.content.firstChild;"
                         "rows.every(function (s) { return s.innerHTML === t.innerHTML; })"));
    EMB_CHECK(js_true(e, "rows.every(function (s) { var g = s.firstChild; return g.namespaceURI === 'http://www.w3.org/2000/svg' &&"
                         " g.localName === 'svg' && g.getAttribute('viewBox') === '0 0 16 16' && g.attributes[1].name === 'viewBox' &&"
                         " g.children[1].localName === 'linearGradient' && g.childNodes[2].data === 't&x' &&"
                         " g.childNodes[3].nodeType === 8 && g.firstChild.attributes.length === 2; })"));
    /* each row has its own nodes: a change to one leaves the others and the next copies as they were */
    EMB_CHECK(js_true(e, "rows[3].firstChild.firstChild.setAttribute('d', 'M0 0'); rows[3].firstChild.setAttribute('class', 'x');"
                         "rows[4].firstChild.firstChild.getAttribute('d') === 'M5 3.5v9l7-4.5z' && rows[3].firstChild !== rows[4].firstChild"));
    EMB_CHECK(js_true(e, "var n = document.createElement('span'); n.innerHTML = icon; n.innerHTML === t.innerHTML &&"
                         " n.firstChild.getAttribute('class') === 'icon '"));
    EMB_CHECK(e.c->frag_hits == 20);
    /* the copies are found by the document as parsed nodes are: by id, by selector */
    EMB_CHECK(js_true(e, "document.querySelectorAll('span svg > path').length === 20 && document.getElementById('g') !== null"));
    env_free(e);
}

/* Markup the parser treats in a way a copy does not reproduce is parsed every time: scripts, styles, templates, form
 * controls, custom elements, event handler and is attributes, tables. So is markup under a context that does not parse as
 * the body does, and markup set on an element of another document. */
EMB_TEST(markup_with_special_parsing_is_parsed_each_time)
{
    env e = env_new();
    static const char *const marks[] = {
        "<script>var z = 1;</script>", "<style>p{}</style>", "<template><b>x</b></template>", "<input value=a>",
        "<x-foo>a</x-foo>", "<span onclick=\"f()\">a</span>", "<b is=x-b>a</b>", "<table><tr><td>a</td></tr></table>",
        "<img src=a.png>", "<svg><foreignObject><div>a</div></foreignObject></svg>", "<svg><script>1</script></svg>",
        "<a href=x>a</a>", "<button>b</button>", "<select><option>a</option></select>", "<textarea>a</textarea>",
    };
    for (uint32_t i = 0; i < sizeof marks / sizeof marks[0]; i++) {
        char src[512];
        SDL_snprintf(src, sizeof src, "var d = document.createElement('div'); d.innerHTML = '%s'; d.innerHTML = '%s';"
                                      " var r = document.createElement('div'); r.innerHTML = '%s'; d.innerHTML === r.innerHTML",
                     marks[i], marks[i], marks[i]);
        EMB_CHECK(js_true(e, src));
    }
    EMB_CHECK(e.c->frag_hits == 0);
    /* contexts: a table row, a list box, a text area, a title, a template parse their own way */
    uint32_t misses = e.c->frag_misses;
    EMB_CHECK(js_true(e, "['tr', 'select', 'textarea', 'title', 'template', 'table', 'td', 'ul', 'button'].every(function (n) {"
                         " var x = document.createElement(n); x.innerHTML = '<b>q</b>'; x.innerHTML = '<b>q</b>'; return true; })"));
    EMB_CHECK(e.c->frag_hits == 0 && e.c->frag_misses == misses);
    /* another document: a parsed one */
    EMB_CHECK(js_true(e, "var o = new DOMParser().parseFromString('<p>x</p>', 'text/html'); var p = o.createElement('span');"
                         "p.innerHTML = '<b>q</b>'; p.innerHTML = '<b>q</b>'; p.firstChild.ownerDocument === o"));
    EMB_CHECK(e.c->frag_hits == 0);
    env_free(e);
}

/* More strings than the cache holds: the oldest is parsed again, and every result is still right. */
EMB_TEST(markup_cache_keeps_the_latest_strings)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "var d = document.createElement('div'); for (var i = 0; i < 20; i++) d.innerHTML = '<b>' + i + '</b>';"
                         "d.innerHTML === '<b>19</b>'"));
    EMB_CHECK(e.c->frag_misses == 20 && e.c->frag_hits == 0);
    EMB_CHECK(js_true(e, "d.innerHTML = '<b>19</b>'; d.innerHTML = '<b>2</b>'; d.innerHTML === '<b>2</b>'"));
    EMB_CHECK(e.c->frag_hits == 1 && e.c->frag_misses == 21);
    /* the same text under a different context element: its own entry */
    EMB_CHECK(js_true(e, "var s = document.createElement('span'); s.innerHTML = '<b>19</b>'; s.innerHTML === '<b>19</b>'"));
    EMB_CHECK(e.c->frag_hits == 1 && e.c->frag_misses == 22);
    env_free(e);
}

/* The markup is compared as the string holds it: text beyond Latin-1 (UTF-16) is kept and found like the rest, and a
 * string that differs in one code unit, or only past the first 256, is another entry. */
EMB_TEST(markup_cache_compares_the_code_units)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "var w = '<b title=\"中文\">é中</b>'; var d = document.createElement('div');"
                         "d.innerHTML = w; d.innerHTML = w; var r = document.createElement('template'); r.innerHTML = w;"
                         "d.innerHTML === r.innerHTML && d.firstChild.title === '中文' && d.firstChild.textContent === 'é中'"));
    EMB_CHECK(e.c->frag_hits == 1 && e.c->frag_misses == 1);
    EMB_CHECK(js_true(e, "d.innerHTML = '<b title=\"中斈\">é中</b>'; d.firstChild.title === '中斈' &&"
                         " (d.innerHTML = '<i>é</i>', d.innerHTML = '<i>è</i>', d.textContent === 'è')"));
    EMB_CHECK(e.c->frag_hits == 1 && e.c->frag_misses == 4);
    env_free(e);
}

/* A context of another document (made by the page, HTML or XML) gets a fragment parsed for it: in that document, and
 * by the XML rules for an XML one (as markup that was never kept is), though the same markup is kept for this one. */
EMB_TEST(markup_cache_is_for_the_page_document_only)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "var d = document.createElement('div'); d.innerHTML = '<br>'; d.innerHTML = '<br>';"
                         "var h = document.implementation.createHTMLDocument(''); var x = h.createElement('div');"
                         "x.innerHTML = '<br>'; x.firstChild.ownerDocument === h"));
    uint32_t hits = e.c->frag_hits;
    EMB_CHECK(hits == 1);
    EMB_CHECK(js_true(e, "var xd = new DOMParser().parseFromString('<r xmlns=\"http://www.w3.org/1999/xhtml\"/>', 'application/xml');"
                         "function r(m) { var y = xd.createElementNS('http://www.w3.org/1999/xhtml', 'div');"
                         "  try { y.innerHTML = m; return 'ok ' + y.childNodes.length + ' ' + (!y.firstChild || y.firstChild.ownerDocument === xd); }"
                         "  catch (err) { return err.name; } }"
                         "var a = r('<br>'), b = r('<br >'); a === b"));
    EMB_CHECK(e.c->frag_hits == hits);
    env_free(e);
}

/* A context bound to another document: the fragments kept from the first are not used for the second. */
EMB_TEST(markup_cache_follows_the_document_of_the_context)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "var d = document.createElement('div'); d.innerHTML = '<b>q</b>'; true"));
    EMB_CHECK(e.c->frag_misses == 1);
    embi_document *two = embi_document_new(true);
    embi_element *html = nullptr;
    (void)embi_dom_create_element(two, EMBI_STR("html"), &html);
    (void)embi_append_child(&two->base, &html->base);
    embi_bind_attach_doc(e.c, two);
    EMB_CHECK(js_true(e, "var x = document.createElement('div'); x.innerHTML = '<b>q</b>';"
                         " x.firstChild.ownerDocument === document && x.ownerDocument === document"));
    EMB_CHECK(e.c->frag_hits == 0 && e.c->frag_misses == 2);
    embi_bind_attach_doc(e.c, e.doc);
    embi_document_unobserve(two, e.c);
    /* The context still lists the wrappers of x and its child, which are nodes of the second document: it is freed
     * first, so that it lets go of them while they exist. */
    env_free(e);
    embi_document_free(two);
}

/* A selector that names a unique id: the query looks at that element's subtree (or at it alone when the subject names the
 * id) and gives what a walk of the whole tree gives. A shared id, a sibling combinator to the right of the id, quirks mode or
 * a root inside the element: the whole subtree of the root, as before. */
EMB_TEST(queries_with_a_unique_id_look_at_its_subtree)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "document.body.innerHTML = '<p class=o>0</p><div id=v><p class=o>1</p><div><p class=o>2</p></div>"
                         "<i class=o>3</i></div><p class=o>4</p><section id=w><b class=o>5</b></section>'; true"));
    uint32_t q0 = e.c->query_scoped;
    EMB_CHECK(js_true(e, "var a = document.querySelectorAll('#v .o'); a.length === 3 && a[0].textContent === '1' &&"
                         " a[1].textContent === '2' && a[2].textContent === '3'"));
    EMB_CHECK(js_true(e, "var b = document.querySelectorAll('#v > .o'); b.length === 2 && b[1].textContent === '3'"));
    EMB_CHECK(js_true(e, "document.querySelector('body #v div .o').textContent === '2' && document.querySelector('#v').id === 'v' &&"
                         " document.querySelector('div#v.o') === null && document.querySelectorAll('section#w').length === 1"));
    EMB_CHECK(js_true(e, "document.body.querySelectorAll('#v .o').length === 3 && document.querySelector('#w b').textContent === '5'"));
    EMB_CHECK(e.c->query_scoped - q0 == 8);
    /* not scoped: the selector reaches past a sibling combinator, a list, a root inside the element, an unknown id */
    q0 = e.c->query_scoped;
    EMB_CHECK(js_true(e, "document.querySelectorAll('#v + .o').length === 1 && document.querySelectorAll('#v ~ * .o').length === 1 &&"
                         " document.querySelectorAll('#v .o, #w .o').length === 4 && document.getElementById('v').firstChild"
                         ".parentNode.querySelectorAll('#v .o').length === 3 && document.querySelectorAll('#nope .o').length === 0"));
    EMB_CHECK(e.c->query_scoped == q0);
    EMB_CHECK(js_true(e, "document.querySelector('#v div').querySelectorAll('#v .o').length === 1"));
    EMB_CHECK(e.c->query_scoped == ++q0); /* the first query only */
    /* a second element with the id: both subtrees */
    EMB_CHECK(js_true(e, "var x = document.createElement('div'); x.id = 'v'; x.innerHTML = '<p class=o>6</p>';"
                         "document.body.appendChild(x); var c = document.querySelectorAll('#v .o');"
                         "c.length === 4 && c[3].textContent === '6' && document.querySelector('#v .o').textContent === '1'"));
    EMB_CHECK(e.c->query_scoped == q0);
    /* it goes: one again */
    EMB_CHECK(js_true(e, "x.remove(); document.querySelectorAll('#v .o').length === 3"));
    EMB_CHECK(e.c->query_scoped == q0 + 1);
    /* quirks mode: ids compare without case, the map does not tell */
    EMB_CHECK(js_true(e, "var qd = new DOMParser().parseFromString('<div id=v><p class=o>a</p></div><div id=V><p class=o>b</p>"
                         "</div>', 'text/html'); qd.compatMode === 'BackCompat' && qd.querySelectorAll('#v .o').length === 2"));
    EMB_CHECK(e.c->query_scoped == q0 + 1);
    /* the id moves to another element by an attribute change, and by a move of the element */
    EMB_CHECK(js_true(e, "document.getElementById('v').id = 'u'; document.querySelector('section').id = 'v';"
                         "var d = document.querySelectorAll('#v .o'); d.length === 1 && d[0].textContent === '5'"));
    EMB_CHECK(js_true(e, "var s = document.getElementById('v'); document.getElementById('u').appendChild(s);"
                         "document.querySelectorAll('#u .o').length === 4 && document.querySelectorAll('#v .o').length === 1"));
    env_free(e);
}

/* The id map stays right while subtrees without an id come and go (the map is only rebuilt when one with an id does). */
EMB_TEST(id_map_follows_subtrees_with_and_without_ids)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "document.body.innerHTML = '<div id=list></div><p id=t>t</p>'; var l = document.getElementById('list');"
                         "for (var k = 0; k < 3; k++) { var f = document.createDocumentFragment();"
                         " for (var i = 0; i < 10; i++) { var r = document.createElement('div'); r.className = 'row';"
                         "  r.innerHTML = '<span>' + i + '</span>'; f.appendChild(r); } l.replaceChildren(f); }"
                         "document.getElementById('t').textContent === 't' && l.children.length === 10"));
    EMB_CHECK(js_true(e, "var r = document.createElement('div'); r.innerHTML = '<b id=deep>d</b>'; l.appendChild(r);"
                         "document.getElementById('deep') !== null && document.querySelector('#deep').textContent === 'd'"));
    EMB_CHECK(js_true(e, "l.replaceChildren(); document.getElementById('deep') === null && document.querySelector('#deep') === null"));
    EMB_CHECK(js_true(e, "var q = document.createElement('i'); q.id = 't'; l.appendChild(q);"
                         "document.getElementById('t') === q && document.querySelector('#t') === q && document.querySelectorAll('#t').length === 2"));
    EMB_CHECK(js_true(e, "document.querySelector('p').remove(); document.getElementById('t') === q &&"
                         " document.querySelector('#t') === q"));
    env_free(e);
}

EMB_TEST_MAIN()
