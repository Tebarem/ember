/*
 * Text kept across frames (gpu/render.h, embi_frame_text_key; embed/gfx.c draw_item): the glyphs of a text run that a frame
 * draws as the frame before drew them are taken from the renderer instead of being laid out again. Each test renders the same
 * steps through two views, one keeping text and one drawing every run (embi_gfx_set_text_keep), and requires equal pixels
 * after each step; the counters prove the kept glyphs were used. The steps change what a kept run must not survive: its clip,
 * its transform, a scroll offset, the stacking order, an image under it, a font that arrives late, the hinting mode, a box
 * that moves without changing size, and a view drawn into a host texture at an offset. Text shaped outside the layout's run
 * cache (controls, list markers, SVG text) given a synthetic bold or oblique must be drawn again, and kept text trimmed past
 * its bound must draw what it drew before. Without a GPU device the tests skip.
 */
#include "emb_test.h"

#include "embed/embed_int.h"
#include "embed/gfx.h"
#include "gpu/gpu.h"
#include "gpu/render.h"

#include <ember/ember_script.h>

#include <stddef.h>
#include <string.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>

#define VW 240
#define VH 180

typedef struct host {
    emb_runtime *rt;
    emb_view *v;
} host;

typedef struct pair {
    embi_gpu *g;
    SDL_GPUDevice *dev;
    host a, b; /* a keeps text, b draws every run */
} pair;

static bool host_open(pair *p, host *h, const char *html, bool keep)
{
    h->rt = emb_runtime_create(nullptr);
    if (h->rt == nullptr) {
        return false;
    }
    emb_view_desc d;
    memset(&d, 0, sizeof d);
    d.size = sizeof d;
    d.mode = EMB_VIEW_OFFSCREEN;
    d.width = VW;
    d.height = VH;
    d.scale = 1.0f;
    d.device = p->dev;
    d.text_aa = EMB_TEXT_AA_GRAY;
    h->v = emb_view_create(h->rt, &d);
    if (h->v == nullptr || !emb_view_load_html(h->v, html, strlen(html), "http://127.0.0.1/page.html")) {
        return false;
    }
    embi_gfx_set_text_keep(h->v->gfx, keep);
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
}

static bool pair_open(pair *p, const char *html)
{
    memset(p, 0, sizeof *p);
    p->g = embi_gpu_create(nullptr, false);
    if (p->g == nullptr) {
        emb_test_cur_skip = "no GPU device";
        return false;
    }
    p->dev = embi_gpu_device(p->g);
    return host_open(p, &p->a, html, true) && host_open(p, &p->b, html, false);
}

static void pair_close(pair *p)
{
    host_close(&p->a);
    host_close(&p->b);
    if (p->g != nullptr) {
        embi_gpu_destroy(p->g);
    }
}

static void submit_wait(SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd)
{
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(dev, true, &fence, 1);
        SDL_ReleaseGPUFence(dev, fence);
    }
}

static void render_now(SDL_GPUDevice *dev, emb_view *v)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (cmd != nullptr) {
        (void)emb_view_render(v, cmd);
        submit_wait(dev, cmd);
    }
}

static void render_to_now(SDL_GPUDevice *dev, emb_view *v, SDL_GPUTexture *tex, uint32_t tw, uint32_t th, int32_t x, int32_t y)
{
    emb_render_target t;
    memset(&t, 0, sizeof t);
    t.size = sizeof t;
    t.texture = tex;
    t.texture_w = tw;
    t.texture_h = th;
    t.x = x;
    t.y = y;
    t.flags = EMB_RENDER_PRESERVED;
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (cmd != nullptr) {
        (void)emb_view_render_to(v, cmd, &t);
        submit_wait(dev, cmd);
    }
}

