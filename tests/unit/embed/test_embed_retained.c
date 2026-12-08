/*
 * The retained scene of the view's renderer (gpu/scene.h, embed/gfx.c): the root frames of a draw are cut into chunks by the
 * items' hashes and the renderer keeps the chunks between draws. Each pixel test renders the same steps through two views,
 * one retained and one recording every item (embi_gfx_set_retained), and requires equal pixels; the draw statistics prove
 * what a full draw of an unchanged or slightly changed list records. Without a GPU device the tests skip.
 */
#include "emb_test.h"

#include "embed/doc.h"
#include "embed/embed_int.h"
#include "embed/gfx.h"
#include "gpu/gpu.h"
#include "gpu/scene.h"
#include "paint/damage.h"

#include <ember/ember_script.h>

#include <stddef.h>
#include <string.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>

#define VW 200
#define VH 150
static int g_vw = VW, g_vh = VH; /* the size of the next view */

typedef struct host {
    embi_gpu *g;
    SDL_GPUDevice *dev;
    emb_runtime *rt;
    emb_view *v;
} host;

static bool host_open(host *h, const char *html, float scale, bool retained, bool verify)
{
    memset(h, 0, sizeof *h);
    h->g = embi_gpu_create(nullptr, false);
    if (h->g == nullptr) {
        emb_test_cur_skip = "no GPU device";
        return false;
    }
    h->dev = embi_gpu_device(h->g);
    h->rt = emb_runtime_create(nullptr);
    if (h->rt == nullptr) {
        return false;
    }
    emb_view_desc d;
    memset(&d, 0, sizeof d);
    d.size = sizeof d;
    d.mode = EMB_VIEW_OFFSCREEN;
    d.width = g_vw;
    d.height = g_vh;
    d.scale = scale;
    d.device = h->dev;
    h->v = emb_view_create(h->rt, &d);
    if (h->v == nullptr || !emb_view_load_html(h->v, html, strlen(html), "http://127.0.0.1/page.html")) {
        return false;
    }
    embi_gfx_set_retained(h->v->gfx, retained, verify);
    return true;
}

static void host_close(host *h)
{
    if (h->v != nullptr) {
        emb_view_destroy(h->v);
    }
    if (h->rt != nullptr) {
        emb_runtime_destroy(h->rt);
    }
    if (h->g != nullptr) {
        embi_gpu_destroy(h->g);
    }
}

static void submit_wait(host *h, SDL_GPUCommandBuffer *cmd)
{
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(h->dev, true, &fence, 1);
        SDL_ReleaseGPUFence(h->dev, fence);
    }
}

static bool render_now(host *h)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    if (cmd == nullptr) {
        return false;
    }
    bool changed = emb_view_render(h->v, cmd);
    submit_wait(h, cmd);
    return changed;
}

/* A full draw of the view's current list straight through the renderer, with its statistics. */
static embi_gfx_stats draw_full(host *h)
{
    embi_gfx_stats gs;
    memset(&gs, 0, sizeof gs);
    emb_view *v = h->v;
    embi_gfx_target t;
    memset(&t, 0, sizeof t);
    t.tex = v->tex;
    t.w = v->dev_w;
    t.h = v->dev_h;
    t.scale = v->scale;
    t.clear_rgba = 0xFFFFFFFFu;
    embi_damage dm;
    embi_damage_init(&dm);
    embi_damage_set_full(&dm, v->dev_w, v->dev_h, 1);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    if (cmd != nullptr) {
        embi_rec rec;
        embi_rec_host(&rec, h->dev, cmd);
        EMB_CHECK(embi_gfx_draw(v->gfx, &rec, &t, &v->dl[v->cur], &dm, embi_doc_group_mode, &gs));
        submit_wait(h, cmd);
    }
    embi_damage_free(&dm);
    return gs;
}

/* A draw of the view's current list over the page rect r (x0, y0, x1, y1), with its statistics. */
static embi_gfx_stats draw_rect(host *h, const float r[4])
{
    embi_gfx_stats gs;
    memset(&gs, 0, sizeof gs);
    emb_view *v = h->v;
    embi_gfx_target t;
    memset(&t, 0, sizeof t);
    t.tex = v->tex;
    t.w = v->dev_w;
    t.h = v->dev_h;
    t.scale = v->scale;
    t.clear_rgba = 0xFFFFFFFFu;
    embi_damage dm;
    embi_damage_init(&dm);
    const float rr[1][4] = {{r[0], r[1], r[2], r[3]}};
    embi_damage_set_page_rects(&dm, rr, 1, v->scale, v->dev_w, v->dev_h);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    if (cmd != nullptr) {
        embi_rec rec;
        embi_rec_host(&rec, h->dev, cmd);
        EMB_CHECK(embi_gfx_draw(v->gfx, &rec, &t, &v->dl[v->cur], &dm, embi_doc_group_mode, &gs));
        submit_wait(h, cmd);
    }
    embi_damage_free(&dm);
    return gs;
}

