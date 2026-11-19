/*
 * The fast paths the painter and the animation layer take through the style engine: the inline embi_style_value (it must give
 * what embi_style_value_slow gives for every property), the state of the document found last (forgotten with its document,
 * even when a new document takes its address), the pseudo-element styles stored on demand (embi_style_generated finds them),
 * and the change classes of a delta kept for the pairs of styles many rows share (each change gets its own pair's class).
 */
#include "emb_test.h"

#include "base/base.h"
#include "css/css.h"
#include "css/props.h"
#include "dom/dom.h"
#include "html/parser.h"
#include "style/style.h"

#include <stdio.h>
#include <string.h>

typedef struct fx {
    embi_style_engine *eng;
    embi_document *doc;
    embi_css_sheet *sheet;
} fx;

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static embi_document *parse(const char *html)
{
    embi_document *doc = embi_document_new(true);
    embi_html_parser *p = embi_html_parser_new(doc, nullptr);
    embi_html_parser_write(p, html, strlen(html));
    embi_html_parser_end(p);
    embi_html_parser_destroy(p);
    return doc;
}

static embi_css_sheet *sheet_of(const char *css)
{
    embi_css_hooks hooks = {nullptr, embi_prop_decl_ok, nullptr};
    embi_css_parse_opts opts = {nullptr, &hooks, EMBI_STR("")};
    return embi_css_sheet_parse(S(css), &opts);
}

static fx make(const char *html, const char *css)
{
    fx f;
    memset(&f, 0, sizeof f);
    f.doc = parse(html);
    f.eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    f.sheet = sheet_of(css);
    embi_css_sheet *sheets[1] = {f.sheet};
    embi_document_set_author_sheets(f.eng, f.doc, sheets, 1);
    return f;
}

static void destroy(fx *f)
{
    embi_style_forget_document(f->eng, f->doc);
    embi_document_free(f->doc);
    embi_style_engine_destroy(f->eng);
    embi_css_sheet_unref(f->sheet);
}

static embi_element *by_id(embi_document *doc, const char *id)
{
    embi_element *el = embi_get_element_by_id(doc, S(id));
    EMB_CHECK(el != nullptr);
    return el;
}

static void set_attr(embi_document *doc, embi_element *el, const char *name, const char *value)
{
    EMB_REQUIRE(embi_el_set_attribute(el, S(name), embi_dstr_from_utf8(doc->slab, S(value))) == EMBI_DOM_OK);
}

/* The red, green and blue of the computed color of el, as 0..255 (-1 when it is not an rgb color). */
static int color_rgb(embi_style_engine *e, embi_element *el)
{
    const embi_value *v = embi_style_value(embi_style_get(e, el, EMBI_PE_NONE), EMBI_PROP_color);
    if (v == nullptr || v->kind != EMBI_V_COLOR) {
        return -1;
    }
    const int r = (int)(v->color.c[0] * 255.0 + 0.5), g = (int)(v->color.c[1] * 255.0 + 0.5), b = (int)(v->color.c[2] * 255.0 + 0.5);
    return r << 16 | g << 8 | b;
}

/* Every property id (and ids past the last), on the styles of elements with many properties set, of a pseudo-element, of the
 * root and of a text-level element: the inline read gives the slow one's value, pointer for pointer. */
