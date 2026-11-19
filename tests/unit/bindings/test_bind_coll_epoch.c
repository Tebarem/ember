/*
 * The caches of live collections (impl_coll.c): the kinds whose members depend on the tree and the element names alone
 * (children, childNodes, getElementsByTagName, table rows and cells, images, forms) are refreshed when a child list changes,
 * and keep their list over attribute changes; the kinds that read attributes (getElementsByClassName, links, anchors) follow
 * every attribute change. Named lookups read the attributes when asked, whatever the cache.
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

/* A list of rows whose classes are toggled (as a to-do list's toggle-all does) between child list changes: the collections of
 * the tree read the rows that are there, in order, after each change. */
EMB_TEST(tree_collections_follow_child_list_changes_between_attribute_changes)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "var ul = document.createElement('ul'); document.body.appendChild(ul);"
                         "for (var i = 0; i < 6; i++) { var li = document.createElement('li'); li.textContent = 'r' + i; ul.appendChild(li); }"
                         "var kids = ul.children, nodes = ul.childNodes, lis = document.getElementsByTagName('li');"
                         "kids.length === 6 && nodes.length === 6 && lis.length === 6"));
    /* attribute changes: the members are the same */
    EMB_CHECK(js_true(e, "for (var i = 0; i < 6; i++) kids[i].classList.toggle('done');"
                         "kids.length === 6 && kids[5].className === 'done' && lis[0] === ul.firstChild && nodes[3] === kids[3]"));
    /* then the child lists change: appended, removed, moved, replaced by markup */
    EMB_CHECK(js_true(e, "var x = document.createElement('li'); x.className = 'new'; ul.appendChild(x);"
                         "kids.length === 7 && kids[6] === x && lis.length === 7 && nodes[6] === x"));
    EMB_CHECK(js_true(e, "for (var i = 0; i < 7; i++) kids[i].classList.toggle('done');"
                         "ul.removeChild(ul.firstChild); kids.length === 6 && kids[0].textContent === 'r1' && lis[5] === x"));
    EMB_CHECK(js_true(e, "kids[2].setAttribute('data-x', '1'); ul.insertBefore(x, ul.firstChild);"
                         "kids[0] === x && lis[0] === x && nodes[0] === x && kids.length === 6"));
    EMB_CHECK(js_true(e, "kids[1].id = 'q'; ul.innerHTML = '<li>a</li><li class=b>b</li>'; kids.length === 2 &&"
                         " kids[1].className === 'b' && lis.length === 2 && nodes[0].textContent === 'a'"));
    /* the nodes the markup replaced are gone: nothing names them */
    EMB_CHECK(js_true(e, "for (var i = 0; i < 3; i++) kids[0].classList.toggle('t'); kids[2] === undefined && lis[2] === undefined"));
    env_free(e);
}

/* Tables, images and forms keep to the tree too: rows and cells added and removed between attribute changes. */
EMB_TEST(table_and_document_collections_follow_the_tree)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "var t = document.createElement('table'); document.body.appendChild(t); var b = t.createTBody();"
                         "var rows = t.rows, bodies = t.tBodies, imgs = document.images, forms = document.forms;"
                         "var r = b.insertRow(); var cells = r.cells; r.insertCell(); r.className = 'x';"
                         "rows.length === 1 && cells.length === 1 && bodies.length === 1 && imgs.length === 0"));
    EMB_CHECK(js_true(e, "r.insertCell(); r.setAttribute('title', 't'); b.insertRow(); cells.length === 2 && rows.length === 2"));
    EMB_CHECK(js_true(e, "document.body.appendChild(document.createElement('img')); document.body.appendChild(document.createElement('form'));"
                         "imgs.length === 1 && forms.length === 1"));
    EMB_CHECK(js_true(e, "imgs[0].alt = 'a'; forms[0].id = 'f'; b.deleteRow(0); rows.length === 1 && cells.length === 2 &&"
                         " document.body.removeChild(imgs[0]) && imgs.length === 0"));
    env_free(e);
}

/* The kinds that read attributes follow every attribute change, with no child list change between. */
EMB_TEST(attribute_collections_follow_attribute_changes)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "for (var i = 0; i < 4; i++) { var a = document.createElement('a'); a.textContent = 'a' + i; document.body.appendChild(a); }"
                         "var as = document.getElementsByTagName('a'), done = document.getElementsByClassName('done'),"
                         " links = document.links, anchors = document.anchors;"
                         "done.length === 0 && links.length === 0 && anchors.length === 0"));
    EMB_CHECK(js_true(e, "as[1].classList.add('done'); done.length === 1 && done[0] === as[1]"));
    EMB_CHECK(js_true(e, "as[3].className = 'x done'; done.length === 2 && done[1] === as[3]"));
    EMB_CHECK(js_true(e, "as[1].classList.remove('done'); done.length === 1 && done[0] === as[3]"));
    EMB_CHECK(js_true(e, "as[0].href = '#x'; as[2].setAttribute('name', 'n'); links.length === 1 && anchors.length === 1 &&"
                         " links[0] === as[0] && anchors[0] === as[2]"));
    EMB_CHECK(js_true(e, "as[0].removeAttribute('href'); as[2].removeAttribute('name'); links.length === 0 && anchors.length === 0"));
    env_free(e);
}

/* A named lookup on a collection of the tree reads the ids and names as they are now. */
EMB_TEST(named_lookups_read_the_attributes_now)
{
    env e = env_new();
    EMB_CHECK(js_true(e, "var d = document.createElement('div'); document.body.appendChild(d);"
                         "for (var i = 0; i < 3; i++) d.appendChild(document.createElement('p'));"
                         "var kids = d.children; kids.length === 3 && kids.namedItem('p1') === null"));
    EMB_CHECK(js_true(e, "kids[1].id = 'p1'; kids.namedItem('p1') === kids[1] && kids.p1 === kids[1]"));
    EMB_CHECK(js_true(e, "kids[1].id = 'z'; kids[2].id = 'p1'; kids.namedItem('p1') === kids[2] && kids.namedItem('z') === kids[1]"));
    env_free(e);
}

EMB_TEST_MAIN()
