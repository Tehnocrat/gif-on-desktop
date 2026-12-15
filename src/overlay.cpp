/*
 * overlay.cpp — always-on-top, click-through image/GIF layer-shell overlay.
 *
 * Fullscreen transparent layer-shell surface; the image is placed at an
 * anchor + margins and can be dragged when not click-through. Controlled
 * live by the Qt panel over stdin lines (see README / apply_command()).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define STB_IMAGE_IMPLEMENTATION
#include "../vendor/stb_image.h"

/* The vendored layer-shell XML references xdg_popup (v5 set_popup request we
 * never use) but we don't link xdg-shell, so provide the symbol. */
extern "C" const struct wl_interface xdg_popup_interface = {
    "xdg_popup", 6, 0, nullptr, 0, nullptr,
};

#define NBUF 2

struct rect { int x, y, w, h, valid; };

struct output {
    struct wl_output *wl;
    int scale;
    int x, y; /* logical layout position (for X11 pointer -> surface coords) */
};

struct app {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct output outputs[8];
    int noutputs;
    int scale; /* buffer scale of the output we are on */

    struct wl_buffer *bufs[NBUF];
    uint8_t *data[NBUF];
    size_t size[NBUF];
    int busy[NBUF];
    struct rect drawn[NBUF];
    int cur;
    int BW, BH; /* buffer size in pixels */
    int W, H;   /* logical surface size */
    int configured;
    int need_blank;
    double next_try;
    double next_frame;

    /* image */
    uint8_t *pixels;
    int iw, ih, frames;
    int *delays;
    int frame;

    /* settings (set by controller) */
    int pct;        /* displayed size in % of natural logical size */
    float opacity;  /* 0..1 */
    uint32_t anchor;
    int mx, my;     /* margins relative to anchor edges (logical px) */
    int clickthrough;
    int visible;
    int hoverhide;     /* hide image while pointer hovers over it */
    int hover_hidden;
    int cur_output;

    /* global pointer via X11 (XWayland) for hover detection without
     * stealing clicks from the compositor */
    int hov_x, hov_y, hov_valid;
    int hov_from_script; /* controller sends ptr x y (KWin script) */
    double hov_last;
    int x11_state; /* 0 untried, 1 ok, -1 unavailable */
    void *x11_lib;
    void *x11_dpy;
    unsigned long x11_root;
    int (*x11_query)(void *, unsigned long, unsigned long *, unsigned long *,
                     int *, int *, int *, int *, unsigned int *);

    /* image rect in surface coordinates */
    int img_x, img_y, img_w, img_h;

    /* pointer / drag */
    int dragging;
    double px, py;
    int grab_dx, grab_dy;

    /* stdin line buffer */
    char inbuf[8192];
    int inlen;
};

static volatile sig_atomic_t running = 1;
static void on_signal(int sig) { (void)sig; running = 0; }

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static inline int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* ------------------------------------------------------------------ shm */

static int create_shm_file(size_t size)
{
    int fd = memfd_create("gifdesktop", MFD_CLOEXEC);
    if (fd < 0) {
        char tmpl[] = "/tmp/gifdesktop-XXXXXX";
        fd = mkstemp(tmpl);
        if (fd < 0)
            return -1;
        unlink(tmpl);
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void buffer_release(void *data, struct wl_buffer *wl_buffer)
{
    struct app *a = static_cast<struct app *>(data);
    for (int i = 0; i < NBUF; i++)
        if (a->bufs[i] == wl_buffer)
            a->busy[i] = 0;
}

static const struct wl_buffer_listener buffer_listener = {
    buffer_release,
};

static void free_buffers(struct app *a)
{
    for (int i = 0; i < NBUF; i++) {
        if (a->bufs[i])
            wl_buffer_destroy(a->bufs[i]);
        if (a->data[i])
            munmap(a->data[i], a->size[i]);
        a->bufs[i] = NULL;
        a->data[i] = NULL;
        a->size[i] = 0;
        a->busy[i] = 0;
        a->drawn[i].valid = 0;
    }
    a->cur = 0;
    a->BW = a->BH = 0;
}

static int alloc_buffers(struct app *a, int w, int h)
{
    free_buffers(a);
    if (w <= 0 || h <= 0)
        return 0;
    size_t stride = (size_t)w * 4;
    size_t size = stride * (size_t)h;
    int fd = create_shm_file(size);
    if (fd < 0) {
        fprintf(stderr, "overlay: shm file failed: %s\n", strerror(errno));
        return -1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)size);
    if (!pool) {
        close(fd);
        return -1;
    }
    for (int i = 0; i < NBUF; i++) {
        void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            wl_shm_pool_destroy(pool);
            close(fd);
            free_buffers(a);
            return -1;
        }
        memset(p, 0, size);
        a->data[i] = static_cast<uint8_t *>(p);
        a->size[i] = size;
        a->bufs[i] = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride,
                                               WL_SHM_FORMAT_ARGB8888);
        wl_buffer_add_listener(a->bufs[i], &buffer_listener, a);
    }
    wl_shm_pool_destroy(pool);
    close(fd);
    a->BW = w;
    a->BH = h;
    return 0;
}