EMB_TEST(the_inline_value_read_equals_the_slow_one_for_every_property)
{
    fx f = make("<html id=root><body><div id=a dir=rtl>a <span id=s>s</span></div><p id=p class=t>p</p><ul><li id=l>l</li></ul></body></html>",
                "#a{margin-inline-start:3px;padding-block-end:4px;inset-inline-end:2px;border-start-start-radius:5px;color:red;"
                "width:50%;transform:rotate(3deg);opacity:.5;background-image:linear-gradient(red,blue);writing-mode:vertical-rl}"
                " .t::before{content:'x';color:blue;margin-inline-end:2px} #s{font:bold 12px serif;text-decoration:underline}"
                " li::marker{color:green}");
    embi_style_resolve_document(f.eng, f.doc);
    const embi_style *styles[8];
    uint32_t n = 0;
    styles[n++] = embi_style_get(f.eng, by_id(f.doc, "a"), EMBI_PE_NONE);
    styles[n++] = embi_style_get(f.eng, by_id(f.doc, "s"), EMBI_PE_NONE);
    styles[n++] = embi_style_get(f.eng, by_id(f.doc, "p"), EMBI_PE_NONE);
    styles[n++] = embi_style_get(f.eng, by_id(f.doc, "p"), EMBI_PE_BEFORE);
    styles[n++] = embi_style_get(f.eng, by_id(f.doc, "l"), EMBI_PE_MARKER);
    styles[n++] = embi_style_get(f.eng, by_id(f.doc, "root"), EMBI_PE_NONE);
    uint32_t bad = 0, stored = 0;
    for (uint32_t i = 0; i < n; i++) {
        EMB_REQUIRE(styles[i] != nullptr);
        for (uint32_t p = 0; p < EMBI_PROP_COUNT + 4u; p++) {
            const embi_value *a = embi_style_value(styles[i], (embi_prop_id)p);
            const embi_value *b = embi_style_value_slow(styles[i], (embi_prop_id)p);
            if (a != b) {
                SDL_Log("  style %u property %u: %p against %p", i, p, (const void *)a, (const void *)b);
                bad++;
            }
            stored += p < EMBI_PROP_COUNT && embi_g_prop_at[p] != 0 ? 1u : 0u;
        }
    }
    EMB_CHECK_EQ_INT((int)bad, 0);
    EMB_CHECK(stored > 100u * n); /* most properties take the inline read */
    EMB_CHECK(embi_style_value(nullptr, EMBI_PROP_color) == nullptr);
    /* the logical ones read their physical counterparts (the slow way) */
    EMB_CHECK(embi_g_prop_at[EMBI_PROP_margin_inline_start] == 0);
    EMB_CHECK(embi_style_value(styles[0], EMBI_PROP_margin_inline_start) == embi_style_value(styles[0], EMBI_PROP_margin_right) ||
              embi_style_value(styles[0], EMBI_PROP_margin_inline_start) == embi_style_value(styles[0], EMBI_PROP_margin_bottom) ||
              embi_style_value(styles[0], EMBI_PROP_margin_inline_start) == embi_style_value(styles[0], EMBI_PROP_margin_top));
    destroy(&f);
}

/* Two documents of one engine read in turns, one forgotten and freed, and a new one made (often where the freed one was): each
 * read gives its own document's styles. */
EMB_TEST(the_document_found_last_is_forgotten_with_its_document)
{
    embi_style_engine *e = embi_style_engine_create(nullptr, nullptr, nullptr);
    embi_css_sheet *red = sheet_of("p{color:#f00}"), *blue = sheet_of("p{color:#00f}"), *green = sheet_of("p{color:#0f0}");
    for (int round = 0; round < 8; round++) {
        embi_document *a = parse("<p id=p>a</p>"), *b = parse("<p id=p>b</p>");
        embi_css_sheet *sa[1] = {red}, *sb[1] = {blue};
        embi_document_set_author_sheets(e, a, sa, 1);
        embi_document_set_author_sheets(e, b, sb, 1);
        embi_style_resolve_document(e, a);
        embi_style_resolve_document(e, b);
        for (int k = 0; k < 3; k++) {
            EMB_CHECK_EQ_INT(color_rgb(e, by_id(a, "p")), 0xFF0000);
            EMB_CHECK_EQ_INT(color_rgb(e, by_id(b, "p")), 0x0000FF);
        }
        /* a was found last: it goes (nothing of it is found after), and a new document comes */
        EMB_CHECK_EQ_INT(color_rgb(e, by_id(a, "p")), 0xFF0000);
        embi_style_restyle_stats st;
        embi_style_restyle_stats_get(e, a, &st);
        EMB_CHECK(st.full_passes + st.partial_passes > 0);
        embi_style_forget_document(e, a);
        embi_style_restyle_stats_get(e, a, &st);
        EMB_CHECK(st.full_passes == 0 && st.partial_passes == 0 && st.total_restyled == 0);
        embi_document_free(a);
        embi_document *c = parse("<p id=p>c</p>");
        embi_css_sheet *sc[1] = {green};
        embi_document_set_author_sheets(e, c, sc, 1);
        embi_style_resolve_document(e, c);
        EMB_CHECK_EQ_INT(color_rgb(e, by_id(c, "p")), 0x00FF00);
        EMB_CHECK_EQ_INT(color_rgb(e, by_id(b, "p")), 0x0000FF);
        set_attr(c, by_id(c, "p"), "style", "color:#f0f");
        embi_style_resolve_document(e, c);
        EMB_CHECK_EQ_INT(color_rgb(e, by_id(c, "p")), 0xFF00FF);
        embi_style_forget_document(e, b);
        embi_document_free(b);
        embi_style_forget_document(e, c);
        embi_document_free(c);
    }
    embi_style_engine_destroy(e);
    embi_css_sheet_unref(red);
    embi_css_sheet_unref(blue);
    embi_css_sheet_unref(green);
}

