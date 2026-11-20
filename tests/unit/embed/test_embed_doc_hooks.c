/*
 * The document hooks of a view that keep its sheets current (src/embed/doc.c): which elements hold a sheet, and the
 * <style> and <link> elements that enter or leave the document, directly or inside a subtree built before it is inserted.
 * Views need an offscreen device: those tests skip (77) without one.
 */
#include "input_rig.h"

#include "dom/dom.h"

#include <stdio.h>

#define SETUP(html)                                                                                        \
    emb_runtime *rt = emb_runtime_create(nullptr);                                                         \
    EMB_REQUIRE(rt != nullptr);                                                                            \
    embi_gpu *g = nullptr;                                                                                 \
    emb_view *v = nullptr;                                                                                 \
    OPEN_HTML_OR_SKIP(v, rt, g, html)

/* is_sheet_element looks at the name's text only for atoms past the static ones: no static atom other than style and link
 * spells either in any case. */
EMB_TEST(no_other_static_atom_spells_style_or_link)
{
    uint32_t found = 0;
    for (embi_atom a = 1; a < EMBI_ATOM_STATIC_COUNT; a++) {
        const embi_str s = embi_atom_str(a);
        if (embi_str_ieq(s, EMBI_STR("style")) || embi_str_ieq(s, EMBI_STR("link"))) {
            EMB_CHECK(a == EMBI_ATOM_style || a == EMBI_ATOM_link);
            found++;
        }
    }
    EMB_CHECK_EQ_INT((int)found, 2);
}

/* A <style> built inside a subtree that is not in the document applies once the subtree is inserted, and stops applying
 * when it leaves; one added to or taken from a subtree that stays outside the document changes nothing. */
EMB_TEST(sheets_follow_subtrees_built_outside_the_document)
{
    SETUP("<!doctype html><body style=\"margin:0\"><div id=x style=\"height:10px\">x</div>");
    (void)embi_view_update(v);
    EMB_CHECK_EQ_STR(run(v, "window.w0 = document.getElementById('x').offsetWidth; String(w0 > 100)"), "true");
    /* built outside, then inserted */
    (void)run(v, "window.d = document.createElement('div'); d.innerHTML = '<p>p</p>'; "
                 "d.firstChild.appendChild(document.createElement('style')).textContent = '#x{width:77px}'; true");
    (void)embi_view_update(v);
    EMB_CHECK_EQ_STR(run(v, "String(document.getElementById('x').offsetWidth == w0)"), "true");
    (void)run(v, "document.body.appendChild(d); true");
    (void)embi_view_update(v);
    EMB_CHECK_EQ_STR(run(v, "String(document.getElementById('x').offsetWidth)"), "77");
    /* taken out with its subtree */
    (void)run(v, "d.remove(); true");
    (void)embi_view_update(v);
    EMB_CHECK_EQ_STR(run(v, "String(document.getElementById('x').offsetWidth == w0)"), "true");
    /* changed while outside (removed from the detached subtree, another added), then inserted again */
    (void)run(v, "d.querySelector('style').remove(); d.appendChild(document.createElement('style')).textContent = "
                 "'#x{width:55px}'; true");
    (void)embi_view_update(v);
    EMB_CHECK_EQ_STR(run(v, "String(document.getElementById('x').offsetWidth == w0)"), "true");
    (void)run(v, "document.body.insertBefore(d, document.body.firstChild); true");
    (void)embi_view_update(v);
    EMB_CHECK_EQ_STR(run(v, "String(document.getElementById('x').offsetWidth)"), "55");
    /* a sheet's text changed in the document */
    (void)run(v, "d.querySelector('style').textContent = '#x{width:33px}'; true");
    (void)embi_view_update(v);
    EMB_CHECK_EQ_STR(run(v, "String(document.getElementById('x').offsetWidth)"), "33");
    rig_close(v, g, rt);
}

RIG_MAIN()
