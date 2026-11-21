#include "dom/internal.h"

void embi_document_idmap_invalidate(embi_document *doc)
{
    doc->idmap_dirty = true;
}

void embi_document_idmap_subtree(embi_document *doc, const embi_node *root)
{
    if (doc->idmap_dirty) {
        return;
    }
    for (const embi_node *n = root; n != nullptr; n = embi_next_in_tree(root, n)) {
        if (n->type == EMBI_NODE_ELEMENT && embi_el_id((const embi_element *)n) != 0) {
            doc->idmap_dirty = true;
            return;
        }
    }
}

/* An id borne by more than one element: the value of its entry has this bit (elements are aligned). */
#define IDMAP_SHARED 1u

/* Rebuilds the map from the connected tree. The first element in tree order wins. */
static void idmap_rebuild(embi_document *doc)
{
    embi_hashmap_clear(&doc->idmap);
    for (embi_node *n = doc->base.first_child; n; n = embi_next_in_tree(&doc->base, n)) {
        if (n->type != EMBI_NODE_ELEMENT) {
            continue;
        }
        embi_atom id = embi_el_id((embi_element *)n);
        uint64_t existing = 0;
        if (id && !embi_hashmap_get(&doc->idmap, id, &existing)) {
            embi_hashmap_put(&doc->idmap, id, (uint64_t)(uintptr_t)n);
        } else if (id && (existing & IDMAP_SHARED) == 0) {
            embi_hashmap_put(&doc->idmap, id, existing | IDMAP_SHARED);
        }
    }
    doc->idmap_dirty = false;
}

embi_element *embi_document_unique_id(embi_document *doc, embi_atom id)
{
    if (id == 0) {
        return nullptr;
    }
    if (doc->idmap_dirty) {
        idmap_rebuild(doc);
    }
    uint64_t value = 0;
    if (!embi_hashmap_get(&doc->idmap, id, &value) || (value & IDMAP_SHARED) != 0) {
        return nullptr;
    }
    return (embi_element *)(uintptr_t)value;
}

embi_element *embi_get_element_by_id(embi_document *doc, embi_str id)
{
    if (id.len == 0) {
        return nullptr;
    }
    if (doc->idmap_dirty) {
        idmap_rebuild(doc);
    }
    /* A string that was never interned cannot be an id of any element. */
    embi_atom key = embi_dom_atom_find(id.ptr, id.len);
    if (key == 0) {
        return nullptr;
    }
    uint64_t value = 0;
    if (embi_hashmap_get(&doc->idmap, key, &value)) {
        return (embi_element *)(uintptr_t)(value & ~(uint64_t)IDMAP_SHARED);
    }
    return nullptr;
}
