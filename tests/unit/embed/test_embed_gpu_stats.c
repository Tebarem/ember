/*
 * GR0: the GPU work counters of a frame in emb_view_stats (render_passes, copy_passes, gpu_draws, upload_bytes, effects,
 * record_ms, frame_cpu_ms). A first frame of a tiny static page records something; a frame with nothing to change records
 * nothing and says so; a page with a blur reports effects. Without a GPU device the tests skip.
 */
#include "emb_test.h"

#include "embed/embed_int.h"
#include "gpu/gpu.h"

#include <stddef.h>
#include <string.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>

typedef struct host {
    embi_gpu *g;
    SDL_GPUDevice *dev;
    emb_runtime *rt;
    emb_view *v;
} host;

static bool host_open(host *h, const char *html)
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
    d.width = 200;
    d.height = 120;
    d.scale = 1.0f;
    d.device = h->dev;
    h->v = emb_view_create(h->rt, &d);
    return h->v != nullptr && emb_view_load_html(h->v, html, strlen(html), "http://127.0.0.1/page.html");
}

static void host_close(host *h)
{
    emb_view_destroy(h->v);
    emb_runtime_destroy(h->rt);
    embi_gpu_destroy(h->g);
}

/* One frame, submitted and waited for; returns emb_view_render's answer. */
static bool render_now(host *h)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    if (cmd == nullptr) {
        return false;
    }
    bool changed = emb_view_render(h->v, cmd);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(h->dev, true, &fence, 1);
        SDL_ReleaseGPUFence(h->dev, fence);
    }
    return changed;
}

static emb_view_stats stats_of(host *h)
{
    emb_view_stats st;
    memset(&st, 0xAB, sizeof st); /* a field the library skips would keep this */
    st.size = sizeof st;
    emb_view_stats_get(h->v, &st);
    return st;
}

EMB_TEST(first_frame_of_a_static_page_counts_its_gpu_work)
{
    host h;
    if (!host_open(&h, "<!doctype html><body style=\"margin:0\"><div style=\"width:80px;height:40px;background:#c33\"></div>"
                       "<p style=\"margin:4px\">hello</p></body>")) {
        if (h.g != nullptr) {
            host_close(&h);
        }
        return;
    }
    EMB_CHECK(render_now(&h));
    emb_view_stats st = stats_of(&h);
    EMB_CHECK(st.render_passes >= 1);
    EMB_CHECK(st.gpu_draws >= 1);
    EMB_CHECK(st.gpu_draws >= st.draw_calls);
    EMB_CHECK(st.upload_bytes > 0);
    EMB_CHECK(st.frame_cpu_ms > 0.0);
    EMB_CHECK(st.record_ms > 0.0);
    EMB_CHECK(st.record_ms == st.gpu_ms);
    EMB_CHECK(st.frame_cpu_ms >= st.record_ms);
    EMB_CHECK(!st.effects);
    EMB_CHECK(st.compute_passes == 0);

    /* Nothing changed: no damage, nothing recorded, and the counters say so instead of repeating the last frame's. */
    EMB_CHECK(!render_now(&h));
    st = stats_of(&h);
    EMB_CHECK_EQ_INT((int)st.render_passes, 0);
    EMB_CHECK_EQ_INT((int)st.gpu_draws, 0);
    EMB_CHECK_EQ_INT((int)st.blits, 0);
    EMB_CHECK(!st.effects);
    EMB_CHECK(st.record_ms == 0.0);
    EMB_CHECK(st.frame_cpu_ms > 0.0); /* the update still ran */
    host_close(&h);
}

EMB_TEST(a_blur_filter_sets_effects_and_adds_passes)
{
    host h;
    if (!host_open(&h, "<!doctype html><body style=\"margin:0\"><div style=\"width:80px;height:40px;background:#36c;"
                       "filter:blur(2px)\"></div></body>")) {
        if (h.g != nullptr) {
            host_close(&h);
        }
        return;
    }
    EMB_CHECK(render_now(&h));
    const emb_view_stats st = stats_of(&h);
    EMB_CHECK(st.effects);
    EMB_CHECK(st.layers >= 1);
    EMB_CHECK(st.render_passes >= 2); /* the layer, the blur's passes, the composite */
    EMB_CHECK(st.gpu_draws >= 2);
    host_close(&h);
}

/* A caller built against the stats before GR0 passes a smaller size: the new fields are not written. */
EMB_TEST(an_older_caller_size_does_not_receive_the_new_fields)
{
    host h;
    if (!host_open(&h, "<!doctype html><body><p>hi</p></body>")) {
        if (h.g != nullptr) {
            host_close(&h);
        }
        return;
    }
    EMB_CHECK(render_now(&h));
    emb_view_stats st;
    memset(&st, 0x5A, sizeof st);
    st.size = (uint32_t)offsetof(emb_view_stats, record_ms);
    emb_view_stats_get(h.v, &st);
    EMB_CHECK_EQ_INT((int)st.size, (int)offsetof(emb_view_stats, record_ms));
    EMB_CHECK_EQ_INT((int)st.render_passes, 0x5A5A5A5A);
    EMB_CHECK(st.items > 0);
    host_close(&h);
}

EMB_TEST(gpu_counters_reset_and_read)
{
    embi_gpu_counters_reset();
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    EMB_CHECK_EQ_INT((int)(c.render_passes + c.copy_passes + c.compute_passes + c.draws + c.blits), 0);
    EMB_CHECK(c.upload_bytes == 0);
    embi_gpu_count_upload(123);
    embi_gpu_counters_get(&c);
    EMB_CHECK(c.upload_bytes == 123);
    embi_gpu_counters_reset();
    embi_gpu_counters_get(&c);
    EMB_CHECK(c.upload_bytes == 0);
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