static uint8_t *readback(SDL_GPUDevice *dev, SDL_GPUTexture *tex, uint32_t w, uint32_t h)
{
    const size_t bytes = (size_t)w * h * 4u;
    SDL_GPUTransferBufferCreateInfo tbci;
    memset(&tbci, 0, sizeof tbci);
    tbci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tbci.size = (Uint32)bytes;
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbci);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    uint8_t *out = nullptr;
    if (tb == nullptr || cmd == nullptr) {
        if (tb != nullptr) {
            SDL_ReleaseGPUTransferBuffer(dev, tb);
        }
        return nullptr;
    }
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region;
    memset(&region, 0, sizeof region);
    region.texture = tex;
    region.w = w;
    region.h = h;
    region.d = 1;
    SDL_GPUTextureTransferInfo info;
    memset(&info, 0, sizeof info);
    info.transfer_buffer = tb;
    info.pixels_per_row = w;
    info.rows_per_layer = h;
    SDL_DownloadFromGPUTexture(cp, &region, &info);
    SDL_EndGPUCopyPass(cp);
    submit_wait(dev, cmd);
    void *mapped = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (mapped != nullptr) {
        out = SDL_malloc(bytes);
        SDL_memcpy(out, mapped, bytes);
        SDL_UnmapGPUTransferBuffer(dev, tb);
    }
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    return out;
}

/* The number of bytes in which the two textures (w x h) differ; SIZE_MAX when one could not be read. */
static size_t differ(SDL_GPUDevice *dev, SDL_GPUTexture *ta, SDL_GPUTexture *tb, uint32_t w, uint32_t h)
{
    uint8_t *pa = readback(dev, ta, w, h), *pb = readback(dev, tb, w, h);
    size_t bad = SIZE_MAX;
    if (pa != nullptr && pb != nullptr) {
        bad = 0;
        for (size_t i = 0; i < (size_t)w * h * 4u; i++) {
            bad += pa[i] != pb[i] ? 1u : 0u;
        }
    }
    SDL_free(pa);
    SDL_free(pb);
    return bad;
}

static void ignore_result(void *user, bool ok, const char *text, size_t len)
{
    (void)user;
    (void)ok;
    (void)text;
    (void)len;
}

static void run_js(pair *p, const char *js)
{
    (void)emb_view_eval(p->a.v, js, strlen(js), ignore_result, nullptr);
    (void)emb_view_eval(p->b.v, js, strlen(js), ignore_result, nullptr);
}

/* Renders both views and requires the same pixels. */
static void step(pair *p, const char *what)
{
    render_now(p->dev, p->a.v);
    render_now(p->dev, p->b.v);
    const size_t bad = differ(p->dev, emb_view_texture(p->a.v), emb_view_texture(p->b.v), p->a.v->dev_w, p->a.v->dev_h);
    if (bad != 0) {
        SDL_Log("step '%s': %llu bytes differ", what, (unsigned long long)bad);
    }
    EMB_CHECK(bad == 0);
}

static uint64_t hits(const pair *p)
{
    embi_gfx_text_keep_info in;
    embi_gfx_text_keep(p->a.v->gfx, &in);
    return in.hits;
}

#define SVG_A "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='40' height='20'><rect width='40' height='20' fill='%23c33'/></svg>"
#define SVG_B "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='40' height='20'><rect width='40' height='20' fill='%2333c'/></svg>"

/* Lines of text under a box that moves over them, text in a clip, under a transform, in a scroller, over an image, and a
 * paragraph in a family that the page does not have until the test adds it. */
static const char k_page[] =
    "<!doctype html><style>body{margin:0;background:#fff;font:13px sans-serif;color:#222}"
    "#box{position:absolute;left:150px;top:4px;width:30px;height:40px;background:rgba(0,120,0,.35);z-index:1}"
    "#clip{position:absolute;left:4px;top:50px;width:110px;height:16px;overflow:hidden}"
    "#tr{position:absolute;left:120px;top:50px;transform:translate(1px,0)}"
    "#sc{position:absolute;left:4px;top:72px;width:110px;height:30px;overflow:hidden}"
    "#im{position:absolute;left:120px;top:72px} #imt{position:absolute;left:122px;top:74px}"
    "#late{position:absolute;left:4px;top:108px;font-family:'Source Sans 3',sans-serif;font-size:15px}"
    "#mv{position:absolute;left:120px;top:108px}</style>"
    "<p id=p1 style='margin:2px 4px'>Kept glyphs one 0123</p><p id=p2 style='margin:2px 4px'>Kept glyphs two abc</p>"
    "<p style='margin:2px 4px'>Kept glyphs three xyz</p>"
    "<div id=box></div><div id=clip>clipped text that runs on and on</div><div id=tr>moved by a matrix</div>"
    "<div id=sc>scroll 1<br>scroll 2<br>scroll 3<br>scroll 4<br>scroll 5</div>"
    "<img id=im src=\"" SVG_A "\"><div id=imt>on image</div>"
    "<div id=late>Late face Hamburg</div><div id=mv>moving words</div>";