/* -------------------------------------------------------------- rendering */

static void clear_rect(uint8_t *dst, size_t stride, int bw, int bh, struct rect r)
{
    if (!r.valid)
        return;
    int x0 = clampi(r.x, 0, bw), x1 = clampi(r.x + r.w, 0, bw);
    int y0 = clampi(r.y, 0, bh), y1 = clampi(r.y + r.h, 0, bh);
    if (x1 <= x0 || y1 <= y0)
        return;
    size_t len = (size_t)(x1 - x0) * 4;
    for (int y = y0; y < y1; y++)
        memset(dst + (size_t)y * stride + (size_t)x0 * 4, 0, len);
}

/* bilinear scale frame into premultiplied ARGB8888 bytes (B,G,R,A) at rect */
static void render_into(struct app *a, int frame, uint8_t *dst, size_t stride,
                        int bw, int bh, int rx, int ry, int rw, int rh)
{
    if (rw <= 0 || rh <= 0 || !a->pixels)
        return;
    const uint8_t *src = a->pixels + (size_t)frame * (size_t)a->iw * (size_t)a->ih * 4;
    const float op = a->opacity;
    int x0 = clampi(rx, 0, bw), x1 = clampi(rx + rw, 0, bw);
    int y0 = clampi(ry, 0, bh), y1 = clampi(ry + rh, 0, bh);

    for (int y = y0; y < y1; y++) {
        float v = ((float)(y - ry) + 0.5f) * (float)a->ih / (float)rh - 0.5f;
        int sy0 = (int)floorf(v);
        float ty = v - (float)sy0;
        int sy1 = clampi(sy0 + 1, 0, a->ih - 1);
        sy0 = clampi(sy0, 0, a->ih - 1);
        const uint8_t *r0 = src + (size_t)sy0 * (size_t)a->iw * 4;
        const uint8_t *r1 = src + (size_t)sy1 * (size_t)a->iw * 4;
        uint8_t *out = dst + (size_t)y * stride;

        for (int x = x0; x < x1; x++) {
            float u = ((float)(x - rx) + 0.5f) * (float)a->iw / (float)rw - 0.5f;
            int sx0 = (int)floorf(u);
            float tx = u - (float)sx0;
            int sx1 = clampi(sx0 + 1, 0, a->iw - 1);
            sx0 = clampi(sx0, 0, a->iw - 1);

            const uint8_t *p00 = r0 + (size_t)sx0 * 4;
            const uint8_t *p10 = r0 + (size_t)sx1 * 4;
            const uint8_t *p01 = r1 + (size_t)sx0 * 4;
            const uint8_t *p11 = r1 + (size_t)sx1 * 4;

            float w00 = (1 - tx) * (1 - ty), w10 = tx * (1 - ty);
            float w01 = (1 - tx) * ty, w11 = tx * ty;
            float c[4];
            for (int k = 0; k < 4; k++)
                c[k] = p00[k] * w00 + p10[k] * w10 + p01[k] * w01 + p11[k] * w11;

            float af = (c[3] / 255.0f) * op;
            uint8_t *q = out + (size_t)x * 4;
            q[0] = (uint8_t)(c[2] * af + 0.5f); /* B */
            q[1] = (uint8_t)(c[1] * af + 0.5f); /* G */
            q[2] = (uint8_t)(c[0] * af + 0.5f); /* R */
            q[3] = (uint8_t)(c[3] * op + 0.5f); /* A */
        }
    }
}

static void layout(struct app *a)
{
    int base_w = (a->iw + a->scale - 1) / a->scale;
    int base_h = (a->ih + a->scale - 1) / a->scale;
    int w = (base_w * a->pct + 50) / 100;
    int h = (base_h * a->pct + 50) / 100;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int x, y;
    if (a->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT)
        x = a->mx;
    else if (a->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)
        x = a->W - a->mx - w;
    else
        x = (a->W - w) / 2;
    if (a->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP)
        y = a->my;
    else if (a->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)
        y = a->H - a->my - h;
    else
        y = (a->H - h) / 2;
    a->img_x = x;
    a->img_y = y;
    a->img_w = w;
    a->img_h = h;
}

/* recompute margins from current image position, preserving anchored axes */
static void margins_from_image(struct app *a)
{
    uint32_t anc = a->anchor;
    if (!(anc & (ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)))
        anc |= ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    if (!(anc & (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)))
        anc |= ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    if (anc & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT)
        a->mx = a->img_x;
    else
        a->mx = a->W - a->img_x - a->img_w;
    if (anc & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP)
        a->my = a->img_y;
    else
        a->my = a->H - a->img_y - a->img_h;
    if (a->anchor != anc) {
        a->anchor = anc;
        printf("anchor %s\n", (anc == (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT)) ? "top-left" :
               (anc == (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)) ? "top-right" :
               (anc == (ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT)) ? "bottom-left" :
               (anc == (ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)) ? "bottom-right" :
               (anc == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) ? "top" :
               (anc == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) ? "bottom" :
               (anc == ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) ? "left" :
               (anc == ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) ? "right" : "center");
        fflush(stdout);
    }
}