static uint8_t *readback(host *h)
{
    const uint32_t w = h->v->dev_w, hh = h->v->dev_h;
    size_t bytes = (size_t)w * hh * 4u;
    SDL_GPUTransferBufferCreateInfo tbci;
    memset(&tbci, 0, sizeof tbci);
    tbci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tbci.size = (Uint32)bytes;
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(h->dev, &tbci);
    uint8_t *out = nullptr;
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    if (tb == nullptr || cmd == nullptr) {
        if (tb != nullptr) {
            SDL_ReleaseGPUTransferBuffer(h->dev, tb);
        }
        return nullptr;
    }
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region;
    memset(&region, 0, sizeof region);
    region.texture = emb_view_texture(h->v);
    region.w = w;
    region.h = hh;
    region.d = 1;
    SDL_GPUTextureTransferInfo info;
    memset(&info, 0, sizeof info);
    info.transfer_buffer = tb;
    info.pixels_per_row = w;
    info.rows_per_layer = hh;
    SDL_DownloadFromGPUTexture(cp, &region, &info);
    SDL_EndGPUCopyPass(cp);
    submit_wait(h, cmd);
    void *mapped = SDL_MapGPUTransferBuffer(h->dev, tb, false);
    if (mapped != nullptr) {
        out = SDL_malloc(bytes);
        SDL_memcpy(out, mapped, bytes);
        SDL_UnmapGPUTransferBuffer(h->dev, tb);
    }
    SDL_ReleaseGPUTransferBuffer(h->dev, tb);
    return out;
}

static void ignore_result(void *user, bool ok, const char *text, size_t len)
{
    (void)user;
    (void)ok;
    (void)text;
    (void)len;
}

static void run_js(host *h, const char *js)
{
    (void)emb_view_eval(h->v, js, strlen(js), ignore_result, nullptr);
}

/* Requires the two views to show the same pixels. */
static void same_pixels(host *a, host *b)
{
    uint8_t *pa = readback(a), *pb = readback(b);
    EMB_CHECK(pa != nullptr && pb != nullptr);
    if (pa != nullptr && pb != nullptr) {
        const size_t n = (size_t)a->v->dev_w * a->v->dev_h * 4u;
        size_t bad = 0, first = 0;
        for (size_t i = 0; i < n; i++) {
            if (pa[i] != pb[i] && bad++ == 0) {
                first = i;
            }
        }
        if (bad != 0) {
            SDL_Log("same_pixels: %u bytes differ, first at x %u, y %u", (unsigned)bad,
                    (unsigned)((first / 4) % a->v->dev_w), (unsigned)((first / 4) / a->v->dev_w));
        }
        EMB_CHECK_EQ_INT((int)bad, 0);
    }
    SDL_free(pa);
    SDL_free(pb);
}

/* Text, borders, radii, gradients, shadows, a rotated box, a clipped scroller, and opacity groups (one folded into its items'
 * alpha, one that needs a layer) holding the same content as the page outside them. */
#define PAGE_MIXED                                                                                                         \
    "<!doctype html><body style=\"margin:0;background:#fff;font:14px sans-serif\">"                                       \
    "<div id=t style=\"position:absolute;left:4px;top:4px;color:#123\">Hello retained scene</div>"                         \
    "<div id=b style=\"position:absolute;left:4px;top:26px;width:60px;height:30px;border:3px solid #c40;"                  \
    "border-radius:8px;background:linear-gradient(90deg,#0a0,#00a)\"></div>"                                               \
    "<div style=\"position:absolute;left:80px;top:26px;width:40px;height:30px;box-shadow:3px 3px 6px #000;"                \
    "background:#ff0\"></div>"                                                                                             \
    "<div id=r style=\"position:absolute;left:140px;top:20px;width:30px;height:30px;background:#909;"                      \
    "transform:rotate(20deg)\">x</div>"                                                                                    \
    "<div id=s style=\"position:absolute;left:4px;top:70px;width:90px;height:50px;overflow:hidden;color:#060\">"           \
    "<div>one</div><div>two</div><div>three</div><div>four</div><div>five</div></div>"                                    \
    "<div id=f style=\"position:absolute;left:110px;top:70px;opacity:.5\"><div style=\"position:absolute;width:8px;"       \
    "height:20px;background:#c00\"></div><div style=\"position:absolute;left:10px;width:8px;height:20px;"                  \
    "background:#0c0\"></div></div>"                                                                                       \
    "<div style=\"position:absolute;left:140px;top:70px;opacity:.5\"><div style=\"position:absolute;width:20px;"           \
    "height:20px;background:#c00\"></div><div style=\"position:absolute;left:8px;top:8px;width:20px;height:20px;"          \
    "background:#00c\"></div></div>"                                                                                      \
    "<div style=\"position:absolute;left:110px;top:100px;width:20px;height:20px;background:#c00\">a</div></body>"

