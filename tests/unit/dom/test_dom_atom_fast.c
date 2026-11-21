/* The DOM's atom lookups without the atom table's lock (atoms.c): the static names from their own table, the other
 * names of up to 16 bytes from a cache of the thread. Every answer must be the atom table's. Also the names an element's
 * attributes are noted by (attr.c), read once per name, and setAttribute's single lookup of a name without a colon. */
#include "emb_test.h"

#include "dom/dom.h"
#include "dom/internal.h"

#include <stdio.h>
#include <string.h>

#define S(lit) EMBI_STR(lit)

static embi_dstr v8(embi_document *d, const char *utf8)
{
    embi_str s = {utf8, (uint32_t)SDL_strlen(utf8)};
    return embi_dstr_from_utf8(d->slab, s);
}

static bool value_is(const embi_attr *at, const char *utf8)
{
    return at != nullptr && embi_dstr_eq_utf8(at->value, (embi_str){utf8, (uint32_t)SDL_strlen(utf8)});
}

/* Every static atom: its text from the DOM's table is the atom table's, and its text gives it back by every lookup. */
EMB_TEST(dom_atom_static_names_match_the_table)
{
    embi_dom_init();
    for (uint32_t id = 1; id < EMBI_ATOM_STATIC_COUNT; id++) {
        embi_str want = embi_atom_str(id);
        embi_str got = embi_dom_atom_str(id);
        EMB_CHECK(embi_str_eq(got, want));
        EMB_CHECK(embi_dom_atom_intern(want.ptr, want.len) == id);
        EMB_CHECK(embi_dom_atom_find(want.ptr, want.len) == id);
        EMB_CHECK(embi_dom_static_atom(want.ptr, want.len) == (want.len <= 16u ? id : 0u));
    }
    EMB_CHECK(embi_dom_static_atom("data-id", 7) == 0);
    EMB_CHECK(embi_dom_static_atom("", 0) == 0);
    EMB_CHECK(embi_str_eq(embi_dom_atom_str(0), embi_atom_str(0)));
}

/* Other names, at the lengths where the 16-byte key changes form, and names that differ in one byte only: the cached
 * answers are the table's, before and after the name is interned. */
EMB_TEST(dom_atom_dynamic_names_match_the_table)
{
    embi_dom_init();
    static const char *const names[] = {
        "q",       "zq",      "zqy",      "zqyx",      "data-zid",  "data-zie", "zqyxwvu",  "zqyxwvut", "zqyxwvuts",
        "abcdefghijklmnop", "abcdefghijklmnoq", "bbcdefghijklmnop", "abcdefghijklmnopq", "row-zz", "row-zy",
        "zz-cell-name-that-is-longer-than-sixteen", "zay", "zqa", "zzzzzzzz", "zzzzzzzzz", "zzzzzzzzzzzzzzzz",
    };
    const size_t n = sizeof names / sizeof names[0];
    for (size_t i = 0; i < n; i++) {
        uint32_t len = (uint32_t)strlen(names[i]);
        EMB_CHECK(embi_dom_atom_find(names[i], len) == embi_atom_find(names[i], len));
    }
    for (int round = 0; round < 3; round++) {
        for (size_t i = 0; i < n; i++) {
            uint32_t len = (uint32_t)strlen(names[i]);
            embi_atom a = embi_dom_atom_intern(names[i], len);
            EMB_CHECK(a != 0);
            EMB_CHECK(a == embi_atom_intern(names[i], len));
            EMB_CHECK(embi_dom_atom_find(names[i], len) == a);
            EMB_CHECK(embi_str_eq(embi_dom_atom_str(a), (embi_str){names[i], len}));
        }
    }
    /* names of 8 to 16 bytes whose two loads are the same differ in their length only (these two share a cache slot) */
    embi_atom a8 = embi_dom_atom_intern("aaaaaaaa", 8);
    EMB_CHECK(embi_dom_atom_find("aaaaaaaaa", 9) == embi_atom_find("aaaaaaaaa", 9));
    embi_atom a9 = embi_dom_atom_intern("aaaaaaaaa", 9);
    EMB_CHECK(a9 != a8 && embi_dom_atom_find("aaaaaaaa", 8) == a8 && embi_dom_atom_find("aaaaaaaaa", 9) == a9);
    /* more names than the cache has entries: the evicted ones still give the table's atom */
    char buf[32];
    embi_atom first[600];
    for (int i = 0; i < 600; i++) {
        int len = snprintf(buf, sizeof buf, "zn%d", i);
        first[i] = embi_dom_atom_intern(buf, (uint32_t)len);
    }
    for (int i = 0; i < 600; i++) {
        int len = snprintf(buf, sizeof buf, "zn%d", i);
        EMB_CHECK(embi_dom_atom_find(buf, (uint32_t)len) == first[i]);
        EMB_CHECK(embi_atom_find(buf, (uint32_t)len) == first[i]);
    }
}