static void update_input_region(struct app *a)
{
    if (!a->surface || !a->compositor)
        return;
    struct wl_region *r = wl_compositor_create_region(a->compositor);
    if (!r)
        return;
    if (a->visible && !a->clickthrough) {
        if (a->dragging) {
            wl_region_add(r, 0, 0, a->W, a->H);
        } else if (a->pixels) {
            int x0 = clampi(a->img_x, 0, a->W);
            int y0 = clampi(a->img_y, 0, a->H);
            int x1 = clampi(a->img_x + a->img_w, 0, a->W);
            int y1 = clampi(a->img_y + a->img_h, 0, a->H);
            if (x1 > x0 && y1 > y0)
                wl_region_add(r, x0, y0, x1 - x0, y1 - y0);
        }
    }
    wl_surface_set_input_region(a->surface, r);
    wl_region_destroy(r);
    wl_surface_commit(a->surface);
}

static int pointer_inside_image(struct app *a)
{
    if (!a->hov_valid || !a->pixels)
        return 0;
    return a->hov_x >= a->img_x && a->hov_x < a->img_x + a->img_w &&
           a->hov_y >= a->img_y && a->hov_y < a->img_y + a->img_h;
}

static void set_hover_hidden(struct app *a, int hidden)
{
    if (hidden == a->hover_hidden)
        return;
    a->hover_hidden = hidden;
    if (getenv("GIFDESKTOP_DEBUG"))
        fprintf(stderr, "overlay: hover_hidden=%d ptr=(%d,%d) img=(%d,%d %dx%d)\n",
                hidden, a->hov_x, a->hov_y, a->img_x, a->img_y, a->img_w, a->img_h);
    a->need_blank = 1;
    a->next_try = 0;
    a->next_frame = 0;
}

static void update_hover(struct app *a)
{
    int hidden = a->hoverhide && !a->dragging && pointer_inside_image(a);
    set_hover_hidden(a, hidden);
}

/* Query the global pointer through XWayland (XQueryPointer). Wayland itself
 * deliberately hides the global cursor position; X11 still exposes it, and
 * this lets us detect hovering without putting the surface in the input path
 * (so clicks keep passing through). */
static int x11_init(struct app *a)
{
    if (a->x11_state != 0)
        return a->x11_state;
    a->x11_state = -1;
    void *lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!lib)
        lib = dlopen("libX11.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lib)
        return -1;
    void *(*open_dpy)(const char *) =
        reinterpret_cast<void *(*)(const char *)>(dlsym(lib, "XOpenDisplay"));
    unsigned long (*root_win)(void *) =
        reinterpret_cast<unsigned long (*)(void *)>(dlsym(lib, "XDefaultRootWindow"));
    int (*query)(void *, unsigned long, unsigned long *, unsigned long *,
                 int *, int *, int *, int *, unsigned int *) =
        reinterpret_cast<int (*)(void *, unsigned long, unsigned long *,
                                 unsigned long *, int *, int *, int *,
                                 int *, unsigned int *)>(
            dlsym(lib, "XQueryPointer"));
    if (!open_dpy || !root_win || !query)
        return -1;
    void *dpy = open_dpy(NULL);
    if (!dpy)
        return -1;
    unsigned long root = root_win(dpy);
    if (!root)
        return -1;
    a->x11_lib = lib;
    a->x11_dpy = dpy;
    a->x11_root = root;
    a->x11_query = query;
    a->x11_state = 1;
    return 1;
}

static void poll_hover(struct app *a, double now)
{
    if (!a->hoverhide || a->hov_from_script)
        return;
    if (a->hov_last > 0 && now - a->hov_last < 0.025)
        return;
    a->hov_last = now;
    if (x11_init(a) < 0) {
        if (getenv("GIFDESKTOP_DEBUG") && a->hov_valid != -1) {
            fprintf(stderr, "overlay: X11 pointer query unavailable\n");
            a->hov_valid = -1;
        }
        a->hov_valid = 0;
        update_hover(a);
        return;
    }
    unsigned long rr = 0, cr = 0;
    int rx = 0, ry = 0, wx = 0, wy = 0;
    unsigned int mask = 0;
    if (!a->x11_query(a->x11_dpy, a->x11_root, &rr, &cr, &rx, &ry, &wx, &wy,
                      &mask)) {
        a->hov_valid = 0;
    } else {
        int ox = 0, oy = 0;
        if (a->cur_output >= 0 && a->cur_output < a->noutputs) {
            ox = a->outputs[a->cur_output].x;
            oy = a->outputs[a->cur_output].y;
        }
        a->hov_x = rx - ox;
        a->hov_y = ry - oy;
        a->hov_valid = 1;
    }
    if (getenv("GIFDESKTOP_DEBUG")) {
        static double dbg_last = 0;
        if (now - dbg_last > 0.4) {
            dbg_last = now;
            fprintf(stderr, "overlay: poll ptr=(%d,%d) valid=%d img=(%d,%d %dx%d) hidden=%d\n",
                    a->hov_x, a->hov_y, a->hov_valid, a->img_x, a->img_y,
                    a->img_w, a->img_h, a->hover_hidden);
        }
    }
    update_hover(a);
}

