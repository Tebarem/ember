/*
 * The Unicode tables of kb_text_shape (SZ4). With EMBER_COMPRESS_ASSETS (EMBER_LZ_ASSETS) on a little-endian target the 26
 * property tables are zero-initialized statics of kb_impl.c that embi_kb_tables_init fills from LZ-compressed streams; no
 * kbts_ function that reads a Unicode table (shaping, glyph lookup, shape configs, segmentation) may run before it.
 * Elsewhere kb carries the tables itself and the call is a no-op that compiles to nothing.
 */
#ifndef EMBER_TEXT_KB_INIT_H
#define EMBER_TEXT_KB_INIT_H

#include <SDL3/SDL_endian.h>

#if defined(EMBER_LZ_ASSETS) && SDL_BYTEORDER == SDL_LIL_ENDIAN
#define EMBI_KB_LZ_TABLES 1
#endif

#ifdef EMBI_KB_LZ_TABLES
/* Expands the tables once per process (thread-safe: a thread that arrives while another expands waits for it). Cheap when
 * they are ready: one atomic load. A damaged stream (a build defect) is logged; the tables then stay zero. */
void embi_kb_tables_init(void);
#else
static inline void embi_kb_tables_init(void) {}
#endif

#ifdef EMBI_KB_LZ_TABLES
#include <stddef.h>
/* Test hook (tests/unit/text/test_text_kbtables.c; defined only in a build with EMBER_TESTS): the library's copy of table
 * number index, in the order of EMBI_KB_TABLES (generated), and its size in bytes. nullptr past the last. */
const void *embi_kb_table_for_test(size_t index, size_t *size);
#endif

#endif