/* After the atom table is rebuilt, the cache of the thread is emptied with embi_dom_atom_cache_reset and the lookups give
 * the new table's atoms. */
EMB_TEST(dom_atom_cache_reset_after_shutdown)
{
    embi_dom_init();
    embi_atom a1 = embi_dom_atom_intern("zshut-one", 9);
    embi_atom a2 = embi_dom_atom_intern("zshut-two", 9);
    EMB_CHECK(a1 != 0 && a2 != 0 && a1 != a2);
    embi_atom_shutdown();
    embi_dom_atom_cache_reset();
    embi_dom_init();
    /* the other order, so the new ids differ */
    embi_atom b2 = embi_dom_atom_intern("zshut-two", 9);
    embi_atom b1 = embi_dom_atom_intern("zshut-one", 9);
    EMB_CHECK(b1 == embi_atom_find("zshut-one", 9));
    EMB_CHECK(b2 == embi_atom_find("zshut-two", 9));
    EMB_CHECK(embi_dom_atom_intern("div", 3) == EMBI_ATOM_div);
    /* the names read for the attribute notes are forgotten too: a name is read again */
    embi_dom_note_attr_name(b1);
    uint64_t r0 = embi_dom_attr_name_text_reads();
    embi_dom_note_attr_name(b1);
    EMB_CHECK(embi_dom_attr_name_text_reads() == r0);
    embi_dom_atom_cache_reset();
    embi_dom_note_attr_name(b1);
    EMB_CHECK(embi_dom_attr_name_text_reads() == r0 + 1u);
}

/* The names of added attributes are read once each: later elements with the same names cost no read of their text. */
EMB_TEST(dom_attr_names_read_once)
{
    embi_document *d = embi_document_new(true);
    embi_element *el = nullptr;
    EMB_REQUIRE(embi_dom_create_element(d, S("div"), &el) == EMBI_DOM_OK);
    EMB_CHECK(embi_el_set_attribute(el, S("data-zread"), v8(d, "1")) == EMBI_DOM_OK);
    uint64_t r0 = embi_dom_attr_name_text_reads();
    for (int i = 0; i < 20; i++) {
        embi_element *e = nullptr;
        EMB_REQUIRE(embi_dom_create_element(d, S("span"), &e) == EMBI_DOM_OK);
        EMB_CHECK(embi_el_set_attribute(e, S("data-zread"), v8(d, "2")) == EMBI_DOM_OK);
        EMB_CHECK(embi_el_set_attribute(e, S("class"), v8(d, "a b")) == EMBI_DOM_OK);
        embi_node *copy = embi_clone_node(&e->base, true);
        EMB_CHECK(copy != nullptr);
        EMB_CHECK(value_is(embi_el_get_attribute((embi_element *)copy, S("data-zread")), "2"));
        embi_destroy_detached(copy);
    }
    /* class was read the first time it came, data-zread before r0 */
    EMB_CHECK(embi_dom_attr_name_text_reads() - r0 <= 1u);
    embi_document_free(d);
}

