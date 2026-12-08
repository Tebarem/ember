/*
 * shot: renders an HTML file to a BMP picture, with no window.
 *
 *   shot [options] <page.html> <out.bmp>
 *
 *   --size WxH                  view size in CSS px (default 1000x800)
 *   --scale S                   device px per CSS px (default 1)
 *   --aa gray|lcd|lcd-bgr       text antialiasing (default gray)
 *   --hinting natural|sharp|none  text hinting (default natural)
 *   --dark                      color scheme dark (default light)
 *   --no-system-fonts           use only the registered and bundled fonts, so the picture does not depend on the machine
 *
 * The page is drawn into an offscreen view on a GPU device of this process. Frames are rendered until the picture is
 * final: first until the system font index is ready (unless --no-system-fonts, since the page lays out again then), then
 * until a frame changes nothing for three frames in a row. The frames are capped in all; past the cap the picture is
 * written as it is, with a warning. The view's texture is read back and saved as a 32-bit BMP.
 *
 * Exit codes: 0 written; 1 the page could not be loaded or the picture not written; 2 usage; 77 no GPU device.
 */
#define SDL_MAIN_HANDLED
#include <ember/ember.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_surface.h>
#include <SDL3/SDL_timer.h>

enum {
    EXIT_OK = 0,
    EXIT_FAIL = 1,
    EXIT_USAGE = 2,
    EXIT_NO_GPU = 77,
};

#define FRAME_CAP 600u   /* frames rendered in all, before the picture is taken as it is */
#define QUIET_FRAMES 3u  /* frames in a row that change nothing, after which the picture is final */
#define MAX_DIM 16384u   /* the largest size accepted, in CSS px per side */
#define MAX_DEVICE 16384u /* the largest device side of the view's texture (the library's limit) */

typedef struct options {
    uint32_t w, h;
    float scale;
    emb_text_aa aa;
    emb_text_hinting hinting;
    emb_color_scheme scheme;
    bool no_system_fonts;
    const char *page;
    const char *out;
} options;

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [--size WxH] [--scale S] [--aa gray|lcd|lcd-bgr] [--hinting natural|sharp|none] [--dark]\n"
            "          [--no-system-fonts] <page.html> <out.bmp>\n",
            prog);
}