/* A pseudo-element style computed on demand (::selection, ::backdrop) is stored, and embi_style_generated finds it after;
 * one that was never asked for is not found. */
EMB_TEST(pseudo_styles_stored_on_demand_are_found_after)
{
    fx f = make("<html><body><p id=p>text</p><p id=q>more</p></body></html>",
                "p::backdrop{color:#f00} p::selection{color:#0f0}");
    embi_style_resolve_document(f.eng, f.doc);
    embi_element *p = by_id(f.doc, "p"), *q = by_id(f.doc, "q");
    static const embi_sel_pseudo pes[] = {EMBI_PE_SELECTION, EMBI_PE_BACKDROP};
    for (int i = 0; i < 2; i++) {
        EMB_CHECK(embi_style_generated(f.eng, p, pes[i]) == nullptr);
        const embi_style *s = embi_style_get(f.eng, p, pes[i]);
        EMB_REQUIRE(s != nullptr);
        EMB_CHECK(embi_style_generated(f.eng, p, pes[i]) == s);
        EMB_CHECK(embi_style_generated(f.eng, q, pes[i]) == nullptr); /* stored for p only */
    }
    destroy(&f);
}

static const embi_style_change *find_change(const embi_style_delta *d, const embi_element *el)
{
    for (uint32_t i = 0; i < d->nchanges; i++) {
        if (d->changes[i].el == el) {
            return &d->changes[i];
        }
    }
    return nullptr;
}

/* Many rows that share their styles change together, in four ways in one delta: the color alone, a background color, a width (a
 * layout change), an opacity (paint, not colors); some rows with a ::before whose color changes too. Each change gets the class
 * and the color flags of its own pair of styles. */
EMB_TEST(the_classes_of_a_delta_are_the_pairs_own)
{
    embi_incr_set_verify(2);
    static char html[8192];
    int len = snprintf(html, sizeof html, "<html><body><ul>");
    enum { ROWS = 48 };
    for (int i = 0; i < ROWS; i++) {
        len += snprintf(html + len, sizeof html - (size_t)len, "<li id=r%d%s>row %d</li>", i, i % 8 >= 6 ? " class=p" : "", i);
    }
    (void)snprintf(html + len, sizeof html - (size_t)len, "</ul></body></html>");
    fx f = make(html, "li{display:block} .c{color:#f00} .b{background-color:#ff0} .w{width:120px} .o{opacity:.5} .p::before{content:'>'}"
                      " .p.c::before{color:#00f} .p.b::before{color:#0f0}");
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_delta d;
    embi_style_take_delta(f.eng, f.doc, &d);
    embi_style_release_grave(f.eng, f.doc);
    static const char *const how[4] = {"c", "b", "w", "o"};
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < ROWS; i++) {
            char id[16], cls[16];
            (void)snprintf(id, sizeof id, "r%d", i);
            (void)snprintf(cls, sizeof cls, "%s%s", i % 8 >= 6 ? "p " : "", round == 2 ? "" : how[(i + round) % 4]);
            set_attr(f.doc, by_id(f.doc, id), "class", cls);
        }
        embi_style_resolve_document(f.eng, f.doc);
        embi_style_take_delta(f.eng, f.doc, &d);
        EMB_CHECK(!d.lost);
        /* the result of the first row of each kind of change (the pair of classes it went between), which the others match */
        const embi_style_change *first[5][5] = {{nullptr}};
        uint32_t kinds = 0;
        for (int i = 0; i < ROWS; i++) {
            char id[16];
            (void)snprintf(id, sizeof id, "r%d", i);
            embi_element *el = by_id(f.doc, id);
            const embi_style_change *c = find_change(&d, el);
            EMB_REQUIRE(c != nullptr);
            const uint8_t want = embi_style_classify(c->old_style, embi_style_get(f.eng, el, EMBI_PE_NONE));
            /* the class the row had and the one it has (4: none) */
            const int was = round == 0 ? 4 : (i + round - 1) % 4, now = round == 2 ? 4 : (i + round) % 4;
            if (c->pseudo) {
                EMB_CHECK(c->cls >= want && !c->colors && !c->color_only);
            } else {
                EMB_CHECK_EQ_INT((int)c->cls, (int)want);
                const bool w_or_o = was == 2 || was == 3 || now == 2 || now == 3;
                if (w_or_o) {
                    EMB_CHECK(!c->colors); /* a width or an opacity is not a color */
                } else if (round != 1) {
                    EMB_CHECK(c->colors); /* a color or a background color, alone */
                    EMB_CHECK(!c->color_only || was == 0 || now == 0);
                }
                if (i % 8 < 6) {
                    const embi_style_change *f0 = first[was][now];
                    if (f0 == nullptr) {
                        first[was][now] = c;
                        kinds++;
                    } else {
                        EMB_CHECK(f0->cls == c->cls && f0->colors == c->colors && f0->color_only == c->color_only);
                    }
                }
            }
            if (i % 8 >= 6 && (was <= 1 || now <= 1)) {
                EMB_CHECK(c->pseudo); /* the color of its ::before changed */
            }
        }
        EMB_CHECK_EQ_INT((int)kinds, 4);
        embi_style_release_grave(f.eng, f.doc);
    }
    EMB_CHECK(embi_incr_verify_failures() == 0);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* Rows that all had one style go to 96 styles of their own in one delta, half by a color and half by a width: more pairs than
 * the classes kept for a delta, so they share places there; each change still gets its own pair's class. */