/* setAttribute finds the first attribute whose qualified name is the name, whatever its namespace, and adds a null
 * namespace attribute otherwise: with a colon in the name or without, after a prefixed attribute of the same local name,
 * and after a namespaced one without a prefix. */
EMB_TEST(dom_set_attribute_qualified_name_rules)
{
    static const char *const svg_uri = "http://www.w3.org/2000/svg";
    static const char *const xlink_uri = "http://www.w3.org/1999/xlink";
    embi_document *d = embi_document_new(true);
    embi_element *u = nullptr;
    EMB_REQUIRE(embi_dom_create_element_ns(d, true, (embi_str){svg_uri, (uint32_t)strlen(svg_uri)}, S("use"), &u) ==
                EMBI_DOM_OK);
    embi_str xl = {xlink_uri, (uint32_t)strlen(xlink_uri)};
    EMB_CHECK(embi_el_set_attribute_ns(u, true, xl, S("xlink:href"), v8(d, "#a")) == EMBI_DOM_OK);
    /* "href" is not the qualified name "xlink:href": a new attribute */
    EMB_CHECK(embi_el_set_attribute(u, S("href"), v8(d, "#b")) == EMBI_DOM_OK);
    EMB_CHECK_EQ_INT(u->attrs->len, 2);
    EMB_CHECK(value_is(embi_el_get_attribute_ns(u, true, xl, S("href")), "#a"));
    EMB_CHECK(value_is(embi_el_get_attribute_ns(u, false, S(""), S("href")), "#b"));
    /* "xlink:href" is: the prefixed one changes */
    EMB_CHECK(embi_el_set_attribute(u, S("xlink:href"), v8(d, "#c")) == EMBI_DOM_OK);
    EMB_CHECK_EQ_INT(u->attrs->len, 2);
    EMB_CHECK(value_is(embi_el_get_attribute_ns(u, true, xl, S("href")), "#c"));
    /* a namespaced attribute without a prefix has the qualified name of its local name */
    EMB_CHECK(embi_el_set_attribute_ns(u, true, S("urn:x-z"), S("zq"), v8(d, "1")) == EMBI_DOM_OK);
    EMB_CHECK(embi_el_set_attribute(u, S("zq"), v8(d, "2")) == EMBI_DOM_OK);
    EMB_CHECK_EQ_INT(u->attrs->len, 3);
    EMB_CHECK(value_is(embi_el_get_attribute_ns(u, true, S("urn:x-z"), S("zq")), "2"));
    /* an unknown name with a colon and no such attribute: added whole, null namespace */
    EMB_CHECK(embi_el_set_attribute(u, S("zp:zl"), v8(d, "3")) == EMBI_DOM_OK);
    EMB_CHECK_EQ_INT(u->attrs->len, 4);
    const embi_attr *at = embi_el_get_attribute(u, S("zp:zl"));
    EMB_REQUIRE(at != nullptr);
    EMB_CHECK(at->prefix == 0 && at->ns == EMBI_NS_NULL && at->name == embi_atom_find("zp:zl", 5));
    /* HTML: the name is lowercased first; the same attribute again */
    embi_element *div = nullptr;
    EMB_REQUIRE(embi_dom_create_element(d, S("div"), &div) == EMBI_DOM_OK);
    EMB_CHECK(embi_el_set_attribute(div, S("Data-ZMix"), v8(d, "1")) == EMBI_DOM_OK);
    EMB_CHECK(embi_el_set_attribute(div, S("data-zmix"), v8(d, "2")) == EMBI_DOM_OK);
    EMB_CHECK_EQ_INT(div->attrs->len, 1);
    EMB_CHECK(div->attrs->entries[0].name == embi_atom_find("data-zmix", 9));
    EMB_CHECK(value_is(embi_el_get_attribute(div, S("DATA-ZMIX")), "2"));
    embi_document_free(d);
}

EMB_TEST_MAIN()