/* A decimal number from 1 to MAX_DIM, the whole string. */
static bool parse_dim(const char *s, uint32_t *out)
{
    char *end = nullptr;
    const unsigned long v = SDL_strtoul(s, &end, 10);
    if (end == s || *end != '\0' || v == 0 || v > MAX_DIM) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

/* WxH: two numbers around an x. */
static bool parse_size(const char *s, uint32_t *w, uint32_t *h)
{
    const char *x = SDL_strchr(s, 'x');
    if (x == nullptr || x == s) {
        return false;
    }
    char left[32];
    const size_t n = (size_t)(x - s);
    if (n >= sizeof left) {
        return false;
    }
    SDL_memcpy(left, s, n);
    left[n] = '\0';
    return parse_dim(left, w) && parse_dim(x + 1, h);
}

/* A device scale: a number above 0 and at most 8. */
static bool parse_scale(const char *s, float *out)
{
    char *end = nullptr;
    const double v = SDL_strtod(s, &end);
    if (end == s || *end != '\0' || !(v > 0.0) || v > 8.0) {
        return false;
    }
    *out = (float)v;
    return true;
}

/* One side of the view's texture in device px: the library's arithmetic (src/embed/view.c, device_px). Above MAX_DEVICE the
 * result is MAX_DEVICE + 1, which the caller refuses. */
static uint32_t device_px(uint32_t css, float scale)
{
    const float px = SDL_ceilf((float)css * scale);
    if (!(px >= 1.0f)) {
        return 1u;
    }
    return px > (float)MAX_DEVICE ? MAX_DEVICE + 1u : (uint32_t)px;
}

/* The directory of a file argument, absolute and with forward slashes, so that the resources of the page (relative to its
 * file) are allowed for the runtime the way the viewer allows them. */
static bool dir_of_file(const char *arg, char *dir, size_t cap)
{
    char path[2048];
    const bool absolute = arg[0] == '/' || arg[0] == '\\' || (SDL_isalpha((unsigned char)arg[0]) && arg[1] == ':');
    if (absolute) {
        const int n = SDL_snprintf(path, sizeof path, "%s", arg);
        if (n < 0 || (size_t)n >= sizeof path) {
            return false;
        }
    } else {
        char *cwd = SDL_GetCurrentDirectory();
        if (cwd == nullptr) {
            return false;
        }
        size_t cl = SDL_strlen(cwd);
        while (cl > 0 && (cwd[cl - 1] == '/' || cwd[cl - 1] == '\\')) {
            cl--;
        }
        const int n = SDL_snprintf(path, sizeof path, "%.*s/%s", (int)cl, cwd, arg);
        SDL_free(cwd);
        if (n < 0 || (size_t)n >= sizeof path) {
            return false;
        }
    }
    for (char *c = path; *c != '\0'; c++) {
        if (*c == '\\') {
            *c = '/';
        }
    }
    char *slash = SDL_strrchr(path, '/');
    if (slash == nullptr) {
        return false;
    }
    if (slash == path) {
        return SDL_strlcpy(dir, "/", cap) < cap;
    }
    *slash = '\0';
    return SDL_strlcpy(dir, path, cap) < cap;
}

/* Renders one frame of the view and waits for it. changed gets what emb_view_render reports. False when no command buffer
 * could be acquired. */
static bool render_once(SDL_GPUDevice *dev, emb_view *view, bool *changed)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (cmd == nullptr) {
        return false;
    }
    *changed = emb_view_render(view, cmd);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(dev, true, &fence, 1);
        SDL_ReleaseGPUFence(dev, fence);
    } else {
        SDL_WaitForGPUIdle(dev);
    }
    return true;
}

/* Renders until the picture is final: until the system font index is ready (when wait_fonts), then until QUIET_FRAMES frames
 * in a row change nothing. The frames are capped in all. False when a frame could not be rendered. */
static bool settle(SDL_GPUDevice *dev, emb_runtime *rt, emb_view *view, bool wait_fonts)
{
    uint32_t frames = 0;
    bool capped = false;
    bool changed = false;
    if (wait_fonts) {
        for (;;) {
            if (!render_once(dev, view, &changed)) {
                return false;
            }
            frames++;
            emb_runtime_stats st;
            SDL_memset(&st, 0, sizeof st);
            st.size = sizeof st;
            emb_runtime_stats_get(rt, &st);
            if (st.system_index_ready == 1) {
                break;
            }
            if (frames >= FRAME_CAP) {
                capped = true;
                break;
            }
            SDL_Delay(5);
        }
    }
    uint32_t quiet = 0;
    while (!capped && quiet < QUIET_FRAMES) {
        if (frames >= FRAME_CAP) {
            capped = true;
            break;
        }
        if (!render_once(dev, view, &changed)) {
            return false;
        }
        frames++;
        quiet = changed ? 0 : quiet + 1;
    }
    if (capped) {
        fprintf(stderr, "shot: the picture did not settle in %u frames; writing it as it is\n", FRAME_CAP);
    }
    return true;
}