EMB_TEST(many_pairs_of_one_delta_get_their_own_classes)
{
    embi_incr_set_verify(2);
    enum { ROWS = 96 };
    static char html[8192], css[8192];
    int len = snprintf(html, sizeof html, "<html><body>");
    int cl = 0;
    for (int i = 0; i < ROWS; i++) {
        len += snprintf(html + len, sizeof html - (size_t)len, "<div id=r%d>row</div>", i);
        cl += snprintf(css + cl, sizeof css - (size_t)cl, i % 2 == 0 ? ".k%d{color:#%06x}" : ".k%d{width:%dpx}", i,
                       i % 2 == 0 ? 0x010203 * (i + 1) : 100 + i);
    }
    (void)snprintf(html + len, sizeof html - (size_t)len, "</body></html>");
    fx f = make(html, css);
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_delta d;
    embi_style_take_delta(f.eng, f.doc, &d);
    embi_style_release_grave(f.eng, f.doc);
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < ROWS; i++) {
            char id[16], cls[16];
            (void)snprintf(id, sizeof id, "r%d", i);
            (void)snprintf(cls, sizeof cls, "k%d", round == 0 ? i : (i + 2) % ROWS);
            set_attr(f.doc, by_id(f.doc, id), "class", cls);
        }
        embi_style_resolve_document(f.eng, f.doc);
        embi_style_take_delta(f.eng, f.doc, &d);
        uint32_t bad = 0;
        for (int i = 0; i < ROWS; i++) {
            char id[16];
            (void)snprintf(id, sizeof id, "r%d", i);
            embi_element *el = by_id(f.doc, id);
            const embi_style_change *c = find_change(&d, el);
            EMB_REQUIRE(c != nullptr);
            const embi_style *now = embi_style_get(f.eng, el, EMBI_PE_NONE);
            bad += c->cls == embi_style_classify(c->old_style, now) ? 0u : 1u;
            bad += c->colors == (i % 2 == 0) ? 0u : 1u;
        }
        EMB_CHECK_EQ_INT((int)bad, 0);
        embi_style_release_grave(f.eng, f.doc);
    }
    EMB_CHECK(embi_incr_verify_failures() == 0);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* The attributes that reach below the element without a selector naming them (dir, lang): set on a parent, they restyle the
 * descendants that :dir() and :lang() select; the partial restyle equals a full one. */
EMB_TEST(dir_and_lang_on_a_parent_restyle_the_descendants)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    fx f = make("<html><body><div id=p><p><span id=s>text</span></p></div></body></html>",
                "span:dir(rtl){color:#f00} span:lang(fr){background-color:#00f}");
    embi_style_resolve_document(f.eng, f.doc);
    embi_element *p = by_id(f.doc, "p"), *sp = by_id(f.doc, "s");
    EMB_CHECK(color_rgb(f.eng, sp) != 0xFF0000);
    set_attr(f.doc, p, "dir", "rtl");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(color_rgb(f.eng, sp), 0xFF0000);
    set_attr(f.doc, p, "lang", "fr");
    embi_style_resolve_document(f.eng, f.doc);
    const embi_value *bg = embi_style_value(embi_style_get(f.eng, sp, EMBI_PE_NONE), EMBI_PROP_background_color);
    EMB_CHECK(bg != nullptr && bg->kind == EMBI_V_COLOR && bg->color.c[2] > 0.99);
    set_attr(f.doc, p, "dir", "ltr");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(color_rgb(f.eng, sp) != 0xFF0000);
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    destroy(&f);
    embi_incr_set_verify(0);
}

EMB_TEST_MAIN()
