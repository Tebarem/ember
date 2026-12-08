/*
 * SZ4: the Unicode tables of kb_text_shape in an EMBER_COMPRESS_ASSETS build. The library holds them as zero-initialized
 * statics that embi_kb_tables_init fills from LZ-compressed streams. This file includes the vendored header with its
 * implementation (static, so it does not meet the library's copy) and so has the 26 original tables; after the init every
 * table of the library must equal its original byte for byte. Built only when the assets are compressed
 * (tests/CMakeLists.txt, which also gives this file the kb include directory and -w for kb's own warnings).
 */
#define KB_TEXT_SHAPE_STATIC
#define KB_TEXT_SHAPE_IMPLEMENTATION
#include "kb_text_shape.h"

#include "emb_test.h"

#include "ember_kb/kb_tables.h"
#include "text/kb_init.h"

#include <stdio.h>
#include <string.h>

#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>

#ifndef EMBI_KB_LZ_TABLES
#error "this test belongs to a build that stores the kb tables compressed"
#endif

typedef struct {
    const char *name;
    const void *original;
    size_t size;
} table_ref;

static const table_ref g_refs[] = {
#define EMBI_REF(array, stream) {#array, array, sizeof array},
    EMBI_KB_TABLES(EMBI_REF)
#undef EMBI_REF
};
#define NREFS (sizeof g_refs / sizeof g_refs[0])

/* Number of tables of the library that differ from the original (or have another size). */
static size_t mismatches(void)
{
    size_t bad = 0;
    for (size_t i = 0; i < NREFS; i++) {
        size_t n = 0;
        const void *lib = embi_kb_table_for_test(i, &n);
        if (lib == nullptr || n != g_refs[i].size || memcmp(lib, g_refs[i].original, n) != 0) {
            SDL_Log("kb table %s differs", g_refs[i].name);
            bad++;
        }
    }
    return bad;
}

#define NTHREADS 8

static SDL_AtomicInt g_go;
static SDL_AtomicInt g_failed;
static uint64_t g_ticks[NTHREADS];

static int worker(void *arg)
{
    size_t id = (size_t)(uintptr_t)arg;
    while (SDL_GetAtomicInt(&g_go) == 0) {
        SDL_CPUPauseInstruction();
    }
    uint64_t t0 = SDL_GetPerformanceCounter();
    embi_kb_tables_init();
    g_ticks[id] = SDL_GetPerformanceCounter() - t0;
    /* Whoever returns from the init, whether it did the work or waited for it, sees all the tables complete. */
    if (mismatches() != 0) {
        SDL_AddAtomicInt(&g_failed, 1);
    }
    return 0;
}

/* Runs first (tests run in registration order): the first init of the process, raced by several threads. */
EMB_TEST(tables_equal_the_originals_after_a_raced_first_init)
{
    EMB_CHECK_EQ_INT((int)NREFS, 26);
    SDL_Thread *threads[NTHREADS];
    for (size_t i = 0; i < NTHREADS; i++) {
        threads[i] = SDL_CreateThread(worker, "kbtables", (void *)(uintptr_t)i);
        EMB_CHECK(threads[i] != nullptr);
    }
    SDL_SetAtomicInt(&g_go, 1);
    for (size_t i = 0; i < NTHREADS; i++) {
        SDL_WaitThread(threads[i], nullptr);
    }
    EMB_CHECK_EQ_INT(SDL_GetAtomicInt(&g_failed), 0);
    uint64_t longest = 0;
    for (size_t i = 0; i < NTHREADS; i++) {
        if (g_ticks[i] > longest) {
            longest = g_ticks[i];
        }
    }
    printf("kb tables: first init (the thread that expanded them) took %.0f us\n",
           (double)longest * 1e6 / (double)SDL_GetPerformanceFrequency());
}

EMB_TEST(init_is_safe_to_call_again)
{
    for (int i = 0; i < 3; i++) {
        embi_kb_tables_init();
    }
    EMB_CHECK_EQ_INT((int)mismatches(), 0);
    uint64_t t0 = SDL_GetPerformanceCounter();
    for (int i = 0; i < 1000; i++) {
        embi_kb_tables_init();
    }
    uint64_t dt = SDL_GetPerformanceCounter() - t0;
    printf("kb tables: a repeated init takes %.0f ns\n", (double)dt * 1e9 / (double)SDL_GetPerformanceFrequency() / 1000.0);
}

EMB_TEST(the_hook_ends_past_the_last_table)
{
    size_t n = 0;
    EMB_CHECK(embi_kb_table_for_test(NREFS, &n) == nullptr);
    EMB_CHECK(embi_kb_table_for_test(0, &n) != nullptr);
}

EMB_TEST_MAIN()