EMB_TEST(kept_text_draws_the_pixels_of_text_drawn_again)
{
    pair p;
    if (!pair_open(&p, k_page)) {
        pair_close(&p);
        return;
    }
    step(&p, "first");
    for (int i = 0; i < 8; i++) {
        char js[96];
        SDL_snprintf(js, sizeof js, "document.getElementById('box').style.left='%dpx'", 150 - 14 * (i + 1));
        run_js(&p, js);
        step(&p, "box over text");
    }
    const uint64_t h0 = hits(&p);
    SDL_Log("hits after the box moved over the text: %llu", (unsigned long long)h0);
    EMB_CHECK(h0 > 8u);
    run_js(&p, "document.getElementById('clip').style.height='9px'");
    step(&p, "clip");
    run_js(&p, "document.getElementById('clip').style.width='60px'");
    step(&p, "clip width");
    /* a clip made before the others: every clip after it has another index in the frame, and the whole view is drawn */
    run_js(&p, "var d=document.createElement('div');d.style.cssText='position:absolute;left:200px;top:150px;width:20px;"
               "height:9px;overflow:hidden';d.textContent='new clip';document.body.insertBefore(d,document.body.firstChild);"
               "document.body.style.background='#fffef8'");
    step(&p, "a clip before the others");
    run_js(&p, "document.body.style.background='#fff'");
    step(&p, "the whole view again");
    run_js(&p, "document.getElementById('tr').style.transform='translate(2px,0.5px)'");
    step(&p, "translate");
    run_js(&p, "document.getElementById('tr').style.transform='scale(1.5)'");
    step(&p, "scale");
    run_js(&p, "document.getElementById('tr').style.transform='rotate(7deg)'");
    step(&p, "rotate");
    run_js(&p, "document.getElementById('sc').scrollTop=7");
    step(&p, "scroll 7");
    run_js(&p, "document.getElementById('sc').scrollTop=13");
    step(&p, "scroll 13");
    run_js(&p, "document.getElementById('box').style.zIndex='-1'");
    step(&p, "box under text");
    run_js(&p, "document.getElementById('box').style.zIndex='1'");
    step(&p, "box over text again");
    run_js(&p, "document.getElementById('im').src=\"" SVG_B "\"");
    step(&p, "image content");
    run_js(&p, "document.getElementById('p1').style.color='#a00'");
    step(&p, "color");
    for (int i = 0; i < 4; i++) {
        char js[96];
        SDL_snprintf(js, sizeof js, "document.getElementById('mv').style.left='%dpx'", 120 + 2 * (i + 1));
        run_js(&p, js);
        step(&p, "moved box");
    }
    emb_view_set_text_hinting(p.a.v, EMB_TEXT_HINTING_SHARP);
    emb_view_set_text_hinting(p.b.v, EMB_TEXT_HINTING_SHARP);
    step(&p, "hinting sharp");
    emb_view_set_text_hinting(p.a.v, EMB_TEXT_HINTING_NONE);
    emb_view_set_text_hinting(p.b.v, EMB_TEXT_HINTING_NONE);
    step(&p, "hinting none");
    run_js(&p, "document.getElementById('box').style.left='60px'");
    step(&p, "box after hinting");
    /* a family the page asked for arrives after the first frames */
    size_t n = 0;
    void *font = SDL_LoadFile(EMBER_SOURCE_DIR "/tests/fonts/SourceSans3-Regular.otf", &n);
    EMB_REQUIRE(font != nullptr);
    EMB_CHECK(emb_runtime_add_font(p.a.rt, font, n));
    EMB_CHECK(emb_runtime_add_font(p.b.rt, font, n));
    SDL_free(font);
    run_js(&p, "document.getElementById('late').style.color='#123'");
    step(&p, "late font");
    run_js(&p, "document.getElementById('box').style.left='10px'");
    step(&p, "box after the late font");
    embi_gfx_text_keep_info in;
    embi_gfx_text_keep(p.a.v->gfx, &in);
    SDL_Log("text keep: hits %llu misses %llu stores %llu trims %llu prims reused %llu; %u entries, %u prims, %llu bytes",
            (unsigned long long)in.hits, (unsigned long long)in.misses, (unsigned long long)in.stores,
            (unsigned long long)in.trims, (unsigned long long)in.prims_reused, in.entries, in.prims,
            (unsigned long long)in.bytes);
    EMB_CHECK(in.hits > h0);
    EMB_CHECK(in.stores > 0u);
    embi_gfx_text_keep_info off;
    embi_gfx_text_keep(p.b.v->gfx, &off);
    EMB_CHECK_EQ_INT((int)off.hits, 0); /* the other view never kept */
    EMB_CHECK_EQ_INT((int)off.entries, 0);
    pair_close(&p);
}