static int draw(struct app *a)
{
    if (!a->configured || a->W <= 0 || a->H <= 0 || a->BW <= 0 || a->BH <= 0)
        return 0;
    int i = a->cur;
    if (a->busy[i]) {
        i ^= 1;
        if (a->busy[i])
            return 0;
    }
    a->cur = i ^ 1;

    size_t stride = (size_t)a->BW * 4;
    uint8_t *dst = a->data[i];
    int rx = a->img_x * a->scale, ry = a->img_y * a->scale;
    int rw = a->img_w * a->scale, rh = a->img_h * a->scale;
    struct rect nr = { rx, ry, rw, rh, 1 };

    clear_rect(dst, stride, a->BW, a->BH, a->drawn[i]);
    clear_rect(dst, stride, a->BW, a->BH, nr);
    render_into(a, a->frame, dst, stride, a->BW, a->BH, rx, ry, rw, rh);

    /* damage union of previous and new rects */
    int dx0, dy0, dx1, dy1;
    if (a->drawn[i].valid) {
        struct rect p = a->drawn[i];
        dx0 = p.x < nr.x ? p.x : nr.x;
        dy0 = p.y < nr.y ? p.y : nr.y;
        dx1 = (p.x + p.w) > (nr.x + nr.w) ? p.x + p.w : nr.x + nr.w;
        dy1 = (p.y + p.h) > (nr.y + nr.h) ? p.y + p.h : nr.y + nr.h;
    } else {
        dx0 = nr.x; dy0 = nr.y; dx1 = nr.x + nr.w; dy1 = nr.y + nr.h;
    }
    dx0 = clampi(dx0, 0, a->BW);
    dy0 = clampi(dy0, 0, a->BH);
    dx1 = clampi(dx1, 0, a->BW);
    dy1 = clampi(dy1, 0, a->BH);

    wl_surface_attach(a->surface, a->bufs[i], 0, 0);
    if (dx1 > dx0 && dy1 > dy0)
        wl_surface_damage_buffer(a->surface, dx0, dy0, dx1 - dx0, dy1 - dy0);
    wl_surface_commit(a->surface);
    a->busy[i] = 1;
    a->drawn[i] = nr;
    a->need_blank = 0;

    if (a->frames > 1) {
        int d = a->delays ? a->delays[a->frame] : 100;
        if (d < 10) d = 10;
        if (d > 10000) d = 10000;
        a->next_frame = now_sec() + d / 1000.0;
        a->frame = (a->frame + 1) % a->frames;
    } else {
        a->next_frame = 1e30;
    }
    return 1;
}

static int blank_surface(struct app *a)
{
    if (!a->configured || a->BW <= 0 || !a->bufs[0])
        return 1;
    for (int k = 0; k < NBUF; k++) {
        int i = (a->cur + k) % NBUF;
        if (a->busy[i])
            continue;
        size_t stride = (size_t)a->BW * 4;
        /* clear whatever this buffer had drawn; everything else is zero */
        clear_rect(a->data[i], stride, a->BW, a->BH, a->drawn[i]);
        /* attach it and repaint the whole (now transparent) surface so
         * anything the other buffer still showed disappears too */
        wl_surface_attach(a->surface, a->bufs[i], 0, 0);
        wl_surface_damage_buffer(a->surface, 0, 0, a->BW, a->BH);
        wl_surface_commit(a->surface);
        a->busy[i] = 1;
        a->drawn[i].valid = 0;
        return 1;
    }
    return 0; /* both buffers busy, retry soon */
}

/* ------------------------------------------------------------ wayland glue */

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface, uint32_t version)
{
    struct app *a = static_cast<struct app *>(data);
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        a->compositor = static_cast<struct wl_compositor *>(wl_registry_bind(
            registry, name, &wl_compositor_interface, version < 4 ? version : 4));
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        a->shm = static_cast<struct wl_shm *>(
            wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        a->layer_shell = static_cast<struct zwlr_layer_shell_v1 *>(
            wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
                             version < 4 ? version : 4));
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        if (!a->seat)
            a->seat = static_cast<struct wl_seat *>(wl_registry_bind(
                registry, name, &wl_seat_interface, version < 5 ? version : 5));
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        if (a->noutputs < 8) {
            struct output *o = &a->outputs[a->noutputs];
            o->wl = static_cast<struct wl_output *>(wl_registry_bind(
                registry, name, &wl_output_interface, version < 2 ? version : 2));
            o->scale = 1;
            a->noutputs++;
        }
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name)
{
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = {
    registry_global, registry_global_remove,
};

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel,
                            const char *make, const char *model, int32_t transform)
{
    (void)o; (void)pw; (void)ph; (void)subpixel;
    (void)make; (void)model; (void)transform;
    struct output *out = static_cast<struct output *>(d);
    out->x = x;
    out->y = y;
}
static void output_mode(void *d, struct wl_output *o, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh)
{
    (void)d; (void)o; (void)flags; (void)w; (void)h; (void)refresh;
}
static void output_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void output_scale(void *d, struct wl_output *o, int32_t factor)
{
    (void)o;
    struct output *out = static_cast<struct output *>(d);
    if (factor >= 1)
        out->scale = factor;
}
static const struct wl_output_listener output_listener = {
    output_geometry, output_mode, output_done, output_scale, nullptr, nullptr,
};

