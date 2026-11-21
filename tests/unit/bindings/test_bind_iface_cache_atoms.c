/* The bindings' cache of element interfaces (bind.c) is keyed by atom id. An id other than a static one names another
 * string after embi_atom_shutdown, so an entry made before must not answer for the name that takes its id after. This
 * test frees the atom table, so it has an executable of its own. */
#include "emb_test.h"

#include "bindings/bind.h"
#include "bindings/gen/types.h"
#include "dom/dom.h"

EMB_TEST(bind_tag_interface_cache_is_dropped_with_the_atom_table)
{
    const embi_atom old = embi_atom_intern("zz-cache-elt", 12);
    const uint16_t old_iface = embi_bind_iface_for_tag_cached(EMBI_NS_HTML, old);
    EMB_CHECK_EQ_INT(old_iface, embi_bind_iface_for_tag(EMBI_NS_HTML, old));
    EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(EMBI_NS_HTML, old), old_iface);
    const uint32_t gen = embi_atom_generation();
    embi_atom_shutdown();
    embi_dom_atom_cache_reset();
    EMB_CHECK(embi_atom_generation() != gen);
    /* intern other names until one takes the old id */
    embi_atom reused = 0;
    char name[32];
    for (uint32_t i = 0; i < old + 16u && reused == 0; i++) {
        const int n = SDL_snprintf(name, sizeof name, "zq%u", (unsigned)i);
        if (embi_atom_intern(name, (uint32_t)n) == old) {
            reused = old;
        }
    }
    EMB_CHECK(reused == old);
    const uint16_t want = embi_bind_iface_for_tag(EMBI_NS_HTML, reused);
    EMB_CHECK(want != old_iface); /* "zq…" is an unknown element, "zz-cache-elt" a custom element name */
    EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(EMBI_NS_HTML, reused), want);
    /* the static names keep their ids and their interfaces */
    EMB_CHECK_EQ_INT(embi_bind_iface_for_tag_cached(EMBI_NS_HTML, EMBI_ATOM_div), EMBI_IF_HTMLDivElement);
    embi_atom_shutdown();
    embi_dom_atom_cache_reset();
}

EMB_TEST_MAIN()