/* Copies a w x h RGBA8 texture into a new buffer (SDL_free it), through a download transfer buffer. */
static uint8_t *read_texture(SDL_GPUDevice *dev, SDL_GPUTexture *tex, uint32_t w, uint32_t h)
{
    const size_t bytes = (size_t)w * (size_t)h * 4u;
    SDL_GPUTransferBufferCreateInfo tbci;
    SDL_memset(&tbci, 0, sizeof tbci);
    tbci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tbci.size = (Uint32)bytes;
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbci);
    if (tb == nullptr) {
        return nullptr;
    }
    uint8_t *out = nullptr;
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (cmd != nullptr) {
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTextureRegion region;
        SDL_memset(&region, 0, sizeof region);
        region.texture = tex;
        region.w = w;
        region.h = h;
        region.d = 1;
        SDL_GPUTextureTransferInfo info;
        SDL_memset(&info, 0, sizeof info);
        info.transfer_buffer = tb;
        info.pixels_per_row = w;
        info.rows_per_layer = h;
        SDL_DownloadFromGPUTexture(cp, &region, &info);
        SDL_EndGPUCopyPass(cp);
        SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (fence != nullptr) {
            SDL_WaitForGPUFences(dev, true, &fence, 1);
            SDL_ReleaseGPUFence(dev, fence);
            void *mapped = SDL_MapGPUTransferBuffer(dev, tb, false);
            if (mapped != nullptr) {
                out = SDL_malloc(bytes);
                if (out != nullptr) {
                    SDL_memcpy(out, mapped, bytes);
                }
                SDL_UnmapGPUTransferBuffer(dev, tb);
            }
        }
    }
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    return out;
}

static bool save_picture(SDL_GPUDevice *dev, SDL_GPUTexture *tex, uint32_t w, uint32_t h, const char *path)
{
    uint8_t *px = read_texture(dev, tex, w, h);
    if (px == nullptr) {
        fprintf(stderr, "shot: cannot read the picture back\n");
        return false;
    }
    bool ok = false;
    SDL_Surface *surf = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_RGBA32, px, (int)(w * 4u));
    if (surf != nullptr) {
        ok = SDL_SaveBMP(surf, path);
        SDL_DestroySurface(surf);
    }
    if (!ok) {
        fprintf(stderr, "shot: cannot write %s: %s\n", path, SDL_GetError());
    }
    SDL_free(px);
    return ok;
}

static int run(const options *o)
{
    int rc = EXIT_FAIL;
    emb_runtime *rt = nullptr;
    emb_view *view = nullptr;
    SDL_GPUDevice *dev = nullptr;

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        /* No video driver: the same "cannot run here" case as no GPU device. */
        fprintf(stderr, "shot: no video (SDL_Init): %s\n", SDL_GetError());
        return EXIT_NO_GPU;
    }
    /* No window: the device is the host's, as an offscreen view expects. The formats are those of examples/offscreen. */
    dev = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_MSL, false, nullptr);
    if (dev == nullptr) {
        fprintf(stderr, "shot: no GPU device: %s\n", SDL_GetError());
        rc = EXIT_NO_GPU;
        goto quit;
    }

    emb_runtime_desc rd;
    SDL_memset(&rd, 0, sizeof rd);
    rd.size = sizeof rd;
    rd.flags = o->no_system_fonts ? EMB_RUNTIME_NO_SYSTEM_FONTS : 0u;
    rt = emb_runtime_create(&rd);
    if (rt == nullptr) {
        fprintf(stderr, "shot: cannot create the runtime\n");
        goto quit;
    }

    char dir[2048];
    if (!dir_of_file(o->page, dir, sizeof dir)) {
        fprintf(stderr, "shot: cannot use the directory of %s (path too long or no working directory)\n", o->page);
        goto quit;
    }
    if (!emb_runtime_allow_path(rt, dir)) {
        fprintf(stderr, "shot: cannot allow directory %s\n", dir);
    }

    emb_view_desc vd;
    SDL_memset(&vd, 0, sizeof vd);
    vd.size = sizeof vd;
    vd.mode = EMB_VIEW_OFFSCREEN;
    vd.width = o->w;
    vd.height = o->h;
    vd.scale = o->scale;
    vd.device = dev;
    vd.scheme = o->scheme;
    vd.text_aa = o->aa;
    vd.text_hinting = o->hinting;
    view = emb_view_create(rt, &vd);
    if (view == nullptr) {
        fprintf(stderr, "shot: cannot create the view\n");
        goto quit;
    }
    if (!emb_view_load_url(view, o->page)) {
        fprintf(stderr, "shot: cannot load %s\n", o->page);
        goto quit;
    }
    if (!settle(dev, rt, view, !o->no_system_fonts)) {
        fprintf(stderr, "shot: cannot render a frame\n");
        goto quit;
    }

    SDL_GPUTexture *tex = emb_view_texture(view);
    if (tex == nullptr) {
        fprintf(stderr, "shot: the view has no texture\n");
        goto quit;
    }
    const uint32_t dw = device_px(o->w, o->scale);
    const uint32_t dh = device_px(o->h, o->scale);
    if (save_picture(dev, tex, dw, dh, o->out)) {
        rc = EXIT_OK;
    }