/* A view drawn into a rectangle of a host texture at an offset: the glyphs kept from one draw are placed by the view's
 * transform in the next, at the same offset. */
EMB_TEST(kept_text_in_a_host_texture_at_an_offset)
{
    pair p;
    if (!pair_open(&p, k_page)) {
        pair_close(&p);
        return;
    }
    enum { TW = 320, TH = 240, OX = 37, OY = 21 };
    SDL_GPUTextureCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = TW;
    ci.height = TH;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    SDL_GPUTexture *ta = SDL_CreateGPUTexture(p.dev, &ci), *tb = SDL_CreateGPUTexture(p.dev, &ci);
    EMB_REQUIRE(ta != nullptr && tb != nullptr);
    const uint64_t h0 = hits(&p);
    for (int i = 0; i < 10; i++) {
        char js[96];
        SDL_snprintf(js, sizeof js, "document.getElementById('box').style.left='%dpx'", 150 - 13 * i);
        run_js(&p, js);
        render_to_now(p.dev, p.a.v, ta, TW, TH, OX, OY);
        render_to_now(p.dev, p.b.v, tb, TW, TH, OX, OY);
        const size_t bad = differ(p.dev, ta, tb, TW, TH);
        if (bad != 0) {
            SDL_Log("host texture draw %d: %llu bytes differ", i, (unsigned long long)bad);
        }
        EMB_CHECK(bad == 0);
    }
    SDL_Log("hits in the host texture: %llu", (unsigned long long)(hits(&p) - h0));
    EMB_CHECK(hits(&p) > h0);
    SDL_ReleaseGPUTexture(p.dev, ta);
    SDL_ReleaseGPUTexture(p.dev, tb);
    pair_close(&p);
}

/* Text shaped outside the layout's run cache (a form control's value and label, a list marker, SVG text) in a family that
 * has a regular face only: font-weight 700 draws it with a synthetic bold and font-style italic with a synthetic oblique, from
 * the same glyphs, advances and face. The kept view must draw what the other draws after each change. A third view loads the
 * final state from the start, so a change that neither view drew would show too. */
static const char k_synth_css[] =
    "body{margin:0;background:#fff;font:15px 'Source Sans 3';color:#111}"
    "button,input{font:15px 'Source Sans 3';margin:2px;padding:1px 3px;border:1px solid #888;background:#fff;color:#111}"
    "ol{margin:2px 0 0 30px;padding:0} svg{display:block}";
static const char k_synth_body[] =
    "<button id=bt>Bold label</button><input id=in value='field words'><ol id=ol><li>marker item</li><li>two</li></ol>"
    "<svg width=200 height=24><text id=st x=4 y=18 font-family='Source Sans 3' font-size=15>svg words here</text></svg>"
    "<p id=pp style='margin:2px 4px'>plain paragraph words</p>";

static bool host_open_font(pair *p, host *h, const char *css, bool keep)
{
    h->rt = emb_runtime_create(nullptr);
    if (h->rt == nullptr) {
        return false;
    }
    size_t n = 0;
    void *font = SDL_LoadFile(EMBER_SOURCE_DIR "/tests/fonts/SourceSans3-Regular.otf", &n);
    const bool added = font != nullptr && emb_runtime_add_font(h->rt, font, n);
    SDL_free(font);
    if (!added) {
        return false;
    }
    char html[2048];
    SDL_snprintf(html, sizeof html, "<!doctype html><style>%s%s</style>%s", k_synth_css, css, k_synth_body);
    emb_view_desc d;
    memset(&d, 0, sizeof d);
    d.size = sizeof d;
    d.mode = EMB_VIEW_OFFSCREEN;
    d.width = VW;
    d.height = VH;
    d.scale = 1.0f;
    d.device = p->dev;
    d.text_aa = EMB_TEXT_AA_GRAY;
    h->v = emb_view_create(h->rt, &d);
    if (h->v == nullptr || !emb_view_load_html(h->v, html, strlen(html), "http://127.0.0.1/page.html")) {
        return false;
    }
    embi_gfx_set_text_keep(h->v->gfx, keep);
    return true;
}

