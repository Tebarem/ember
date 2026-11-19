/*
 * Engine-level checks: style sharing through interning and the sharing cache, custom properties,
 * generated pseudo elements, lifetime (live counts return to the baseline), removal, deep trees,
 * user sheets and environment changes.
 */
#include <stdio.h>
#include "emb_test.h"

#include "base/base.h"
#include "css/css.h"
#include "css/props.h"
#include "css/selector.h"
#include "dom/dom.h"
#include "html/parser.h"
#include "style/style.h"

#include <string.h>

static embi_document *parse_doc(const char *html)
{
    embi_document *doc = embi_document_new(true);
    embi_html_parser *p = embi_html_parser_new(doc, nullptr);
    embi_html_parser_write(p, html, strlen(html));
    embi_html_parser_end(p);
    embi_html_parser_destroy(p);
    return doc;
}

static embi_css_sheet *parse_css(const char *css)
{
    embi_css_hooks hooks = {nullptr, embi_prop_decl_ok, nullptr};
    embi_css_parse_opts opts = {nullptr, &hooks, EMBI_STR("")};
    return embi_css_sheet_parse((embi_str){css, (uint32_t)strlen(css)}, &opts);
}

static embi_element *by_id(embi_document *doc, const char *id)
{
    embi_element *el = embi_get_element_by_id(doc, (embi_str){id, (uint32_t)strlen(id)});
    EMB_CHECK(el != nullptr);
    return el;
}

/* The serialized computed value of a property of an element, or "" when it has none. */
static bool value_of(embi_style_engine *eng, embi_element *el, const char *prop, char *out,
                     size_t cap)
{
    out[0] = '\0';
    if (el == nullptr) {
        return false;
    }
    const embi_style *s = embi_style_get(eng, el, EMBI_PE_NONE);
    embi_prop_id pid = embi_prop_lookup((embi_str){prop, (uint32_t)strlen(prop)});
    embi_sb sb = {nullptr, 0, 0};
    bool ok = s != nullptr && pid != EMBI_PROP_NONE && embi_style_value_text(s, pid, &sb);
    size_t n = ok ? sb.len : 0;
    if (n >= cap) {
        n = cap - 1;
    }
    if (ok) {
        memcpy(out, sb.data, n);
    }
    out[n] = '\0';
    embi_sb_free(&sb);
    return ok;
}

/* One create / attach / resolve / release cycle. Returns nothing: the caller checks the counts. */
static void lifetime_cycle(void)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    embi_document *doc = parse_doc("<div id=a class=x><p id=b>t</p></div><span id=c></span>");
    embi_css_sheet *author = parse_css(".x { color: red; } p::before { content: \"q\"; }");
    embi_css_sheet *user = parse_css("span { color: blue; }");
    embi_css_sheet *authors[2] = {author, author}; /* the same sheet twice */
    embi_css_sheet *users[1] = {user};
    embi_style_engine_set_user_sheets(eng, users, 1);
    embi_document_set_author_sheets(eng, doc, authors, 2);
    embi_style_resolve_document(eng, doc);
    embi_document_set_author_sheets(eng, doc, authors, 2);
    embi_style_resolve_document(eng, doc);
    /* Empty sheet lists allocate and release symmetrically. */
    embi_style_engine_set_user_sheets(eng, users, 0);
    embi_document_set_author_sheets(eng, doc, authors, 0);
    embi_style_resolve_document(eng, doc);
    embi_document_set_author_sheets(eng, doc, authors, 2);
    embi_style_resolve_document(eng, doc);
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(author);
    embi_css_sheet_unref(user);
    embi_style_engine_destroy(eng);
}