EMB_TEST(retained_draws_the_pixels_of_the_direct_recording)
{
    host a, b;
    const bool oa = host_open(&a, PAGE_MIXED, 1.5f, true, false);
    const bool ob = oa && host_open(&b, PAGE_MIXED, 1.5f, false, false);
    if (!oa || !ob) {
        host_close(&a);
        if (oa) {
            host_close(&b);
        }
        return;
    }
    static const char *const steps[] = {
        nullptr,
        "document.getElementById('t').style.color='#a00'",
        "document.getElementById('t').textContent='Changed text here'",
        "document.getElementById('b').style.borderColor='#04c'",
        "document.getElementById('s').scrollTop=17",
        "document.getElementById('r').style.transform='rotate(-35deg)'",
        "document.getElementById('f').style.opacity='.8'",
        "document.body.style.background='#eef'",
    };
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        if (steps[i] != nullptr) {
            run_js(&a, steps[i]);
            run_js(&b, steps[i]);
        }
        (void)render_now(&a);
        (void)render_now(&b);
        same_pixels(&a, &b);
        /* A full draw, which goes through the scene whatever the damage was. */
        (void)draw_full(&a);
        (void)draw_full(&b);
        same_pixels(&a, &b);
    }
    host_close(&a);
    host_close(&b);
}

EMB_TEST(a_full_draw_of_an_unchanged_list_records_nothing)
{
    host h;
    if (!host_open(&h, PAGE_MIXED, 1.0f, true, false)) {
        host_close(&h);
        return;
    }
    (void)render_now(&h);
    embi_gfx_stats s1 = draw_full(&h);
    embi_gfx_stats s2 = draw_full(&h);
    EMB_CHECK(s1.items_recorded + s1.items_reused > 10);
    EMB_CHECK_EQ_INT((int)s2.items_recorded, 0);
    EMB_CHECK_EQ_INT((int)s2.chunks_recorded, 0);
    EMB_CHECK_EQ_INT((int)s2.items_reused, (int)(s1.items_recorded + s1.items_reused));
    EMB_CHECK(s2.chunks_reused > 0);
    host_close(&h);
}

EMB_TEST(a_change_records_only_the_chunks_around_it)
{
    /* 300 rows of a box and a word: about 600 items, cut into some 20 chunks. */
    static char page[64 * 1024];
    size_t n = (size_t)SDL_snprintf(page, sizeof page, "<!doctype html><body style=\"margin:0;font:4px sans-serif\">");
    for (int i = 0; i < 300; i++) {
        n += (size_t)SDL_snprintf(page + n, sizeof page - n,
                                  "<div id=d%d style=\"position:absolute;left:%dpx;top:%dpx;width:9px;height:4px;"
                                  "background:#%03x\">w%d</div>",
                                  i, (i % 20) * 10, (i / 20) * 10, (i * 37) & 0xFFF, i);
    }
    SDL_snprintf(page + n, sizeof page - n, "</body>");
    host h;
    if (!host_open(&h, page, 1.0f, true, false)) {
        host_close(&h);
        return;
    }
    (void)render_now(&h);
    embi_gfx_stats s1 = draw_full(&h);
    const uint32_t total = s1.items_recorded + s1.items_reused;
    EMB_CHECK(total >= 600);
    run_js(&h, "document.getElementById('d150').style.background='#f00'");
    (void)render_now(&h);
    embi_gfx_stats s2 = draw_full(&h);
    EMB_CHECK_EQ_INT((int)(s2.items_recorded + s2.items_reused), (int)total);
    EMB_CHECK(s2.items_recorded > 0);
    EMB_CHECK(s2.items_recorded <= 2u * EMBI_SCENE_CHUNK_MAX);
    EMB_CHECK(s2.chunks_recorded >= 1 && s2.chunks_recorded <= 2);
    EMB_CHECK(s2.items_reused + 2u * EMBI_SCENE_CHUNK_MAX >= total);
    EMB_CHECK_EQ_INT((int)s2.draw_calls, 1);
    host_close(&h);
}

