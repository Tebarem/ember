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
    EMB_CHECK(embi_style_custom_text(s, name, &sb));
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

    /* A positional selector disables sharing: the identical siblings differ, and none is reused. */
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

    /* Where nothing reads the place or an attribute, the siblings the selectors tell apart but the cascade does not share. */
    embi_document *doc2 = parse_doc(
        "<div id=w><p id=a class=k>1</p><p id=b class=k>2</p><p id=c class=k>3</p><p id=d class=k>4</p><p id=e class=k>5</p></div>");
    embi_css_sheet *sheet2 = parse_css(".k:nth-child(odd) { color: rgb(1, 2, 3); } .k:nth-child(even) { color: rgb(1, 2, 3); } .k:nth-child(5) { width: 5px; }");
    embi_css_sheet *sheets2[1] = {sheet2};
    embi_document_set_author_sheets(eng, doc2, sheets2, 1);
    embi_style_stats s2 = {0};
    embi_style_engine_stats(eng, &s2);
    embi_style_resolve_document(eng, doc2);
    embi_style_stats s3 = {0};
    embi_style_engine_stats(eng, &s3);
    EMB_CHECK(s3.match_hits - s2.match_hits >= 2);
    EMB_CHECK(value_of(eng, by_id(doc2, "d"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "5px") != 0);
    EMB_CHECK(value_of(eng, by_id(doc2, "e"), "width", text, sizeof text));
    EMB_CHECK(strcmp(text, "5px") == 0);
    EMB_CHECK(value_of(eng, by_id(doc2, "e"), "color", text, sizeof text));
    EMB_CHECK(strcmp(text, "rgb(1, 2, 3)") == 0);
    embi_style_forget_document(eng, doc2);
    embi_document_free(doc2);
    embi_css_sheet_unref(sheet);
    embi_css_sheet_unref(sheet2);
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

EMB_TEST_MAIN()
