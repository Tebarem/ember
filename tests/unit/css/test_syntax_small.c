/*
 * Short texts tokenize into a caller's buffer and build their component value tree in buffers on the stack. These
 * check that the result is the heap path's: the tokens of embi_css_tokenize_buf against embi_css_tokenize_vec, and
 * the tree of embi_css_parse_cvs against the tree of the same text with a comment appended (no more tokens, but a
 * text too long for the buffer), around the buffer sizes, with nesting, escapes, NULs and CRLF.
 */
#include "emb_test.h"

#include "css/css.h"
#include "css_dump.h"

#include <string.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static bool same_tokens(const embi_css_token_vec *x, const embi_css_token_vec *y)
{
    if (x->len != y->len) {
        return false;
    }
    for (uint32_t i = 0; i < x->len; i++) {
        const embi_css_token *a = &x->data[i];
        const embi_css_token *b = &y->data[i];
        if (a->type != b->type || a->flag != b->flag || a->start != b->start || a->end != b->end ||
            !embi_str_eq(a->value, b->value) || !embi_str_eq(a->repr, b->repr) || a->num != b->num || a->cp != b->cp ||
            a->cp_end != b->cp_end) {
            return false;
        }
    }
    return true;
}

static void dump_cvs(embi_sb *sb, embi_arena *a, embi_str text)
{
    sb->len = 0;
    cd_cv_list(sb, embi_css_parse_cvs(a, text));
}

/* The texts: built from pieces repeated to land on both sides of 32 bytes and of 32 tokens. */
static const char *const k_pieces[] = {
    "a", "b ", "1px ", "f(", ")", "[x]", "{y:z}", "\\41 ", "'s'", "#id ", "url(u) ", "\r\n", "u+1?", "/**/", "-",
};

EMB_TEST(css_small_tokens_equal_the_heap_vector)
{
    embi_arena a;
    embi_arena_init(&a, 4096);
    embi_css_token buf[32];
    int local = 0;
    char text[256];
    for (uint32_t p = 0; p < sizeof k_pieces / sizeof k_pieces[0]; p++) {
        for (uint32_t reps = 0; reps < 40; reps++) {
            size_t w = 0;
            for (uint32_t r = 0; r < reps && w + 16 < sizeof text; r++) {
                const char *piece = k_pieces[(p + r) % (sizeof k_pieces / sizeof k_pieces[0])];
                memcpy(text + w, piece, strlen(piece));
                w += strlen(piece);
            }
            embi_str t = {text, (uint32_t)w};
            embi_css_token_vec heap_v, small_v;
            embi_css_tokenize_vec(&a, t, &heap_v);
            bool heap = embi_css_tokenize_buf(&a, t, &small_v, buf, 32);
            EMB_CHECK(same_tokens(&heap_v, &small_v));
            size_t n = w; /* the preprocessed length: CR LF becomes LF */
            for (size_t i = 0; i + 1 < w; i++) {
                n -= text[i] == '\r' && text[i + 1] == '\n';
            }
            EMB_CHECK(heap == (n >= 32));
            if (!heap) {
                local++;
                EMB_CHECK(small_v.data == buf && small_v.cap == 32);
            } else {
                embi_vec_free(&small_v);
            }
            embi_vec_free(&heap_v);
        }
    }
    /* a NUL grows the text in preprocessing (to U+FFFD, three bytes): ten make 30 bytes, eleven 33 */
    const char nuls[11] = {0};
    embi_css_token_vec v;
    bool heap = embi_css_tokenize_buf(&a, (embi_str){nuls, 10}, &v, buf, 32);
    EMB_CHECK(!heap && v.len == 1);
    heap = embi_css_tokenize_buf(&a, (embi_str){nuls, 11}, &v, buf, 32);
    EMB_CHECK(heap && v.len == 1);
    embi_vec_free(&v);
    EMB_CHECK(local > 30);
    embi_arena_free(&a);
}

EMB_TEST(css_small_trees_equal_the_heap_path)
{
    embi_arena a;
    embi_arena_init(&a, 4096);
    embi_sb small = {0}, big = {0};
    char text[512], padded[640];
    int checked = 0;
    for (uint32_t depth = 0; depth < 6; depth++) {
        for (uint32_t n = 0; n < 40; n++) {
            /* depth nested blocks around n tokens: 2 * depth + n tokens and more, through 32 */
            size_t w = 0;
            for (uint32_t d = 0; d < depth; d++) {
                const char *open = d % 3 == 0 ? "f(" : d % 3 == 1 ? "[" : "{";
                memcpy(text + w, open, strlen(open));
                w += strlen(open);
            }
            for (uint32_t i = 0; i < n; i++) {
                text[w++] = i % 2 ? ' ' : (char)('a' + i % 26);
            }
            for (uint32_t d = depth; d-- > 0;) {
                text[w++] = d % 3 == 0 ? ')' : d % 3 == 1 ? ']' : '}';
            }
            /* also the same without its closers: the open blocks end at EOF */
            for (int unclosed = 0; unclosed < 2; unclosed++) {
                size_t len = unclosed ? w - depth : w;
                memcpy(padded, text, len);
                memcpy(padded + len, "/*0123456789012345678901234567890123456789*/", 44);
                dump_cvs(&small, &a, (embi_str){text, (uint32_t)len});
                dump_cvs(&big, &a, (embi_str){padded, (uint32_t)len + 44});
                /* an empty dump has no buffer, which memcmp must not be given */
                EMB_CHECK(small.len == big.len && (small.len == 0 || memcmp(small.data, big.data, small.len) == 0));
                checked++;
            }
        }
    }
    /* a fixed case with its expected dump, to see the dumps are not both empty */
    dump_cvs(&small, &a, S("a f(b [c]) {d}"));
    EMB_CHECK(small.len > 10);
    EMB_CHECK(checked == 480);
    embi_sb_free(&small);
    embi_sb_free(&big);
    embi_arena_free(&a);
}

EMB_TEST_MAIN()