EMB_TEST(verification_compares_every_scene_draw)
{
    host h;
    if (!host_open(&h, PAGE_MIXED, 1.0f, true, true)) {
        host_close(&h);
        return;
    }
    (void)render_now(&h);
    (void)draw_full(&h);
    run_js(&h, "document.getElementById('r').style.transform='rotate(45deg)'");
    (void)render_now(&h);
    (void)draw_full(&h);
    uint64_t draws = 0;
    const uint64_t failures = embi_gfx_verify_failures(h.v->gfx, &draws);
    EMB_CHECK(draws >= 2);
    EMB_CHECK_EQ_INT((int)failures, 0);
    host_close(&h);
}

/* Many distinct glyphs: more outlines than a small outline cache holds. */
#define PAGE_GLYPHS                                                                                                        \
    "<!doctype html><body style=\"margin:0;background:#fff;font:11px sans-serif;color:#000\">"                            \
    "<p>abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ</p><p>0123456789 !?&amp;%$#@*+=-_()[]{}&lt;&gt;/\\|;:,.'</p>" \
    "<p style=\"font:bold italic 15px serif\">The quick brown fox jumps over the lazy dog 0123456789</p></body>"

EMB_TEST(a_glyph_left_out_by_a_full_outline_cache_appears_when_there_is_room)
{
    host a, b;
    const bool oa = host_open(&a, PAGE_GLYPHS, 1.0f, true, false);
    const bool ob = oa && host_open(&b, PAGE_GLYPHS, 1.0f, false, false);
    if (!oa || !ob) {
        host_close(&a);
        if (oa) {
            host_close(&b);
        }
        return;
    }
    (void)render_now(&b);
    (void)draw_full(&b);
    /* An outline cache far too small for the page: glyphs are left out of the draws (as the direct path leaves them). */
    embi_gfx_test_slug_limit(a.v->gfx, 4096u);
    (void)render_now(&a);
    (void)draw_full(&a);
    embi_gfx_stats s1 = draw_full(&a);
    /* The chunks that lost a glyph were never kept: with room again, they are recorded and every glyph is drawn. */
    embi_gfx_test_slug_limit(a.v->gfx, 0);
    embi_gfx_stats s2 = draw_full(&a);
    EMB_CHECK(s1.items_recorded > 0);
    EMB_CHECK(s2.chunks_recorded > 0);
    same_pixels(&a, &b);
    embi_gfx_stats s3 = draw_full(&a);
    EMB_CHECK_EQ_INT((int)s3.items_recorded, 0); /* and kept from then on */
    same_pixels(&a, &b);
    host_close(&a);
    host_close(&b);
}

#include "test_embed_retained_font.inc"

EMB_TEST(a_bitmap_glyph_whose_upload_failed_appears_once_it_uploads)
{
    static char page[4096];
    SDL_snprintf(page, sizeof page,
                 "<!doctype html><style>@font-face{font-family:EB;src:url(data:font/ttf;base64,%s)}</style>"
                 "<body style=\"margin:0;background:#fff\"><p style=\"font:40px EB,sans-serif\">AAA x</p></body>",
                 k_cbdt_b64);
    host a, b;
    const bool oa = host_open(&a, page, 1.0f, true, false);
    const bool ob = oa && host_open(&b, page, 1.0f, false, false);
    if (!oa || !ob) {
        host_close(&a);
        if (oa) {
            host_close(&b);
        }
        return;
    }
    (void)render_now(&b);
    (void)draw_full(&b);
    embi_gfx_test_fail_bitmaps(a.v->gfx, true);
    (void)render_now(&a);
    (void)draw_full(&a);
    (void)draw_full(&a);
    embi_gfx_test_fail_bitmaps(a.v->gfx, false);
    (void)draw_full(&a);
    same_pixels(&a, &b);
    host_close(&a);
    host_close(&b);
}

EMB_TEST(a_cleared_scene_is_recorded_again)
{
    host a, b;
    const bool oa = host_open(&a, PAGE_MIXED, 1.0f, true, false);
    const bool ob = oa && host_open(&b, PAGE_MIXED, 1.0f, false, false);
    if (!oa || !ob) {
        host_close(&a);
        if (oa) {
            host_close(&b);
        }
        return;
    }
    (void)render_now(&a);
    (void)render_now(&b);
    (void)draw_full(&a);
    embi_scene_clear(embi_gfx_test_scene(a.v->gfx)); /* what a compaction does */
    embi_gfx_stats s = draw_full(&a);
    EMB_CHECK(s.chunks_recorded > 0);
    EMB_CHECK_EQ_INT((int)s.chunks_reused, 0);
    (void)draw_full(&b);
    same_pixels(&a, &b);
    host_close(&a);
    host_close(&b);
}