quit:
    if (view != nullptr) {
        emb_view_destroy(view);
    }
    if (rt != nullptr) {
        emb_runtime_destroy(rt);
    }
    if (dev != nullptr) {
        SDL_DestroyGPUDevice(dev);
    }
    SDL_Quit();
    return rc;
}

int main(int argc, char **argv)
{
    options o;
    SDL_memset(&o, 0, sizeof o);
    o.w = 1000;
    o.h = 800;
    o.scale = 1.0f;
    o.aa = EMB_TEXT_AA_GRAY;
    o.hinting = EMB_TEXT_HINTING_NATURAL;
    o.scheme = EMB_SCHEME_LIGHT;

    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *a = argv[i];
        const bool more = i + 1 < argc;
        if (SDL_strcmp(a, "--size") == 0 && more) {
            if (!parse_size(argv[++i], &o.w, &o.h)) {
                fprintf(stderr, "shot: bad size %s (WxH)\n", argv[i]);
                return EXIT_USAGE;
            }
        } else if (SDL_strcmp(a, "--scale") == 0 && more) {
            if (!parse_scale(argv[++i], &o.scale)) {
                fprintf(stderr, "shot: bad scale %s\n", argv[i]);
                return EXIT_USAGE;
            }
        } else if (SDL_strcmp(a, "--aa") == 0 && more) {
            const char *v = argv[++i];
            if (SDL_strcmp(v, "gray") == 0) {
                o.aa = EMB_TEXT_AA_GRAY;
            } else if (SDL_strcmp(v, "lcd") == 0) {
                o.aa = EMB_TEXT_AA_LCD_RGB;
            } else if (SDL_strcmp(v, "lcd-bgr") == 0) {
                o.aa = EMB_TEXT_AA_LCD_BGR;
            } else {
                fprintf(stderr, "shot: bad --aa %s\n", v);
                return EXIT_USAGE;
            }
        } else if (SDL_strcmp(a, "--hinting") == 0 && more) {
            const char *v = argv[++i];
            if (SDL_strcmp(v, "natural") == 0) {
                o.hinting = EMB_TEXT_HINTING_NATURAL;
            } else if (SDL_strcmp(v, "sharp") == 0) {
                o.hinting = EMB_TEXT_HINTING_SHARP;
            } else if (SDL_strcmp(v, "none") == 0) {
                o.hinting = EMB_TEXT_HINTING_NONE;
            } else {
                fprintf(stderr, "shot: bad --hinting %s\n", v);
                return EXIT_USAGE;
            }
        } else if (SDL_strcmp(a, "--dark") == 0) {
            o.scheme = EMB_SCHEME_DARK;
        } else if (SDL_strcmp(a, "--no-system-fonts") == 0) {
            o.no_system_fonts = true;
        } else {
            usage(argv[0]);
            return EXIT_USAGE;
        }
    }
    if (argc - i != 2) {
        usage(argv[0]);
        return EXIT_USAGE;
    }
    if (device_px(o.w, o.scale) > MAX_DEVICE || device_px(o.h, o.scale) > MAX_DEVICE) {
        fprintf(stderr, "shot: the device size %ux%u at scale %g is above %u px per side\n", o.w, o.h, (double)o.scale,
                MAX_DEVICE);
        return EXIT_USAGE;
    }
    o.page = argv[i];
    o.out = argv[i + 1];
    return run(&o);
}