static void update_scale(struct app *a, int s)
{
    if (s < 1) s = 1;
    if (s == a->scale)
        return;
    a->scale = s;
    if (a->surface)
        wl_surface_set_buffer_scale(a->surface, s);
    if (a->configured && a->W > 0 && a->H > 0) {
        if (alloc_buffers(a, a->W * s, a->H * s) < 0)
            running = 0;
        layout(a);
        update_input_region(a);
    }
    a->next_try = 0;
}

static void surface_enter(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)surface;
    struct app *a = static_cast<struct app *>(data);
    for (int i = 0; i < a->noutputs; i++)
        if (a->outputs[i].wl == output) {
            a->cur_output = i;
            update_scale(a, a->outputs[i].scale);
            return;
        }
}
static void surface_leave(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)data; (void)surface; (void)output;
}
static const struct wl_surface_listener surface_listener = {
    surface_enter, surface_leave, nullptr, nullptr,
};

static void layer_surface_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                                    uint32_t serial, uint32_t width, uint32_t height)
{
    struct app *a = static_cast<struct app *>(data);
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    if (!width || !height)
        return;
    a->W = (int)width;
    a->H = (int)height;
    if (a->BW != a->W * a->scale || a->BH != a->H * a->scale || !a->bufs[0]) {
        if (alloc_buffers(a, a->W * a->scale, a->H * a->scale) < 0) {
            running = 0;
            return;
        }
    }
    a->configured = 1;
    if (a->pixels)
        layout(a);
    update_input_region(a);
    update_hover(a);
    a->next_try = 0;
    a->next_frame = 0;
    printf("size %d %d\n", a->W, a->H);
    fflush(stdout);
}

static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
    (void)data; (void)ls;
    running = 0;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    layer_surface_configure, layer_surface_closed,
};

/* ------------------------------------------------------------- pointer/drag */

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)p; (void)serial; (void)surface;
    struct app *a = static_cast<struct app *>(data);
    a->px = wl_fixed_to_double(sx);
    a->py = wl_fixed_to_double(sy);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface)
{
    (void)data; (void)p; (void)serial; (void)surface;
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy)
{
    (void)p; (void)time;
    struct app *a = static_cast<struct app *>(data);
    a->px = wl_fixed_to_double(sx);
    a->py = wl_fixed_to_double(sy);
    if (!a->dragging || a->clickthrough || !a->visible)
        return;
    int nx = (int)lround(a->px) - a->grab_dx;
    int ny = (int)lround(a->py) - a->grab_dy;
    /* keep at least 32px on screen */
    nx = clampi(nx, 32 - a->img_w, a->W - 32);
    ny = clampi(ny, 32 - a->img_h, a->H - 32);
    if (nx == a->img_x && ny == a->img_y)
        return;
    a->img_x = nx;
    a->img_y = ny;
    margins_from_image(a);
    a->next_try = 0;
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state)
{
    (void)p; (void)serial; (void)time;
    struct app *a = static_cast<struct app *>(data);
    if (button != 0x110) /* BTN_LEFT */
        return;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (a->clickthrough || !a->visible || !a->pixels || a->dragging)
            return;
        int px = (int)lround(a->px), py = (int)lround(a->py);
        if (px < a->img_x || px >= a->img_x + a->img_w ||
            py < a->img_y || py >= a->img_y + a->img_h)
            return;
        a->dragging = 1;
        a->grab_dx = px - a->img_x;
        a->grab_dy = py - a->img_y;
        set_hover_hidden(a, 0);
        update_input_region(a);
    } else if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
        if (!a->dragging)
            return;
        a->dragging = 0;
        update_input_region(a);
        update_hover(a);
        printf("margin %d %d\n", a->mx, a->my);
        fflush(stdout);
    }
}

static void pointer_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v)
{ (void)d; (void)p; (void)t; (void)axis; (void)v; }
static void pointer_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }

