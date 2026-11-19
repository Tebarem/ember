/*
 * The short cuts the painter takes for every box: border colors resolved only for a border that is drawn, radii of zero
 * skipped, and the spaces at the ends of a decorated run found in the text itself. What they paint must not change: the colors
 * of each side, the radii in px, percentages and pairs, and decorations that leave out the spaces at the ends of a run.
 */
#include "paint_harness.h"

static const embi_ditem *nth_kind(const embi_dl *d, uint8_t k, uint32_t n)
{
    for (uint32_t i = 0; i < d->items.len; i++) {
        if (d->items.data[i].kind == k && n-- == 0) {
            return &d->items.data[i];
        }
    }
    return nullptr;
}

/* Borders with a color per side, one side not drawn, and a border color that is the current color. */
EMB_TEST(border_colors_are_those_of_each_side)
{
    ph h = ph_make("<style>div{width:40px;height:20px;margin:4px;border-style:solid}"
                   " #a{border-width:2px;border-color:#f00 #0f0 #00f #ff0} #b{border-width:0 3px 0 0;border-right-color:#0ff}"
                   " #c{border-width:1px;color:#f0f} #d{border-width:0;border-color:#123456}</style>"
                   "<div id=a></div><div id=b></div><div id=c></div><div id=d></div>",
                   "");
    const embi_ditem *a = nth_kind(&h.dl, EMBI_DI_BORDER, 0), *b = nth_kind(&h.dl, EMBI_DI_BORDER, 1),
                     *c = nth_kind(&h.dl, EMBI_DI_BORDER, 2);
    EMB_REQUIRE(a != nullptr && b != nullptr && c != nullptr);
    EMB_CHECK(nth_kind(&h.dl, EMBI_DI_BORDER, 3) == nullptr); /* #d draws none */
    EMB_CHECK_EQ_INT(a->colors[0], 0xFF0000FFu);
    EMB_CHECK_EQ_INT(a->colors[1], 0xFF00FF00u);
    EMB_CHECK_EQ_INT(a->colors[2], 0xFFFF0000u);
    EMB_CHECK_EQ_INT(a->colors[3], 0xFF00FFFFu);
    EMB_CHECK_EQ_INT(b->colors[1], 0xFFFFFF00u);
    for (int i = 0; i < 4; i++) {
        EMB_CHECK_EQ_INT(c->colors[i], 0xFFFF00FFu); /* currentcolor */
    }
    ph_free(&h);
}

/* Radii of zero, in px, in percent of the box and as two values (the circular radius of the item is the smaller). */
EMB_TEST(radii_of_boxes_are_kept)
{
    ph h = ph_make("<style>div{width:100px;height:40px;margin:4px;background-color:#ccc}"
                   " #b{border-radius:6px} #c{border-radius:0 10% 0 8px} #d{border-top-left-radius:12px 6px}</style>"
                   "<div id=a></div><div id=b></div><div id=c></div><div id=d></div>",
                   "");
    const embi_ditem *f[4];
    for (uint32_t i = 0; i < 4; i++) {
        f[i] = nth_kind(&h.dl, EMBI_DI_FILL, i);
        EMB_REQUIRE(f[i] != nullptr);
    }
    for (int k = 0; k < 4; k++) {
        EMB_CHECK(f[0]->radii[k] == 0.0f);
        EMB_CHECK(f[1]->radii[k] == 6.0f);
    }
    EMB_CHECK(f[2]->radii[0] == 0.0f && f[2]->radii[1] > 3.9f && f[2]->radii[1] < 10.1f && f[2]->radii[2] == 0.0f &&
              f[2]->radii[3] == 8.0f);
    EMB_CHECK(f[3]->radii[0] > 0.0f && f[3]->radii[1] == 0.0f);
    ph_free(&h);
}

/* The width of the first decoration of the page. */
static float deco_width(const char *html)
{
    ph h = ph_make(html, "");
    const embi_ditem *d = nth_kind(&h.dl, EMBI_DI_DECORATION, 0);
    const float w = d != nullptr ? d->rect[2] : -1.0f;
    ph_free(&h);
    return w;
}

/* An underline leaves out the spaces at the ends of its run: a space, a tab, a no-break space and a fixed width space. */
EMB_TEST(decorations_leave_out_the_spaces_at_the_ends)
{
    static const char *const style = "<style>span{text-decoration:underline;white-space:pre;font:16px monospace}</style>";
    char buf[256];
    (void)SDL_snprintf(buf, sizeof buf, "%s<span>abc</span>", style);
    const float plain = deco_width(buf);
    EMB_REQUIRE(plain > 0.0f);
    static const char *const ends[] = {" ", "\t", "\xC2\xA0", "\xE2\x80\x83", "\xE3\x80\x80"};
    for (int i = 0; i < 5; i++) {
        (void)SDL_snprintf(buf, sizeof buf, "%s<span>%sabc%s</span>", style, ends[i], ends[i]);
        const float w = deco_width(buf);
        if (w < plain - 0.5f || w > plain + 0.5f) {
            SDL_Log("  space %d: %g against %g", i, (double)w, (double)plain);
        }
        EMB_CHECK(w > plain - 0.5f && w < plain + 0.5f);
    }
}

EMB_TEST_MAIN()