/* Applies js to both views, renders them, and requires equal pixels; then requires a view loaded with css from the start to
 * draw the same. */
static void synth_step(pair *p, const char *js, const char *css, const char *what)
{
    run_js(p, js);
    step(p, what);
    host fresh;
    memset(&fresh, 0, sizeof fresh);
    EMB_REQUIRE(host_open_font(p, &fresh, css, false));
    render_now(p->dev, fresh.v);
    render_now(p->dev, fresh.v);
    const size_t bad = differ(p->dev, emb_view_texture(p->a.v), emb_view_texture(fresh.v), p->a.v->dev_w, p->a.v->dev_h);
    if (bad != 0) {
        SDL_Log("step '%s': %llu bytes differ from a view loaded in that state", what, (unsigned long long)bad);
    }
    EMB_CHECK(bad == 0);
    host_close(&fresh);
}

EMB_TEST(synthetic_bold_and_oblique_of_text_shaped_outside_the_cache_are_drawn)
{
    pair p;
    memset(&p, 0, sizeof p);
    p.g = embi_gpu_create(nullptr, false);
    if (p.g == nullptr) {
        emb_test_cur_skip = "no GPU device";
        return;
    }
    p.dev = embi_gpu_device(p.g);
    EMB_REQUIRE(host_open_font(&p, &p.a, "", true) && host_open_font(&p, &p.b, "", false));
    step(&p, "first");
    step(&p, "again");
    static const char bold_js[] =
        "for (const id of ['bt','in','ol','st','pp']) document.getElementById(id).style.fontWeight='700'";
    static const char bold_css[] = "#bt,#in,#ol,#st,#pp{font-weight:700}";
    synth_step(&p, bold_js, bold_css, "bold");
    static const char italic_js[] =
        "for (const id of ['bt','in','ol','st','pp']) document.getElementById(id).style.fontStyle='italic'";
    static const char italic_css[] = "#bt,#in,#ol,#st,#pp{font-weight:700;font-style:italic}";
    synth_step(&p, italic_js, italic_css, "bold italic");
    static const char normal_js[] =
        "for (const id of ['bt','in','ol','st','pp']) document.getElementById(id).style.fontWeight='400'";
    static const char normal_css[] = "#bt,#in,#ol,#st,#pp{font-style:italic}";
    synth_step(&p, normal_js, normal_css, "italic");
    static const char plain_js[] =
        "for (const id of ['bt','in','ol','st','pp']) document.getElementById(id).style.fontStyle='normal'";
    synth_step(&p, plain_js, "", "plain again");
    pair_close(&p);
}

/* Text whose color changes in every frame is stored again each time, until the kept prims pass EMBI_TKEEP_MAX_PRIMS and the
 * next frame trims them to what the frame before drew; the whole view is then drawn from what stayed. A run of spaces draws
 * no prims and is not kept, so changing its color every frame adds no entry. */