static const struct wl_pointer_listener pointer_listener = {
    pointer_enter, pointer_leave, pointer_motion, pointer_button,
    pointer_axis, pointer_frame, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct app *a = static_cast<struct app *>(data);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(a->pointer, &pointer_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && a->pointer) {
        wl_pointer_destroy(a->pointer);
        a->pointer = NULL;
        a->dragging = 0;
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *name)
{ (void)d; (void)s; (void)name; }

static const struct wl_seat_listener seat_listener = {
    seat_capabilities, seat_name,
};

/* ------------------------------------------------------------------ image */

static uint8_t *read_file(const char *path, long *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "overlay: cannot open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    if (len <= 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    uint8_t *buf = static_cast<uint8_t *>(malloc((size_t)len));
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = len;
    return buf;
}

static uint8_t *decode_webp(const uint8_t *file, long len, int *w, int *h)
{
    typedef int (*get_info_fn)(const uint8_t *, size_t, int *, int *);
    typedef uint8_t *(*decode_fn)(const uint8_t *, size_t, int *, int *);
    typedef void (*free_fn)(void *);
    static int tried = 0;
    static get_info_fn get_info = NULL;
    static decode_fn decode_rgba = NULL;
    static free_fn webp_free = NULL;
    if (!tried) {
        tried = 1;
        void *lib = dlopen("libwebp.so.7", RTLD_LAZY | RTLD_LOCAL);
        if (!lib)
            lib = dlopen("libwebp.so", RTLD_LAZY | RTLD_LOCAL);
        if (lib) {
            get_info = reinterpret_cast<get_info_fn>(dlsym(lib, "WebPGetInfo"));
            decode_rgba = reinterpret_cast<decode_fn>(dlsym(lib, "WebPDecodeRGBA"));
            webp_free = reinterpret_cast<free_fn>(dlsym(lib, "WebPFree"));
            if (!get_info || !decode_rgba || !webp_free) {
                get_info = NULL;
                decode_rgba = NULL;
                webp_free = NULL;
            }
        }
    }
    if (!get_info)
        return NULL;
    int ww = 0, hh = 0;
    if (!get_info(file, (size_t)len, &ww, &hh) || ww <= 0 || hh <= 0)
        return NULL;
    int dw = 0, dh = 0;
    uint8_t *px = decode_rgba(file, (size_t)len, &dw, &dh);
    if (!px)
        return NULL;
    size_t sz = (size_t)dw * (size_t)dh * 4;
    uint8_t *out = static_cast<uint8_t *>(malloc(sz));
    if (out) {
        memcpy(out, px, sz);
        *w = dw;
        *h = dh;
    }
    webp_free(px);
    return out;
}

static void report_error(const char *path, const char *reason)
{
    char clean[512];
    size_t k = 0;
    for (const char *p = reason ? reason : "unknown error"; *p && k < sizeof(clean) - 1; p++)
        clean[k++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
    clean[k] = '\0';
    fprintf(stderr, "overlay: cannot decode %s: %s\n", path, clean);
    printf("error cannot decode %s: %s\n", path, clean);
    fflush(stdout);
}

static int load_image(struct app *a, const char *path)
{
    long len = 0;
    uint8_t *file = read_file(path, &len);
    if (!file) {
        report_error(path, strerror(errno));
        return -1;
    }
    int w = 0, h = 0, z = 0, comp = 0;
    int *delays = NULL;
    uint8_t *px = NULL;
    int frames = 1;

    /* animated GIF first (stb only does GIF via this entry point) */
    if (len >= 6 && memcmp(file, "GIF8", 4) == 0) {
        px = stbi_load_gif_from_memory(file, (int)len, &delays, &w, &h, &z,
                                       &comp, 4);
        frames = z > 0 ? z : 1;
    }
    /* still formats handled by stb: png, jpg, bmp, tga, psd, hdr, pnm, pic */
    if (!px) {
        px = stbi_load_from_memory(file, (int)len, &w, &h, &comp, 4);
        frames = 1;
        delays = NULL;
    }
    /* webp via system libwebp (loaded dynamically, no dev headers needed) */
    if (!px && len >= 12 && memcmp(file, "RIFF", 4) == 0 &&
        memcmp(file + 8, "WEBP", 4) == 0) {
        px = decode_webp(file, len, &w, &h);
        frames = 1;
        delays = NULL;
        if (!px) {
            report_error(path, "bad webp or animated webp (only still webp supported)");
            free(file);
            return -1;
        }
    }
    free(file);
    if (!px || w <= 0 || h <= 0) {
        report_error(path, px ? "invalid dimensions" : stbi_failure_reason());
        free(delays);
        return -1;
    }
    free(a->pixels);
    free(a->delays);
    a->pixels = px;
    a->delays = delays;
    a->iw = w;
    a->ih = h;
    a->frames = frames > 0 ? frames : 1;
    a->frame = 0;
    a->next_frame = 0;
    if (a->configured && a->W > 0) {
        layout(a);
        update_input_region(a);
        update_hover(a);
    }
    printf("image %d %d %d\n", w, h, a->frames);
    fflush(stdout);
    return 0;
}

/* ---------------------------------------------------------------- commands */

static const struct { const char *name; uint32_t bits; } anchors[] = {
    { "top-left",     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT },
    { "top",          ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP },
    { "top-right",    ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT },
    { "left",         ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT },
    { "center",       0 },
    { "right",        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT },
    { "bottom-left",  ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT },
    { "bottom",       ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM },
    { "bottom-right", ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT },
};

static void after_change(struct app *a)
{
    if (a->configured && a->W > 0) {
        if (a->pixels)
            layout(a);
        update_input_region(a);
    }
    update_hover(a);
    a->next_try = 0;
    a->next_frame = 0;
}

static void apply_command(struct app *a, char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;
    char *nl = strpbrk(line, "\r\n");
    if (nl)
        *nl = '\0';
    if (!*line)
        return;
    if (getenv("GIFDESKTOP_DEBUG"))
        fprintf(stderr, "overlay: cmd '%s'\n", line);

    char cmd[32];
    int n = 0;
    if (sscanf(line, "%31s%n", cmd, &n) != 1)
        return;
    char *rest = line + n;
    while (*rest == ' ' || *rest == '\t')
        rest++;

    if (strcmp(cmd, "file") == 0) {
        if (*rest)
            load_image(a, rest);
        after_change(a);
    } else if (strcmp(cmd, "pct") == 0) {
        int v = atoi(rest);
        if (v < 1) v = 1;
        if (v > 800) v = 800;
        a->pct = v;
        after_change(a);
    } else if (strcmp(cmd, "opacity") == 0) {
        float v = (float)atof(rest);
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        a->opacity = v;
        after_change(a);
    } else if (strcmp(cmd, "anchor") == 0) {
        for (size_t i = 0; i < sizeof(anchors) / sizeof(anchors[0]); i++)
            if (strcmp(rest, anchors[i].name) == 0) {
                a->anchor = anchors[i].bits;
                break;
            }
        after_change(a);
    } else if (strcmp(cmd, "margin") == 0) {
        int x = a->mx, y = a->my;
        if (sscanf(rest, "%d %d", &x, &y) == 2) {
            a->mx = x;
            a->my = y;
        }
        after_change(a);
    } else if (strcmp(cmd, "clickthrough") == 0) {
        a->clickthrough = atoi(rest) ? 1 : 0;
        if (a->clickthrough)
            a->dragging = 0;
        after_change(a);
    } else if (strcmp(cmd, "visible") == 0) {
        int v = atoi(rest) ? 1 : 0;
        if (v != a->visible) {
            a->visible = v;
            if (!v) {
                a->dragging = 0;
                a->need_blank = 1;
            } else {
                a->need_blank = 0;
            }
        }
        after_change(a);
    } else if (strcmp(cmd, "ptr") == 0) {
        int x = 0, y = 0;
        if (sscanf(rest, "%d %d", &x, &y) == 2) {
            int ox = 0, oy = 0;
            if (a->cur_output >= 0 && a->cur_output < a->noutputs) {
                ox = a->outputs[a->cur_output].x;
                oy = a->outputs[a->cur_output].y;
            }
            a->hov_x = x - ox;
            a->hov_y = y - oy;
            a->hov_valid = 1;
            a->hov_from_script = 1;
            update_hover(a);
        }
    } else if (strcmp(cmd, "hoverhide") == 0) {
        int v = atoi(rest) ? 1 : 0;
        if (getenv("GIFDESKTOP_DEBUG"))
            fprintf(stderr, "overlay: cmd hoverhide=%d\n", v);
        if (v != a->hoverhide) {
            a->hoverhide = v;
            a->hov_last = 0;
            if (!v)
                set_hover_hidden(a, 0);
            else if (!a->hov_from_script)
                poll_hover(a, now_sec());
            else
                update_hover(a);
        }
        after_change(a);
    } else if (strcmp(cmd, "quit") == 0) {
        running = 0;
    }
}

/* ------------------------------------------------------------------- main */

extern "C" int overlay_main(int argc, char **argv)
{
    struct app a {};
    a.scale = 1;
    a.pct = 25;
    a.opacity = 1.0f;
    a.anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    a.visible = 1;
    uint32_t layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
    const char *initial_file = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--layer") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "top") == 0) layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
            else if (strcmp(v, "bottom") == 0) layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
            else if (strcmp(v, "background") == 0) layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
            else layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
        } else if (argv[i][0] != '-') {
            initial_file = argv[i];
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    a.display = wl_display_connect(NULL);
    if (!a.display) {
        fprintf(stderr, "overlay: cannot connect to Wayland display\n");
        return 1;
    }

    struct wl_registry *registry = wl_display_get_registry(a.display);
    wl_registry_add_listener(registry, &registry_listener, &a);
    wl_display_roundtrip(a.display);
    if (!a.compositor || !a.shm) {
        fprintf(stderr, "overlay: compositor missing wl_compositor/wl_shm\n");
        return 1;
    }
    if (!a.layer_shell) {
        fprintf(stderr, "overlay: compositor does not advertise zwlr_layer_shell_v1\n");
        return 1;
    }

    /* need output listeners before roundtrip to receive output scale */
    for (int i = 0; i < a.noutputs; i++)
        wl_output_add_listener(a.outputs[i].wl, &output_listener, &a.outputs[i]);
    if (a.seat)
        wl_seat_add_listener(a.seat, &seat_listener, &a);
    wl_display_roundtrip(a.display);

    if (initial_file)
        load_image(&a, initial_file);

    a.surface = wl_compositor_create_surface(a.compositor);
    wl_surface_add_listener(a.surface, &surface_listener, &a);

    a.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        a.layer_shell, a.surface, NULL, layer, "gifondesktop");
    if (!a.layer_surface) {
        fprintf(stderr, "overlay: failed to create layer surface\n");
        return 1;
    }
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        a.layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    /* fullscreen surface anchored to all edges; image is positioned inside */
    zwlr_layer_surface_v1_set_anchor(
        a.layer_surface, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                         ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                         ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                         ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(a.layer_surface, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(a.layer_surface, 0);
    zwlr_layer_surface_v1_add_listener(a.layer_surface, &layer_surface_listener, &a);

    /* start click-through until told otherwise; commits initial state */
    struct wl_region *empty = wl_compositor_create_region(a.compositor);
    wl_surface_set_input_region(a.surface, empty);
    wl_region_destroy(empty);
    wl_surface_set_buffer_scale(a.surface, a.scale);
    wl_surface_commit(a.surface);

    /* non-blocking stdin for controller commands */
    int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (fl >= 0)
        fcntl(STDIN_FILENO, F_SETFL, fl | O_NONBLOCK);

    a.next_try = 0;
    while (running) {
        if (wl_display_dispatch_pending(a.display) < 0)
            break;
        if (wl_display_flush(a.display) < 0 && errno != EAGAIN)
            break;

        double now = now_sec();
        if (a.configured)
            poll_hover(&a, now);
        int want_show = a.visible && a.pixels &&
                        !(a.hoverhide && a.hover_hidden && !a.dragging);
        if (a.configured && now >= a.next_try) {
            if (want_show) {
                if (draw(&a))
                    a.next_try = (a.frames > 1) ? a.next_frame : 1e30;
                else
                    a.next_try = now + 0.004;
            } else if (a.need_blank) {
                if (blank_surface(&a)) {
                    a.need_blank = 0;
                    a.next_try = 1e30;
                } else {
                    a.next_try = now + 0.004;
                }
            } else {
                a.next_try = 1e30;
            }
        }

        int timeout = -1;
        if (a.configured && want_show && a.frames > 1) {
            double t = a.next_try - now_sec();
            if (t < 0) t = 0;
            if (t > 60) t = 60;
            timeout = (int)(t * 1000.0 + 0.9);
            if (a.busy[0] && a.busy[1] && timeout > 5)
                timeout = 5;
        } else if (a.configured && want_show && a.next_try < 1e29) {
            timeout = 0;
        }

        if (a.configured && a.hoverhide && !a.dragging &&
            (timeout < 0 || timeout > 25))
            timeout = 25;

        struct pollfd pfds[2];
        pfds[0].fd = wl_display_get_fd(a.display);
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = STDIN_FILENO;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int pr = poll(pfds, 2, timeout);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr > 0) {
            if (pfds[0].revents & (POLLERR | POLLHUP))
                break;
            if (pfds[0].revents & POLLIN) {
                if (wl_display_dispatch(a.display) < 0)
                    break;
            }
            if (pfds[1].revents & (POLLIN | POLLHUP)) {
                for (;;) {
                    char tmp[1024];
                    ssize_t r = read(STDIN_FILENO, tmp, sizeof(tmp));
                    if (r == 0) {
                        running = 0; /* controller went away */
                        break;
                    }
                    if (r < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK)
                            break;
                        running = 0;
                        break;
                    }
                    for (ssize_t k = 0; k < r; k++) {
                        if (tmp[k] == '\n') {
                            a.inbuf[a.inlen] = '\0';
                            apply_command(&a, a.inbuf);
                            a.inlen = 0;
                        } else if (a.inlen < (int)sizeof(a.inbuf) - 1) {
                            a.inbuf[a.inlen++] = tmp[k];
                        }
                    }
                }
            }
        }
    }

    if (a.pointer)
        wl_pointer_destroy(a.pointer);
    if (a.seat)
        wl_seat_destroy(a.seat);
    if (a.layer_surface)
        zwlr_layer_surface_v1_destroy(a.layer_surface);
    if (a.surface)
        wl_surface_destroy(a.surface);
    free_buffers(&a);
    for (int i = 0; i < a.noutputs; i++)
        if (a.outputs[i].wl)
            wl_output_destroy(a.outputs[i].wl);
    if (a.layer_shell)
        zwlr_layer_shell_v1_destroy(a.layer_shell);
    if (a.compositor)
        wl_compositor_destroy(a.compositor);
    if (a.shm)
        wl_shm_destroy(a.shm);
    if (registry)
        wl_registry_destroy(registry);
    if (a.display)
        wl_display_disconnect(a.display);
    free(a.pixels);
    free(a.delays);
    return 0;
}