EMB_TEST(identical_siblings_share_one_style)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc(
        "<div id=a></div><div id=b></div><div id=c class=x></div>");
    embi_css_sheet *sheet = parse_css(".x { color: red; }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);

    const embi_style *a = embi_style_get(eng, by_id(doc, "a"), EMBI_PE_NONE);
    const embi_style *b = embi_style_get(eng, by_id(doc, "b"), EMBI_PE_NONE);
    const embi_style *c = embi_style_get(eng, by_id(doc, "c"), EMBI_PE_NONE);
    EMB_REQUIRE(a != nullptr && b != nullptr && c != nullptr);
    EMB_CHECK(a == b);
    EMB_CHECK(a != c);

    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

EMB_TEST(custom_property_text_is_kept_verbatim)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<div id=a></div>");
    embi_css_sheet *sheet = parse_css(":root { --brand: 1px solid red; }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);

    const embi_style *s = embi_style_get(eng, by_id(doc, "a"), EMBI_PE_NONE);
    EMB_REQUIRE(s != nullptr);
    embi_sb sb = {nullptr, 0, 0};
    embi_atom name = embi_atom_intern("--brand", 7);
    EMB_CHECK(embi_style_element_custom_text(by_id(doc, "a"), name, &sb));
    EMB_CHECK_EQ_INT(sb.len, 13);
    EMB_CHECK(memcmp(sb.data, "1px solid red", 13) == 0);
    embi_sb_free(&sb);

    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

EMB_TEST(generated_before_pseudo_has_its_own_style)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<p id=a>x</p>");
    embi_css_sheet *sheet = parse_css("#a::before { content: \"q\"; color: rgb(0, 0, 255); }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);

    embi_element *el = by_id(doc, "a");
    const embi_style *before = embi_style_get(eng, el, EMBI_PE_BEFORE);
    const embi_style *plain = embi_style_get(eng, el, EMBI_PE_NONE);
    EMB_REQUIRE(before != nullptr && plain != nullptr);
    EMB_CHECK(before != plain);
    embi_sb sb = {nullptr, 0, 0};
    embi_prop_id color = embi_prop_lookup(EMBI_STR("color"));
    EMB_CHECK(embi_style_value_text(before, color, &sb));
    EMB_CHECK_EQ_INT(sb.len, 14); /* "rgb(0, 0, 255)" */
    embi_sb_free(&sb);

    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

EMB_TEST(forget_document_releases_its_styles)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_style_stats base = {0};
    embi_style_engine_stats(eng, &base);

    embi_document *doc = parse_doc("<div id=a class=x></div><div id=b></div>");
    embi_css_sheet *sheet = parse_css(".x { color: red; }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);

    embi_style_stats before = {0};
    embi_style_engine_stats(eng, &before);
    EMB_CHECK(before.styles > base.styles);
    EMB_CHECK(before.bytes > 0);
    EMB_CHECK(embi_style_group_count() > 0);

    embi_style_forget_document(eng, doc);
    embi_style_stats after = {0};
    embi_style_engine_stats(eng, &after);
    EMB_CHECK(after.styles < before.styles);
    EMB_CHECK_EQ_INT(after.styles, base.styles);
    EMB_CHECK_EQ_INT(after.groups, base.groups);

    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* Create, attach, resolve, release: the live allocation count returns to its baseline. The first
 * cycle warms the process-wide tables (layout, atoms, the UA sheet's interned names). */
EMB_TEST(engine_lifetime_returns_to_baseline)
{
    lifetime_cycle();
    size_t base = embi_mem_live();
    for (int i = 0; i < 3; i++) {
        lifetime_cycle();
    }
    EMB_CHECK_EQ_INT((long long)embi_mem_live(), (long long)base);
}

/* A document that outlives its engine is detached by the destroy: its later mutations must not
 * reach the freed engine state. */
EMB_TEST(destroy_detaches_live_documents)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<div id=a></div><div id=b></div>");
    embi_css_sheet *sheet = parse_css("#a { color: red; }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);
    embi_style_engine_destroy(eng);

    embi_element *a = by_id(doc, "a");
    embi_element *b = by_id(doc, "b");
    EMB_CHECK(a->style == nullptr);
    EMB_CHECK(embi_remove_child(b->base.parent, &b->base) == EMBI_DOM_OK);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
}

/* Removing a subtree releases its styles even when no resolve follows (the reviewer's repro). */
EMB_TEST(removed_elements_release_their_styles)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_style_stats base = {0};
    embi_style_engine_stats(eng, &base);

    embi_document *doc = parse_doc("<div id=a><p id=b>x</p></div>");
    embi_css_sheet *sheet = parse_css("div { margin: 1px; } p { padding: 2px; }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);
    embi_element *a = by_id(doc, "a");
    embi_element *b = by_id(doc, "b");
    EMB_CHECK(embi_remove_child(&a->base, &b->base) == EMBI_DOM_OK);
    embi_style_resolve_document(eng, doc);
    EMB_CHECK(b->style == nullptr);
    embi_style_forget_document(eng, doc);

    embi_style_stats after = {0};
    embi_style_engine_stats(eng, &after);
    EMB_CHECK_EQ_INT(after.styles, base.styles);
    EMB_CHECK_EQ_INT(after.groups, base.groups);

    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* 20,000 nested divs: the walk and the ancestor chain are heap-bounded, so this neither overflows
 * the stack nor loses ancestors beyond a fixed depth. */
EMB_TEST(deep_trees_resolve_without_stack_growth)
{
    enum { DEPTH = 20000 };
    size_t cap = DEPTH * 16 + 64;
    char *html = embi_alloc(cap);
    size_t len = 0;
    for (uint32_t i = 0; i < DEPTH; i++) {
        memcpy(html + len, "<div>", 5);
        len += 5;
    }
    memcpy(html + len, "<span id=deep></span>", 21);
    len += 21;
    for (uint32_t i = 0; i < DEPTH; i++) {
        memcpy(html + len, "</div>", 6);
        len += 6;
    }
    html[len] = '\0';
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc(html);
    embi_free(html, cap);
    embi_css_sheet *sheet = parse_css("div > span { color: rgb(1, 2, 3); }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);
    /* The innermost span is the last child at every level (the parser builds one chain). */
    embi_node *n = &doc->base;
    while (n->last_child != nullptr) {
        n = n->last_child;
    }
    EMB_REQUIRE(n->type == EMBI_NODE_ELEMENT);
    embi_element *deep = (embi_element *)n;
    char text[64];
    EMB_CHECK(value_of(eng, deep, "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(1, 2, 3)") == 0);
    EMB_CHECK(embi_style_get(eng, deep, EMBI_PE_BEFORE) == nullptr);

    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* User-origin sheets: a normal user declaration loses to an author declaration, and an important
 * user declaration wins over an important author declaration. */
EMB_TEST(user_origin_sheets_follow_the_cascade)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<p id=a></p><p id=b></p>");
    embi_css_sheet *user = parse_css("#a { color: rgb(1, 1, 1); } #b { color: rgb(2, 2, 2) !important; }");
    embi_css_sheet *author = parse_css("#a { color: rgb(3, 3, 3); } #b { color: rgb(4, 4, 4) !important; }");
    embi_css_sheet *users[1] = {user};
    embi_css_sheet *authors[1] = {author};
    embi_style_engine_set_user_sheets(eng, users, 1);
    embi_document_set_author_sheets(eng, doc, authors, 1);
    embi_style_resolve_document(eng, doc);

    char text[64];
    EMB_CHECK(value_of(eng, by_id(doc, "a"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(3, 3, 3)") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "b"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(2, 2, 2)") == 0);

    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(user);
    embi_css_sheet_unref(author);
    embi_style_engine_destroy(eng);
}

/* revert in the author origin rolls back to the user origin, normal and important. */
EMB_TEST(revert_rolls_back_to_the_user_origin)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<p id=a></p><p id=b></p><div id=c></div>");
    embi_css_sheet *user = parse_css("#a { color: rgb(1, 1, 1); } #b { color: rgb(2, 2, 2); }");
    embi_css_sheet *author = parse_css(
        "#a { color: rgb(9, 9, 9); } #a { color: revert; }"
        "#b { color: rgb(9, 9, 9) !important; } #b { color: revert !important; }"
        "#c { display: inline; } #c { display: revert; }");
    embi_css_sheet *users[1] = {user};
    embi_css_sheet *authors[1] = {author};
    embi_style_engine_set_user_sheets(eng, users, 1);
    embi_document_set_author_sheets(eng, doc, authors, 1);
    embi_style_resolve_document(eng, doc);

    char text[64];
    EMB_CHECK(value_of(eng, by_id(doc, "a"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(1, 1, 1)") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "b"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(2, 2, 2)") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "c"), "display", text, sizeof text));
    EMB_CHECK(strcmp(text, "block") == 0); /* no user declaration: rolls back to the UA */

    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(user);
    embi_css_sheet_unref(author);
    embi_style_engine_destroy(eng);
}

/* A media environment change re-evaluates @media rules on the next resolve. */
EMB_TEST(environment_change_reevaluates_media)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<p id=a></p>");
    embi_css_sheet *sheet = parse_css(
        "#a { color: rgb(9, 9, 9); } @media (min-width: 1000px) { #a { color: rgb(1, 2, 3); } }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);
    char text[64];
    EMB_CHECK(value_of(eng, by_id(doc, "a"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(9, 9, 9)") == 0); /* default width 800px */

    embi_style_env env;
    memset(&env, 0, sizeof env);
    env.width = 1200;
    env.height = 800;
    env.dppx = 1;
    env.scripting = true;
    env.hover = true;
    env.pointer = 2;
    embi_style_engine_set_env(eng, &env);
    embi_style_resolve_document(eng, doc);
    EMB_CHECK(value_of(eng, by_id(doc, "a"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(1, 2, 3)") == 0);

    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* Presentational hints are author-level with zero specificity: an author rule wins over them. */
EMB_TEST(presentational_hints_lose_to_author_rules)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<table><tr><td id=a bgcolor=\"#ff0000\"></td><td id=b bgcolor=\"#ff0000\"></td></tr></table>");
    embi_css_sheet *sheet = parse_css("#b { background-color: rgb(0, 0, 255); }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);
    char text[64];
    EMB_CHECK(value_of(eng, by_id(doc, "a"), "background-color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(255, 0, 0)") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "b"), "background-color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(0, 0, 255)") == 0);

    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

EMB_TEST(sharing_cache_hits_for_identical_siblings_only)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc(
        "<div id=w><p class=k>1</p><p class=k>2</p><p class=k>3</p><p class=k>4</p></div>");
    embi_css_sheet *sheet = parse_css(".k { color: rgb(1, 2, 3); }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_stats s0 = {0};
    embi_style_engine_stats(eng, &s0);
    embi_style_resolve_document(eng, doc);
    embi_style_stats s1 = {0};
    embi_style_engine_stats(eng, &s1);
    EMB_CHECK(s1.share_hits - s0.share_hits >= 3);
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);

    /* Identical siblings that positional selectors tell apart, each from the one before, are not reused. */
    embi_document *doc2 = parse_doc(
        "<div id=w><p class=k>1</p><p class=k>2</p><p class=k>3</p><p class=k>4</p></div>");
    embi_css_sheet *sheet2 = parse_css(".k:first-child { color: rgb(1, 2, 3); } .k:nth-child(3) { width: 5px; }");
    embi_css_sheet *sheets2[1] = {sheet2};
    embi_document_set_author_sheets(eng, doc2, sheets2, 1);
    embi_style_stats s2 = {0};
    embi_style_engine_stats(eng, &s2);
    embi_style_resolve_document(eng, doc2);
    embi_style_stats s3 = {0};
    embi_style_engine_stats(eng, &s3);
    EMB_CHECK_EQ_INT((long long)(s3.share_hits - s2.share_hits), 0);
    embi_node *w = &by_id(doc2, "w")->base;
    char text[64];
    int idx = 0;
    for (embi_node *c = w->first_child; c != nullptr; c = c->next, idx++) {
        EMB_REQUIRE(c->type == EMBI_NODE_ELEMENT);
        value_of(eng, (embi_element *)c, "color", text, sizeof text);
        EMB_CHECK((strcmp(text, "rgb(1, 2, 3)") == 0) == (idx == 0));
        value_of(eng, (embi_element *)c, "width", text, sizeof text);
        EMB_CHECK((strcmp(text, "5px") == 0) == (idx == 2));
    }
    embi_style_forget_document(eng, doc2);
    embi_document_free(doc2);

    /* The same declarations under parents that differ give styles that differ in what is inherited. */
    embi_document *doc3 = parse_doc(
        "<div class=x1><p id=a class=k>1</p><p id=b class=k>2</p></div><div class=x2><p id=c class=k>3</p></div>");
    embi_css_sheet *sheet3 = parse_css(
        ".x1 { color: rgb(1, 1, 1); } .x2 { color: rgb(2, 2, 2); } .k:nth-child(-n+4) { height: 5px; }");
    embi_css_sheet *sheets3[1] = {sheet3};
    embi_document_set_author_sheets(eng, doc3, sheets3, 1);
    embi_style_resolve_document(eng, doc3);
    EMB_CHECK(value_of(eng, by_id(doc3, "b"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(1, 1, 1)") == 0);
    EMB_CHECK(value_of(eng, by_id(doc3, "c"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(2, 2, 2)") == 0);
    embi_style_forget_document(eng, doc3);
    embi_document_free(doc3);
    embi_css_sheet_unref(sheet3);
    embi_css_sheet_unref(sheet);
    embi_css_sheet_unref(sheet2);
    embi_style_engine_destroy(eng);
}

/* Elements the selectors tell apart by place, whose matched declarations are the same, share a style; where the declarations
 * differ, or a value reads the place or an attribute, they do not. */
EMB_TEST(matched_declarations_share_only_what_the_cascade_gives_alike)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc(
        "<div id=w><p id=a class=\"k s\">1</p><p id=b class=\"k s\">2</p><p id=c class=\"k s\">3</p><p id=d class=k>4</p>"
        "<p id=e class=\"k q\" data-w=\"7px\">5</p><p id=f class=\"k q\" data-w=\"9px\">6</p><p id=g class=k style=\"color: rgb(4, 5, 6)\">7</p></div>");
    embi_css_sheet *sheet = parse_css(
        ".k:nth-child(-n+4) { color: rgb(1, 2, 3); } .k { height: 5px; } .s { margin-left: calc(sibling-index() * 1px); } .q { width: attr(data-w type(<length>), 3px); }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_stats s0 = {0};
    embi_style_engine_stats(eng, &s0);
    embi_style_resolve_document(eng, doc);
    embi_style_stats s1 = {0};
    embi_style_engine_stats(eng, &s1);
    char text[64];
    static const char *const ids[] = {"a", "b", "c", "d", "e", "f", "g"};
    for (int i = 0; i < 7; i++) {
        EMB_CHECK(value_of(eng, by_id(doc, ids[i]), "color", text, sizeof text));
        const bool odd = i < 4;
        if (i == 6) {
            EMB_CHECK(strcmp(text, "rgb(4, 5, 6)") == 0);
        } else {
            EMB_CHECK(odd ? strcmp(text, "rgb(1, 2, 3)") == 0 : strcmp(text, "rgb(1, 2, 3)") != 0);
        }
        if (i < 3) {
            EMB_CHECK(value_of(eng, by_id(doc, ids[i]), "margin-left", text, sizeof text));
            char want[16];
            snprintf(want, sizeof want, "%dpx", i + 1);
            EMB_CHECK(strcmp(text, want) == 0);
        }
    }
    EMB_CHECK(value_of(eng, by_id(doc, "e"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "7px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "f"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "9px") == 0);
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);

    /* Where nothing reads the place or an attribute, the siblings the selectors tell apart but the cascade does not share. The
     * cache has a slot per hash of the candidates, which holds addresses: two of the sets can take one slot, and the later
     * takes it from the earlier. A few tries, each with other class names and the sheets before it kept, give other slots. */
    enum { TRIES = 4 };
    embi_document *docs2[TRIES] = {0};
    embi_css_sheet *sheets2[TRIES] = {0};
    bool shared = false;
    for (int t = 0; t < TRIES && !shared; t++) {
        char html2[512], css2[512];
        snprintf(html2, sizeof html2,
                 "<div id=w><p id=a class=k%d>1</p><p id=b class=k%d>2</p><p id=c class=k%d>3</p><p id=d class=k%d>4</p>"
                 "<p id=e class=k%d>5</p></div>",
                 t, t, t, t, t);
        snprintf(css2, sizeof css2,
                 ".k%d:nth-child(odd) { color: rgb(1, 2, 3); } .k%d:nth-child(even) { color: rgb(1, 2, 3); }"
                 " .k%d:nth-child(5) { width: 5px; }",
                 t, t, t);
        embi_document *doc2 = docs2[t] = parse_doc(html2);
        sheets2[t] = parse_css(css2);
        embi_document_set_author_sheets(eng, doc2, &sheets2[t], 1);
        embi_style_stats s2 = {0};
        embi_style_engine_stats(eng, &s2);
        embi_style_resolve_document(eng, doc2);
        embi_style_stats s3 = {0};
        embi_style_engine_stats(eng, &s3);
        shared = s3.match_hits - s2.match_hits >= 2;
        EMB_CHECK(value_of(eng, by_id(doc2, "d"), "width", text, sizeof text));
        EMB_CHECK(strcmp(text, "5px") != 0);
        EMB_CHECK(value_of(eng, by_id(doc2, "e"), "width", text, sizeof text));
        EMB_CHECK(strcmp(text, "5px") == 0);
        EMB_CHECK(value_of(eng, by_id(doc2, "e"), "color", text, sizeof text));
        EMB_CHECK(strcmp(text, "rgb(1, 2, 3)") == 0);
    }
    EMB_CHECK(shared);
    for (int t = 0; t < TRIES; t++) {
        if (docs2[t] != nullptr) {
            embi_style_forget_document(eng, docs2[t]);
            embi_document_free(docs2[t]);
            embi_css_sheet_unref(sheets2[t]);
        }
    }
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* The presentational hints of the HTML attributes (<font color>, the width, align and cellpadding of tables and cells) are among the
 * declarations the cache compares: elements whose hints differ do not share a style, and those whose hints are the same do. */
EMB_TEST(matched_declarations_tell_presentational_hints_apart)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc(
        "<div id=w><font id=a color=red>1</font><font id=b color=red>2</font><font id=c color=blue>3</font><font id=n>4</font>"
        "<table cellpadding=3><tr><td id=d width=10 align=center>x</td><td id=e width=10 align=center>y</td>"
        "<td id=f width=20 align=right>z</td></tr></table>"
        "<table cellpadding=9><tr><td id=g width=10 align=center>w</td></tr></table></div>");
    embi_css_sheet *sheet = parse_css("td { border: 1px solid; }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_stats s0 = {0};
    embi_style_engine_stats(eng, &s0);
    embi_style_resolve_document(eng, doc);
    embi_style_stats s1 = {0};
    embi_style_engine_stats(eng, &s1);
    char text[64], other[64];
    EMB_CHECK(value_of(eng, by_id(doc, "a"), "color", text, sizeof text));
    EMB_CHECK(value_of(eng, by_id(doc, "b"), "color", other, sizeof other));
    EMB_CHECK(strcmp(text, other) == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "c"), "color", other, sizeof other));
    EMB_CHECK(strcmp(text, other) != 0);
    EMB_CHECK(value_of(eng, by_id(doc, "n"), "color", other, sizeof other));
    EMB_CHECK(strcmp(text, other) != 0);
    EMB_CHECK(value_of(eng, by_id(doc, "d"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "10px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "e"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "10px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "f"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "20px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "g"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "10px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "d"), "text-align", text, sizeof text));
    EMB_CHECK(value_of(eng, by_id(doc, "f"), "text-align", other, sizeof other));
    EMB_CHECK(strcmp(text, other) != 0);
    /* the cellpadding is the table's: the cells of the two tables have the same attributes and different paddings */
    EMB_CHECK(value_of(eng, by_id(doc, "d"), "padding-left", text, sizeof text));
    EMB_CHECK(strcmp(text, "3px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "e"), "padding-left", text, sizeof text));
    EMB_CHECK(strcmp(text, "3px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "g"), "padding-left", text, sizeof text));
    EMB_CHECK(strcmp(text, "9px") == 0);
    /* the cache served elements that are alike (the second <font color=red>, the second cell) */
    EMB_CHECK(s1.match_hits - s0.match_hits >= 2);
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* The computed value of a rem length reads the root element's font size, which the candidates and the parent style do not say: a
 * style taken from the cache for another root font size would be wrong. Two documents of one engine share the cache and the
 * styles, and have the same candidates and parent styles; they differ only in the font size of their root. */
EMB_TEST(matched_declarations_follow_the_root_font_size)
{
    static const char *const html =
        "<div id=w style=\"font-size:16px\"><p id=a class=k>1</p><p id=b class=k>2</p></div>";
    /* (the same rule block matches both pages; the class names differ so that the cache of whole styles by element does not answer) */
    static const char *const html_home =
        "<div id=w style=\"font-size:16px\"><p id=a class=k2>1</p><p id=b class=k2>2</p></div>";
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *home = parse_doc(html_home), *doc = parse_doc(html);
    embi_css_sheet *sheet = parse_css(".k, .k2 { width: 2rem; height: 3rem; }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, home, sheets, 1);
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, home);
    char text[64];
    EMB_CHECK(value_of(eng, by_id(home, "a"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "32px") == 0);
    embi_element *root = embi_document_element(doc);
    EMB_REQUIRE(root != nullptr);
    static const char *const sizes[] = {"font-size:10px", "font-size:20px", "font-size:10px", "font-size:16px"};
    static const char *const want_w[] = {"20px", "40px", "20px", "32px"};
    static const char *const want_h[] = {"30px", "60px", "30px", "48px"};
    static const char *const ids[2] = {"a", "b"};
    for (int i = 0; i < 4; i++) {
        EMB_REQUIRE(embi_el_set_attribute(root, EMBI_STR("style"),
                                          embi_dstr_from_utf8(doc->slab, (embi_str){sizes[i], (uint32_t)strlen(sizes[i])})) == EMBI_DOM_OK);
        embi_style_resolve_document(eng, doc);
        for (int k = 0; k < 2; k++) {
            EMB_CHECK(value_of(eng, by_id(doc, ids[k]), "width", text, sizeof text));
            EMB_CHECK(strcmp(text, want_w[i]) == 0);
            EMB_CHECK(value_of(eng, by_id(doc, ids[k]), "height", text, sizeof text));
            EMB_CHECK(strcmp(text, want_h[i]) == 0);
        }
        /* the other document, resolved again (its sheets are set again): the entries the document above left in the cache are for
         * another root font size */
        embi_document_set_author_sheets(eng, home, sheets, 1);
        embi_style_resolve_document(eng, home);
        EMB_CHECK(value_of(eng, by_id(home, "b"), "width", text, sizeof text));
        EMB_CHECK(strcmp(text, "32px") == 0);
    }
    embi_style_forget_document(eng, doc);
    embi_style_forget_document(eng, home);
    embi_document_free(doc);
    embi_document_free(home);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* More distinct sets of declarations than the cache has slots: slots are taken over by newer sets, and every element has the style
 * its own declarations give, in the first pass and in a second pass after a second sheet changed some of them. */
EMB_TEST(matched_declarations_stay_right_when_slots_are_taken_over)
{
    enum { N = 200 };
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    char *html = SDL_malloc((size_t)N * 160u), *css = SDL_malloc((size_t)N * 80u);
    size_t ho = 0, co = 0;
    html[0] = css[0] = '\0';
    for (int i = 0; i < N; i++) {
        /* three elements per class, so that the second and the third can be served from the cache */
        for (int k = 0; k < 3; k++) {
            ho += (size_t)snprintf(html + ho, 160, "<p id=p%d_%d class=c%d>t</p>", i, k, i);
        }
        co += (size_t)snprintf(css + co, 80, ".c%d { margin-left: %dpx; padding-top: %dpx; } ", i, i + 1, 2 * i + 1);
    }
    embi_document *doc = parse_doc(html);
    embi_css_sheet *sheet = parse_css(css);
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_stats s0 = {0};
    embi_style_engine_stats(eng, &s0);
    embi_style_resolve_document(eng, doc);
    embi_style_stats s1 = {0};
    embi_style_engine_stats(eng, &s1);
    EMB_CHECK(s1.match_hits - s0.match_hits >= (uint64_t)N); /* the later elements of most classes took a cached style */
    char text[64], want[32], id[24];
    embi_css_sheet *sheet2 = nullptr;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < N; i++) {
            for (int k = 0; k < 3; k++) {
                snprintf(id, sizeof id, "p%d_%d", i, k);
                const int shift = pass == 0 ? 0 : (i % 3 == 0 ? 7 : 0);
                EMB_CHECK(value_of(eng, by_id(doc, id), "margin-left", text, sizeof text));
                snprintf(want, sizeof want, "%dpx", i + 1 + shift);
                if (strcmp(text, want) != 0) {
                    printf("  #%s: margin-left %s, wanted %s (pass %d)\n", id, text, want, pass);
                    EMB_REQUIRE(false);
                }
                EMB_CHECK(value_of(eng, by_id(doc, id), "padding-top", text, sizeof text));
                snprintf(want, sizeof want, "%dpx", 2 * i + 1);
                EMB_CHECK(strcmp(text, want) == 0);
            }
        }
        if (pass == 0) {
            /* a second sheet: every third class changes its margin, the others keep the declarations they had */
            char *css2 = SDL_malloc((size_t)N * 40u);
            size_t o2 = 0;
            css2[0] = '\0';
            for (int i = 0; i < N; i += 3) {
                o2 += (size_t)snprintf(css2 + o2, 40, ".c%d { margin-left: %dpx; } ", i, i + 8);
            }
            sheet2 = parse_css(css2);
            SDL_free(css2);
            embi_css_sheet *sheets2[2] = {sheet, sheet2};
            embi_document_set_author_sheets(eng, doc, sheets2, 2);
            embi_style_resolve_document(eng, doc);
        }
    }
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_css_sheet_unref(sheet2);
    SDL_free(html);
    SDL_free(css);
    embi_style_engine_destroy(eng);
}

/* An element with more matched declarations than the cache holds is styled by the cascade each time, and right. */
EMB_TEST(an_element_with_many_matched_declarations_is_not_cached_and_is_right)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc(
        "<div id=w><p id=a class=m>1</p><p id=b class=m>2</p><p id=c class=\"m z\">3</p><p id=d class=few>4</p><p id=e class=few>5</p></div>");
    /* twenty rules on .m, a different property each (so each is a candidate of its own), one more on .z, two on .few */
    static const char *const props[20] = {"margin-top",   "margin-right",  "margin-bottom",    "margin-left",       "padding-top",
                                          "padding-right", "padding-bottom", "padding-left",     "width",             "height",
                                          "min-width",     "min-height",   "max-width",        "max-height",        "top",
                                          "left",          "right",        "bottom",           "text-indent",       "column-gap"};
    char css[2048];
    size_t co = 0;
    for (int i = 0; i < 20; i++) {
        co += (size_t)snprintf(css + co, sizeof css - co, ".m { %s: %dpx; } ", props[i], i + 1);
    }
    snprintf(css + co, sizeof css - co, ".z { width: 99px; } .few { margin-left: 5px; } .few { padding-top: 6px; }");
    embi_css_sheet *sheet = parse_css(css);
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_stats s0 = {0};
    embi_style_engine_stats(eng, &s0);
    embi_style_resolve_document(eng, doc);
    embi_style_stats s1 = {0};
    embi_style_engine_stats(eng, &s1);
    char text[64], want[32];
    static const char *const ids[2] = {"a", "b"};
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < 20; i++) {
            EMB_CHECK(value_of(eng, by_id(doc, ids[k]), props[i], text, sizeof text));
            snprintf(want, sizeof want, "%dpx", i + 1);
            if (strcmp(text, want) != 0) {
                printf("  #%s %s: %s, wanted %s\n", ids[k], props[i], text, want);
            }
            EMB_CHECK(strcmp(text, want) == 0);
        }
    }
    EMB_CHECK(value_of(eng, by_id(doc, "c"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "99px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "c"), "height", text, sizeof text));
    EMB_CHECK(strcmp(text, "10px") == 0);
    /* the cache served the second element with few declarations, and none of those with many */
    EMB_CHECK_EQ_INT((int)(s1.match_hits - s0.match_hits), 1);
    EMB_CHECK(value_of(eng, by_id(doc, "e"), "padding-top", text, sizeof text));
    EMB_CHECK(strcmp(text, "6px") == 0);
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* A window-resize drag calls set_env many times: re-flattening reuses the compiled rules, so the
 * engine arena stays flat (and an unchanged environment does no work at all). */
EMB_TEST(set_env_does_not_grow_the_arena)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<div id=a class=x><p id=b>t</p></div>");
    embi_css_sheet *sheet = parse_css(
        ".x { color: rgb(9, 9, 9); margin: 1px 2px; } .x p { padding: 3px; }"
        " @media (min-width: 500px) { .x { color: rgb(1, 2, 3); } .x { & p { width: 3px; } } }"
        " @layer a.b { .x { height: 4px; } }");
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);
    embi_style_env env;
    memset(&env, 0, sizeof env);
    env.height = 800;
    env.dppx = 1;
    env.scripting = true;
    env.hover = true;
    env.pointer = 2;
    env.width = 400;
    embi_style_engine_set_env(eng, &env);
    env.width = 900;
    embi_style_engine_set_env(eng, &env);
    embi_style_resolve_document(eng, doc);
    embi_style_stats base = {0};
    embi_style_engine_stats(eng, &base);
    for (int i = 0; i < 100; i++) {
        env.width = (i & 1) ? 400 : 900;
        embi_style_engine_set_env(eng, &env);
        embi_style_resolve_document(eng, doc);
    }
    embi_style_stats after = {0};
    embi_style_engine_stats(eng, &after);
    EMB_CHECK_EQ_INT((long long)after.arena_bytes, (long long)base.arena_bytes);
    char text[64];
    env.width = 900;
    embi_style_engine_set_env(eng, &env);
    embi_style_resolve_document(eng, doc);
    EMB_CHECK(value_of(eng, by_id(doc, "a"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(1, 2, 3)") == 0);
    EMB_CHECK(value_of(eng, by_id(doc, "b"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "3px") == 0);
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

static bool import_fetch(void *user, embi_str base, embi_str url, embi_str *resolved,
                         const unsigned char **bytes, size_t *n)
{
    (void)user;
    (void)base;
    (void)url;
    (void)resolved;
    static const char css[] = "#g { width: 7px; }";
    *bytes = (const unsigned char *)css;
    *n = sizeof css - 1;
    return true;
}

/* @import ... layer(a.b) puts the imported rules in sublayer b of layer a, below a's own rules. */
EMB_TEST(import_layer_with_dotted_name)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<div id=g></div>");
    embi_css_loader ld = {nullptr, import_fetch};
    embi_css_hooks hooks = {nullptr, embi_prop_decl_ok, nullptr};
    embi_css_parse_opts opts = {&ld, &hooks, EMBI_STR("")};
    const char *text = "@layer a; @import url(\"x.css\") layer(a.b); @layer a { #g { width: 22px; } }";
    embi_css_sheet *sheet = embi_css_sheet_parse((embi_str){text, (uint32_t)strlen(text)}, &opts);
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);
    char buf[64];
    EMB_CHECK(value_of(eng, by_id(doc, "g"), "width", buf, sizeof buf));
    EMB_CHECK(strcmp(buf, "22px") == 0);
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}


static bool import_fetch_late(void *user, embi_str base, embi_str url, embi_str *resolved,
                              const unsigned char **bytes, size_t *n)
{
    (void)user;
    (void)base;
    (void)url;
    (void)resolved;
    static const char css[] =
        "                                                                                "
        "#g { width: 7px; }";
    *bytes = (const unsigned char *)css;
    *n = sizeof css - 1;
    return true;
}

/* A rule after an @import wins over an imported rule of equal specificity, even when the imported
 * rule has the larger source offset. */
EMB_TEST(rules_after_import_beat_imported_rules)
{
    embi_style_engine *eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(eng != nullptr);
    embi_document *doc = parse_doc("<div id=g></div>");
    embi_css_loader ld = {nullptr, import_fetch_late};
    embi_css_hooks hooks = {nullptr, embi_prop_decl_ok, nullptr};
    embi_css_parse_opts opts = {&ld, &hooks, EMBI_STR("")};
    const char *text = "@import url(\"x.css\"); #g { width: 22px; }";
    embi_css_sheet *sheet = embi_css_sheet_parse((embi_str){text, (uint32_t)strlen(text)}, &opts);
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(eng, doc, sheets, 1);
    embi_style_resolve_document(eng, doc);
    char buf[64];
    EMB_CHECK(value_of(eng, by_id(doc, "g"), "width", buf, sizeof buf));
    EMB_CHECK(strcmp(buf, "22px") == 0);
    embi_style_forget_document(eng, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(eng);
}

/* ------------------------------------------------------------------ sharing across parents, positions and states */

/* The serialized computed value of a property of a pseudo-element of an element ("" when it has no such style). */
static bool pe_value_of(embi_style_engine *eng, embi_element *el, embi_sel_pseudo pe, const char *prop, char *out, size_t cap)
{
    out[0] = '\0';
    const embi_style *s = el != nullptr ? embi_style_get(eng, el, pe) : nullptr;
    embi_prop_id pid = embi_prop_lookup((embi_str){prop, (uint32_t)strlen(prop)});
    embi_sb sb = {nullptr, 0, 0};
    bool ok = s != nullptr && pid != EMBI_PROP_NONE && embi_style_value_text(s, pid, &sb);
    size_t n = ok ? (sb.len < cap ? sb.len : cap - 1) : 0;
    if (ok) {
        memcpy(out, sb.data, n);
    }
    out[n] = '\0';
    embi_sb_free(&sb);
    return ok;
}

/* The elements of the document, in tree order, up to cap. */
static uint32_t all_elements(embi_node *n, embi_element **out, uint32_t k, uint32_t cap)
{
    for (embi_node *c = n->first_child; c != nullptr; c = c->next) {
        if (c->type == EMBI_NODE_ELEMENT) {
            if (k < cap) {
                out[k++] = (embi_element *)c;
            }
            k = all_elements(c, out, k, cap);
        }
    }
    return k;
}

/* The reference: every element's style and pseudo-element styles against a cascade of its own. Each element's style is
 * compared with embi_style_compute_under; then a partial restyle of one element runs the engine's verification (counting
 * mode), whose full pass computes every element and pseudo-element without the sharing caches and compares the results with
 * what the elements hold. Returns the number of differences. */
static uint32_t fresh_mismatches(embi_style_engine *eng, embi_document *doc)
{
    embi_element *els[256];
    uint32_t n = all_elements(&doc->base, els, 0, 256);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < n; i++) {
        embi_node *pn = els[i]->base.parent;
        if (pn == nullptr || pn->type != EMBI_NODE_ELEMENT) {
            continue;
        }
        const embi_style *ps = embi_style_get(eng, (embi_element *)pn, EMBI_PE_NONE);
        const embi_style *ref = embi_style_compute_under(eng, els[i], ps);
        const embi_style *got = embi_style_get(eng, els[i], EMBI_PE_NONE);
        if (ref == nullptr || got == nullptr || !embi_style_same_content(ref, got)) {
            bad++;
        }
        if (ref != nullptr) {
            embi_style_release(eng, ref);
        }
    }
    int mode = embi_incr_verify_mode();
    embi_incr_set_verify(2);
    uint32_t f0 = embi_incr_verify_failures();
    embi_style_mark_element(eng, els[n - 1]);
    embi_style_resolve_document(eng, doc);
    bad += embi_incr_verify_failures() - f0;
    embi_incr_set_verify(mode);
    return bad;
}

typedef struct share_fx {
    embi_style_engine *eng;
    embi_document *doc;
    embi_css_sheet *sheet;
    embi_style_stats before, after;
} share_fx;

static void share_open(share_fx *f, const char *html, const char *css, const embi_sel_hooks *hooks, bool (*idle)(void *))
{
    memset(f, 0, sizeof *f);
    f->eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    EMB_REQUIRE(f->eng != nullptr);
    if (hooks != nullptr) {
        embi_style_set_sel_hooks(f->eng, hooks);
        embi_style_set_state_idle(f->eng, idle);
    }
    f->doc = parse_doc(html);
    char full[2048];
    snprintf(full, sizeof full, "html { color: rgb(0, 0, 0) } %s", css);
    f->sheet = parse_css(full);
    embi_css_sheet *sheets[1] = {f->sheet};
    embi_document_set_author_sheets(f->eng, f->doc, sheets, 1);
    embi_style_engine_stats(f->eng, &f->before);
    embi_style_resolve_document(f->eng, f->doc);
    embi_style_engine_stats(f->eng, &f->after);
}

/* Resolves again after a change the engine cannot see (the hover hook's answers), with the stats around it. */
static void share_again(share_fx *f)
{
    embi_style_mark_dirty(f->eng, f->doc);
    embi_style_engine_stats(f->eng, &f->before);
    embi_style_resolve_document(f->eng, f->doc);
    embi_style_engine_stats(f->eng, &f->after);
}

static void share_close(share_fx *f)
{
    embi_style_forget_document(f->eng, f->doc);
    embi_document_free(f->doc);
    embi_css_sheet_unref(f->sheet);
    embi_style_engine_destroy(f->eng);
}

static long long share_hits(const share_fx *f)
{
    return (long long)(f->after.share_hits - f->before.share_hits);
}

/* The i-th element child of el (an id would make the elements' identities differ, so the rows are reached from a wrapper). */
static embi_element *kid(embi_element *el, uint32_t i)
{
    for (embi_node *c = el != nullptr ? el->base.first_child : nullptr; c != nullptr; c = c->next) {
        if (c->type == EMBI_NODE_ELEMENT && i-- == 0) {
            return (embi_element *)c;
        }
    }
    EMB_CHECK(false);
    return nullptr;
}

static bool el_value_is(share_fx *f, embi_element *el, embi_sel_pseudo pe, const char *prop, const char *want)
{
    char text[96];
    (void)pe_value_of(f->eng, el, pe, prop, text, sizeof text);
    if (strcmp(text, want) != 0) {
        fprintf(stderr, "  %s: %s, want %s\n", prop, text, want);
        return false;
    }
    return true;
}

static const embi_style *el_style(share_fx *f, embi_element *el)
{
    return embi_style_get(f->eng, el, EMBI_PE_NONE);
}

/* The rows of a list that rules tell apart by place each have a style of their own (an opacity, a background, a transform:
 * what an animated row has too); their children, which read nothing of the rows but what is inherited and the box group
 * (the display), share one style across the rows. Rows that differ in an inline style (another identity) give their
 * children the same style through the matched-declarations cache. */
EMB_TEST(children_share_across_parents_that_differ_only_in_reset_values)
{
    /* The caches have a slot per hash of a key that holds addresses (a row's and its children's can take one slot, and the
     * later takes it): a few tries, each with other class names and the ones before it kept, give other slots. */
    enum { TRIES = 4 };
    share_fx fs[TRIES];
    int n = 0;
    bool counted = false;
    for (; n < TRIES && !counted; n++) {
        share_fx *f = &fs[n];
        char html[1024], css[512];
        snprintf(html, sizeof html,
                 "<div id=w><div class=row%d><span class=c%d>a</span><span class=c%d>b</span></div>"
                 "<div class=row%d><span class=c%d>a</span><span class=c%d>b</span></div>"
                 "<div class=row%d><span class=c%d>a</span><span class=c%d>b</span></div>"
                 "<div class=row%d><span class=c%d>a</span><span class=c%d>b</span></div></div>"
                 "<div id=v><div style=\"opacity: 0.1\"><span class=c%d>a</span></div>"
                 "<div style=\"opacity: 0.2\"><span class=c%d>a</span></div>"
                 "<div style=\"background-color: rgb(1, 2, 3)\"><span class=c%d>a</span></div></div>",
                 n, n, n, n, n, n, n, n, n, n, n, n, n, n, n);
        snprintf(css, sizeof css,
                 ".c%d { margin-left: 2px } .row%d:nth-child(2) { opacity: 0.5 } .row%d:nth-child(3) { background-color: rgb(9, 9, 9) }"
                 " .row%d:nth-child(4) { transform: translateX(1px) }",
                 n, n, n, n);
        share_open(f, html, css, nullptr, nullptr);
        embi_element *w = by_id(f->doc, "w"), *v = by_id(f->doc, "v");
        EMB_CHECK(el_style(f, kid(w, 0)) != el_style(f, kid(w, 1)));
        /* 8 children of the rows: the first is computed and the other 7 are hits (by the parent's identity, only the second
         * of each row was one) */
        counted = share_hits(f) >= 7 && f->after.match_hits - f->before.match_hits >= 2;
        EMB_CHECK(el_style(f, kid(kid(w, 0), 0)) == el_style(f, kid(kid(w, 3), 1)));
        EMB_CHECK(el_style(f, kid(kid(v, 0), 0)) == el_style(f, kid(kid(v, 2), 0)));
        EMB_CHECK(el_value_is(f, kid(kid(w, 3), 1), EMBI_PE_NONE, "margin-left", "2px"));
        EMB_CHECK_EQ_INT((int)fresh_mismatches(f->eng, f->doc), 0);
    }
    EMB_CHECK(counted);
    for (int i = 0; i < n; i++) {
        share_close(&fs[i]);
    }
}

/* Parents that differ in an inherited value (a color, a font size that an em length of the child reads) give children that
 * differ, and each gets its own. */
EMB_TEST(children_of_parents_that_differ_in_inherited_values_do_not_share)
{
    share_fx f;
    share_open(&f,
               "<div id=w><p class=r><span class=c>a</span></p><p class=r><span class=c>a</span></p>"
               "<p class=r><span class=c>a</span></p><p class=r><span class=c>a</span></p></div>"
               "<div id=v><p style=\"color: rgb(1, 0, 0)\"><span class=c>a</span></p>"
               "<p style=\"color: rgb(2, 0, 0)\"><span class=c>a</span></p>"
               "<p style=\"font-size: 10px\"><span class=c>a</span></p><p style=\"font-size: 20px\"><span class=c>a</span></p></div>",
               ".c { width: 2em } .r:nth-child(1) { color: rgb(1, 0, 0) } .r:nth-child(2) { color: rgb(2, 0, 0) }"
               " .r:nth-child(3) { font-size: 10px } .r:nth-child(4) { font-size: 20px }",
               nullptr, nullptr);
    static const char *const ids[2] = {"w", "v"};
    for (int k = 0; k < 2; k++) {
        embi_element *w = by_id(f.doc, ids[k]);
        EMB_CHECK(el_value_is(&f, kid(kid(w, 0), 0), EMBI_PE_NONE, "color", "rgb(1, 0, 0)"));
        EMB_CHECK(el_value_is(&f, kid(kid(w, 1), 0), EMBI_PE_NONE, "color", "rgb(2, 0, 0)"));
        EMB_CHECK(el_value_is(&f, kid(kid(w, 2), 0), EMBI_PE_NONE, "width", "20px"));
        EMB_CHECK(el_value_is(&f, kid(kid(w, 3), 0), EMBI_PE_NONE, "width", "40px"));
    }
    EMB_CHECK_EQ_INT((int)fresh_mismatches(f.eng, f.doc), 0);
    share_close(&f);
}

/* A child whose cascade reads a reset value of its parent (the display of a flex container blockifies it; inherit reads any
 * property) does not take the style of a cousin under a parent that differs there. */
EMB_TEST(children_that_read_a_reset_value_of_the_parent_share_only_when_it_is_the_same)
{
    share_fx f;
    share_open(&f,
               "<div id=w><div class=r><span class=c>a</span></div><div class=r><span class=c>a</span></div>"
               "<div class=r><span class=c>a</span></div>"
               "<div class=r><span class=i>a</span></div><div class=r><span class=i>a</span></div>"
               "<div class=r><span class=i>a</span></div></div>"
               "<div id=v><div style=\"display: flex\"><span class=c>a</span></div>"
               "<div style=\"display: block\"><span class=c>a</span></div>"
               "<div style=\"padding-left: 1px\"><span class=i>a</span></div>"
               "<div style=\"padding-left: 2px\"><span class=i>a</span></div></div>",
               ".i { padding-left: inherit } .r:nth-child(1) { display: flex } .r:nth-child(3) { display: flex }"
               " .r:nth-child(4) { padding-left: 1px } .r:nth-child(5) { padding-left: 2px }"
               " .r:nth-child(6) { padding-left: 2px; width: 9px }",
               nullptr, nullptr);
    embi_element *w = by_id(f.doc, "w"), *v = by_id(f.doc, "v");
    EMB_CHECK(el_value_is(&f, kid(kid(w, 0), 0), EMBI_PE_NONE, "display", "block"));
    EMB_CHECK(el_value_is(&f, kid(kid(w, 1), 0), EMBI_PE_NONE, "display", "inline"));
    EMB_CHECK(el_value_is(&f, kid(kid(w, 2), 0), EMBI_PE_NONE, "display", "block"));
    EMB_CHECK(el_value_is(&f, kid(kid(w, 3), 0), EMBI_PE_NONE, "padding-left", "1px"));
    EMB_CHECK(el_value_is(&f, kid(kid(w, 4), 0), EMBI_PE_NONE, "padding-left", "2px"));
    EMB_CHECK(el_value_is(&f, kid(kid(w, 5), 0), EMBI_PE_NONE, "padding-left", "2px"));
    EMB_CHECK(el_value_is(&f, kid(kid(v, 0), 0), EMBI_PE_NONE, "display", "block"));
    EMB_CHECK(el_value_is(&f, kid(kid(v, 1), 0), EMBI_PE_NONE, "display", "inline"));
    EMB_CHECK(el_value_is(&f, kid(kid(v, 2), 0), EMBI_PE_NONE, "padding-left", "1px"));
    EMB_CHECK(el_value_is(&f, kid(kid(v, 3), 0), EMBI_PE_NONE, "padding-left", "2px"));
    EMB_CHECK_EQ_INT((int)fresh_mismatches(f.eng, f.doc), 0);
    share_close(&f);
}

/* Siblings that rules tell apart by place (:last-child, :nth-child) share a style where those rules give them the same
 * outcome, and only there. */
EMB_TEST(positional_rules_are_checked_again_on_a_sharing_hit)
{
    share_fx f;
    share_open(&f,
               "<div id=w><p class=k>1</p><p class=k>2</p><p class=k>3</p><p class=k>4</p><p class=k>5</p><p class=k>6</p>"
               "</div><div id=v><p class=n>1</p><p class=n>2</p><p class=n>3</p><p class=n>4</p><p class=n>5</p></div>",
               ".k:first-child { width: 3px } .k:last-child { color: rgb(9, 0, 0) } .n:nth-child(2n) { width: 4px }",
               nullptr, nullptr);
    /* the third, fourth and fifth .k take the second's style (a slot holds the last element stored under its key) */
    EMB_CHECK(share_hits(&f) >= 3);
    embi_element *w = by_id(f.doc, "w"), *v = by_id(f.doc, "v");
    for (uint32_t i = 0; i < 6; i++) {
        EMB_CHECK(el_value_is(&f, kid(w, i), EMBI_PE_NONE, "color", i == 5 ? "rgb(9, 0, 0)" : "rgb(0, 0, 0)"));
        EMB_CHECK(el_value_is(&f, kid(w, i), EMBI_PE_NONE, "width", i == 0 ? "3px" : "auto"));
    }
    for (uint32_t i = 0; i < 5; i++) {
        EMB_CHECK(el_value_is(&f, kid(v, i), EMBI_PE_NONE, "width", i % 2 == 1 ? "4px" : "auto"));
    }
    EMB_CHECK_EQ_INT((int)fresh_mismatches(f.eng, f.doc), 0);
    share_close(&f);
}

/* More positional rules than a sharing slot keeps outcomes for: such an element is not stored, and every sibling is right. */
EMB_TEST(more_positional_rules_than_a_slot_keeps_are_not_shared)
{
    share_fx f;
    share_open(&f,
               "<div id=w><p class=k>1</p><p class=k>2</p><p class=k>3</p><p class=k>4</p><p class=k>5</p><p class=k>6</p>"
               "<p class=k>7</p><p class=k>8</p></div>",
               ".k:nth-child(1) { width: 1px } .k:nth-child(2) { width: 2px } .k:nth-child(3) { width: 3px }"
               ".k:nth-child(4) { width: 4px } .k:nth-child(5) { width: 5px } .k:nth-child(6) { width: 6px }",
               nullptr, nullptr);
    static const char *const want[8] = {"1px", "2px", "3px", "4px", "5px", "6px", "auto", "auto"};
    embi_element *w = by_id(f.doc, "w");
    for (uint32_t i = 0; i < 8; i++) {
        EMB_CHECK(el_value_is(&f, kid(w, i), EMBI_PE_NONE, "width", want[i]));
    }
    EMB_CHECK_EQ_INT((int)share_hits(&f), 0);
    EMB_CHECK_EQ_INT((int)fresh_mismatches(f.eng, f.doc), 0);
    share_close(&f);
}

/* Siblings that differ in an attribute a rule reads, or in an inline style, do not share; those that do not, do. */
EMB_TEST(attribute_and_inline_style_differences_are_not_shared)
{
    share_fx f;
    share_open(&f,
               "<div id=w><p data-x=a>1</p><p data-x=b>2</p><p data-x=a>3</p><p style=\"color: rgb(0, 0, 7)\">4</p><p>5</p>"
               "<p style=\"color: rgb(0, 0, 8)\">6</p><p style=\"color: rgb(0, 0, 8)\">7</p><p>8</p></div>",
               "p[data-x=a] { color: rgb(5, 0, 0) }", nullptr, nullptr);
    static const char *const want[8] = {"rgb(5, 0, 0)", "rgb(0, 0, 0)", "rgb(5, 0, 0)", "rgb(0, 0, 7)",
                                        "rgb(0, 0, 0)", "rgb(0, 0, 8)", "rgb(0, 0, 8)", "rgb(0, 0, 0)"};
    embi_element *w = by_id(f.doc, "w");
    for (uint32_t i = 0; i < 8; i++) {
        EMB_CHECK(el_value_is(&f, kid(w, i), EMBI_PE_NONE, "color", want[i]));
    }
    EMB_CHECK(el_style(&f, kid(w, 4)) == el_style(&f, kid(w, 7)));
    EMB_CHECK_EQ_INT((int)fresh_mismatches(f.eng, f.doc), 0);
    share_close(&f);
}

static embi_element *g_hover_el;
static bool g_hover_none;

static bool hover_hook(void *user, embi_element *el, embi_sel_pc pc)
{
    (void)user;
    if (pc != EMBI_PC_HOVER || g_hover_el == nullptr) {
        return false;
    }
    for (embi_node *n = &g_hover_el->base; n != nullptr; n = n->parent) {
        if (n == &el->base) {
            return true; /* the hovered element and its ancestors */
        }
    }
    return false;
}

static bool hover_idle(void *user)
{
    (void)user;
    return g_hover_none;
}

/* A rule reads the hover state of an ancestor: of cousins under rows that look the same, the one in the hovered row differs.
 * The sharing key does not hold the ancestors' states, so a slot made with such a rule is only taken while nothing is
 * hovered. */
EMB_TEST(an_ancestor_hover_state_is_not_shared)
{
    const char *html = "<div id=w><div class=a><span class=k>1</span></div><div class=a><span class=k>2</span></div>"
                       "<div class=a><span class=k>3</span></div></div>";
    const char *css = ".a:hover .k { color: rgb(7, 0, 0) }";
    embi_sel_hooks hooks = {nullptr, hover_hook};

    /* no idle hook: the hook may answer true for any element */
    g_hover_el = nullptr;
    g_hover_none = false;
    share_fx f;
    share_open(&f, html, css, &hooks, nullptr);
    embi_element *w = by_id(f.doc, "w");
    /* the hovered element is a row's span: the row is hovered too, the span is not looked up */
    for (uint32_t h = 0; h < 3; h++) {
        g_hover_el = kid(kid(w, h), 0);
        share_again(&f);
        for (uint32_t i = 0; i < 3; i++) {
            EMB_CHECK(el_value_is(&f, kid(kid(w, i), 0), EMBI_PE_NONE, "color", i == h ? "rgb(7, 0, 0)" : "rgb(0, 0, 0)"));
        }
    }
    /* the row hovered, not its span: the span is looked up, and its slot (the first row's span) must not be taken */
    g_hover_el = kid(w, 1);
    share_again(&f);
    for (uint32_t i = 0; i < 3; i++) {
        EMB_CHECK(el_value_is(&f, kid(kid(w, i), 0), EMBI_PE_NONE, "color", i == 1 ? "rgb(7, 0, 0)" : "rgb(0, 0, 0)"));
    }
    EMB_CHECK_EQ_INT((int)fresh_mismatches(f.eng, f.doc), 0);
    share_close(&f);

    /* with the idle hook saying nothing is hovered, the rows' children share again */
    g_hover_el = nullptr;
    g_hover_none = true;
    share_open(&f, html, css, &hooks, hover_idle);
    EMB_CHECK(share_hits(&f) >= 4); /* the second and third rows, and their spans */
    w = by_id(f.doc, "w");
    EMB_CHECK(el_value_is(&f, kid(kid(w, 2), 0), EMBI_PE_NONE, "color", "rgb(0, 0, 0)"));
    EMB_CHECK_EQ_INT((int)fresh_mismatches(f.eng, f.doc), 0);
    share_close(&f);
    g_hover_none = false;
}

/* The pseudo-elements of an element that took its style from a sharing slot are the slot element's, unless a rule that
 * generated or styled one depends on more than the shared inputs (its place, an attribute). */
EMB_TEST(pseudo_elements_are_shared_with_the_style_only_when_they_depend_on_nothing_else)
{
    share_fx f;
    share_open(&f,
               "<div id=w><div class=r><span class=c>a</span></div><div class=r><span class=c>a</span></div>"
               "<div class=r><span class=c>a</span></div><div class=r><span class=c>a</span></div></div>"
               "<ul id=u><li>a</li><li>b</li><li>c</li></ul>"
               "<div id=t><b class=t data-w=5>a</b><b class=t data-w=6>b</b></div>"
               "<div id=s><i class=s>a</i><i class=s>b</i><i class=s>c</i></div>",
               ".c::before { content: \"x\"; color: rgb(1, 1, 1) } .r:last-child .c::before { content: \"L\" }"
               " li:nth-child(2)::marker { color: rgb(2, 0, 0) } .t::after { content: \"t\"; width: attr(data-w px) }"
               " .s::after { content: \"s\" }",
               nullptr, nullptr);
    /* the second and third i take the first one's ::after (the rows' spans do not: a ::before rule reads a row's place) */
    EMB_CHECK(f.after.pseudo_shared - f.before.pseudo_shared >= 2);
    embi_element *w = by_id(f.doc, "w"), *u = by_id(f.doc, "u"), *t = by_id(f.doc, "t"), *s = by_id(f.doc, "s");
    for (uint32_t i = 0; i < 4; i++) {
        EMB_CHECK(el_value_is(&f, kid(kid(w, i), 0), EMBI_PE_BEFORE, "content", i == 3 ? "\"L\"" : "\"x\""));
        EMB_CHECK(el_value_is(&f, kid(kid(w, i), 0), EMBI_PE_BEFORE, "color", "rgb(1, 1, 1)"));
    }
    for (uint32_t i = 0; i < 3; i++) {
        EMB_CHECK(el_value_is(&f, kid(u, i), EMBI_PE_MARKER, "color", i == 1 ? "rgb(2, 0, 0)" : "rgb(0, 0, 0)"));
    }
    EMB_CHECK(el_value_is(&f, kid(t, 0), EMBI_PE_AFTER, "width", "5px"));
    EMB_CHECK(el_value_is(&f, kid(t, 1), EMBI_PE_AFTER, "width", "6px"));
    for (uint32_t i = 0; i < 3; i++) {
        EMB_CHECK(el_value_is(&f, kid(s, i), EMBI_PE_AFTER, "content", "\"s\""));
    }
    EMB_CHECK_EQ_INT((int)fresh_mismatches(f.eng, f.doc), 0);
    share_close(&f);
}

EMB_TEST_MAIN()