EMB_TEST(verification_at_a_target_whose_rows_are_not_aligned)
{
    /* 300 x 150 px: a row is 1200 bytes, and the plane is not a multiple of the 512 bytes a texture copy may need. */
    g_vw = 300;
    g_vh = 150;
    host h;
    const bool ok = host_open(&h, PAGE_MIXED, 1.0f, true, true);
    g_vw = VW;
    g_vh = VH;
    if (!ok) {
        host_close(&h);
        return;
    }
    (void)render_now(&h);
    (void)draw_full(&h);
    run_js(&h, "document.getElementById('t').style.color='#0a0'");
    (void)render_now(&h);
    (void)draw_full(&h);
    uint64_t draws = 0;
    const uint64_t failures = embi_gfx_verify_failures(h.v->gfx, &draws);
    EMB_CHECK(draws >= 2);
    EMB_CHECK_EQ_INT((int)failures, 0);
    host_close(&h);
}

EMB_TEST(a_frame_the_scene_has_no_room_for_is_drawn_without_it)
{
    host a, b;
    const bool oa = host_open(&a, PAGE_MIXED, 1.0f, true, false);
    const bool ob = oa && host_open(&b, PAGE_MIXED, 1.0f, false, false);
    if (!oa || !ob) {
        host_close(&a);
        if (oa) {
            host_close(&b);
        }
        return;
    }
    /* Room for a few prims only: most chunks cannot be added, and the damage clear of a partial draw may not be either. */
    embi_scene_set_limit(embi_gfx_test_scene(a.v->gfx), 8u * (uint32_t)sizeof(embi_prim));
    static const char *const steps[] = {
        nullptr,
        "document.getElementById('t').style.color='#a00'",
        "document.getElementById('b').style.borderColor='#04c'",
    };
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        if (steps[i] != nullptr) {
            run_js(&a, steps[i]);
            run_js(&b, steps[i]);
        }
        (void)render_now(&a);
        (void)render_now(&b);
        same_pixels(&a, &b);
        (void)draw_full(&a);
        (void)draw_full(&b);
        same_pixels(&a, &b);
        const float half[4] = {0.0f, 0.0f, (float)VW, (float)VH / 2.0f};
        (void)draw_rect(&a, half);
        (void)draw_rect(&b, half);
        same_pixels(&a, &b);
    }
    host_close(&a);
    host_close(&b);
}

EMB_TEST(chunks_outside_the_damage_are_kept_through_partial_draws)
{
    static char page[64 * 1024];
    size_t n = (size_t)SDL_snprintf(page, sizeof page, "<!doctype html><body style=\"margin:0;font:4px sans-serif\">");
    for (int i = 0; i < 300; i++) {
        n += (size_t)SDL_snprintf(page + n, sizeof page - n,
                                  "<div style=\"position:absolute;left:%dpx;top:%dpx;width:9px;height:4px;"
                                  "background:#%03x\">w%d</div>",
                                  (i % 20) * 10, (i / 20) * 10, (i * 37) & 0xFFF, i);
    }
    SDL_snprintf(page + n, sizeof page - n, "</body>");
    host h;
    if (!host_open(&h, page, 1.0f, true, false)) {
        host_close(&h);
        return;
    }
    (void)render_now(&h);
    (void)draw_full(&h);
    /* Scene draws over the top half (the bottom half's chunks are culled), and small draws (recorded directly), for
     * longer than an unused chunk is kept. */
    const float top[4] = {0.0f, 0.0f, (float)VW, (float)VH / 2.0f};
    const float dot[4] = {0.0f, 0.0f, 4.0f, 4.0f};
    uint32_t culled = 0;
    for (uint32_t i = 0; i < 2u * EMBI_SCENE_KEEP_FRAMES + 2u; i++) {
        culled += draw_rect(&h, top).items_culled;
        (void)draw_rect(&h, dot);
    }
    EMB_CHECK(culled > 0);
    embi_gfx_stats s = draw_full(&h);
    EMB_CHECK_EQ_INT((int)s.chunks_recorded, 0);
    EMB_CHECK_EQ_INT((int)s.items_recorded, 0);
    host_close(&h);
}

int main(void)
{
    (void)SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "SDL_VIDEO_DRIVER", "offscreen", false);
    const bool video = SDL_Init(SDL_INIT_VIDEO);
    const int rc = emb_test_run_all();
    if (video) {
        SDL_Quit();
    }
    return rc;
}