EMB_TEST(kept_text_trimmed_past_its_bound_draws_the_same_pixels)
{
    static const char page[] =
        "<!doctype html><style>body{margin:0;background:#fff;font:7px monospace;line-height:7px;color:#222}"
        "#sp{position:absolute;left:0;top:0;white-space:pre}</style><div id=t></div><span id=sp>     </span>"
        "<script>var s='';for(var i=0;i<26;i++){s+='<div>'+('abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ'"
        ".slice(i)+'0123456789')+'</div>';}document.getElementById('t').innerHTML=s;</script>";
    pair p;
    if (!pair_open(&p, page)) {
        pair_close(&p);
        return;
    }
    step(&p, "first");
    embi_gfx_text_keep_info in;
    embi_gfx_text_keep(p.a.v->gfx, &in);
    const uint32_t entries0 = in.entries;
    for (int i = 0; i < 6; i++) {
        char js[96];
        SDL_snprintf(js, sizeof js, "document.getElementById('sp').style.color='#%02x0000'", 16 * (i + 1));
        run_js(&p, js);
        step(&p, "spaces");
    }
    embi_gfx_text_keep(p.a.v->gfx, &in);
    SDL_Log("entries before the spaces changed %u, after %u", entries0, in.entries);
    EMB_CHECK_EQ_INT((int)in.entries, (int)entries0);
    uint64_t trims = in.trims;
    for (int i = 0; i < 40 && trims == in.trims; i++) {
        char js[96];
        SDL_snprintf(js, sizeof js, "document.body.style.color='#%02x%02x22'", (i * 37) & 0xFF, (i * 11) & 0x7F);
        run_js(&p, js);
        step(&p, "every run in another color");
        embi_gfx_text_keep(p.a.v->gfx, &in);
    }
    SDL_Log("trimmed after %llu stores: %u entries, %u prims kept", (unsigned long long)in.stores, in.entries, in.prims);
    EMB_CHECK(in.trims > trims);
    EMB_CHECK(in.prims <= EMBI_TKEEP_MAX_PRIMS / 2u);
    const uint64_t h0 = in.hits;
    run_js(&p, "document.body.style.background='#fffef4'");
    step(&p, "the whole view from what the trim kept");
    run_js(&p, "document.body.style.background='#fff'");
    step(&p, "and again");
    embi_gfx_text_keep(p.a.v->gfx, &in);
    SDL_Log("hits after the trim: %llu", (unsigned long long)(in.hits - h0));
    EMB_CHECK(in.hits > h0);
    pair_close(&p);
}

/* A view that draws more glyphs than half the first bound keeps them all: the bound follows what the frames draw, so the trim
 * that the second frame makes keeps every run (a fixed bound kept none and stored every run again whenever it was drawn), and
 * the runs drawn again later are taken from the renderer without a store or another trim. */
EMB_TEST(a_view_with_more_text_than_the_first_bound_keeps_it_all)
{
    static const char page[] =
        "<!doctype html><style>body{margin:0;background:#fff;font:2px monospace;line-height:2px;color:#222;overflow:hidden}"
        "</style><div id=t></div>"
        "<script>var s='',l='';for(var i=0;i<200;i++){l+=String.fromCharCode(97+i%26);}"
        "for(var i=0;i<90;i++){s+='<div>'+l+'</div>';}document.getElementById('t').innerHTML=s;</script>";
    pair p;
    if (!pair_open(&p, page)) {
        pair_close(&p);
        return;
    }
    step(&p, "first");
    run_js(&p, "document.body.style.background='#fffef4'");
    step(&p, "the whole view again, which trims the store once");
    embi_gfx_text_keep_info in;
    embi_gfx_text_keep(p.a.v->gfx, &in);
    SDL_Log("after the trim: %u entries, %u prims kept, %llu trims", in.entries, in.prims, (unsigned long long)in.trims);
    EMB_CHECK(in.trims >= 1u); /* (the view drew more than the first bound, so the second frame trimmed) */
    EMB_CHECK(in.prims > EMBI_TKEEP_MAX_PRIMS / 2u);
    const uint64_t h0 = in.hits, s0 = in.stores, t0 = in.trims, r0 = in.prims_reused;
    run_js(&p, "document.body.style.background='#fff'");
    step(&p, "the whole view from what was kept");
    run_js(&p, "document.body.style.background='#f4fff4'");
    step(&p, "and again");
    embi_gfx_text_keep(p.a.v->gfx, &in);
    SDL_Log("two redraws: %llu hits, %llu stores, %llu trims, %llu prims reused", (unsigned long long)(in.hits - h0),
            (unsigned long long)(in.stores - s0), (unsigned long long)(in.trims - t0),
            (unsigned long long)(in.prims_reused - r0));
    EMB_CHECK(in.hits > h0);
    EMB_CHECK(in.prims_reused > r0);
    EMB_CHECK_EQ_INT((int)(in.stores - s0), 0);
    EMB_CHECK_EQ_INT((int)(in.trims - t0), 0);
    EMB_CHECK_EQ_INT((int)in.entries, 90);
    pair_close(&p);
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
