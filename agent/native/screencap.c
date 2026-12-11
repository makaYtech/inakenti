/*
 * screencap — постоянный клиент wlr-screencopy для ambilight.
 *
 * Один процесс на всё время захвата: кадры берутся через Wayland без
 * запуска grim на каждый кадр. Кадр уменьшается в C (box filter) до
 * заданной ширины и отдаётся в stdout как:
 *
 *     'S' 'C' | u16le width | u16le height | RGB width*height*3
 *
 * так что агент читает ровно 6 + w*h*3 байт на кадр и не парсит PPM.
 *
 * Сборка: agent/native/build.sh
 */
#define _GNU_SOURCE
#include <wayland-client.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

struct output_info {
    struct wl_output *wl;
    struct zxdg_output_v1 *xdg;
    char name[64];
    int have_name;
    int x, y;
    int w, h;           /* физический размер из wl_output.mode */
    int lw, lh;         /* логический размер из xdg_output */
    struct output_info *next;
};

struct ctx {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct zwlr_screencopy_manager_v1 *scm;
    struct zxdg_output_manager_v1 *xdg_mgr;
    struct output_info *outputs;
};

struct frame_state {
    struct ctx *ctx;
    struct zwlr_screencopy_frame_v1 *frame;
    struct wl_buffer *buffer;
    struct wl_shm_pool *pool;
    void *data;
    size_t size;
    int fd;
    uint32_t format, w, h, stride;
    int y_invert;
    int done, failed, bad_format;
};

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* ---------------------------------------------------------------- wl_output */
static void output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel,
                            const char *make, const char *model, int32_t transform) {
    (void)o; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model; (void)transform;
    struct output_info *out = data;
    out->x = x;
    out->y = y;
}

static void output_mode(void *data, struct wl_output *o, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh) {
    (void)o; (void)refresh;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    struct output_info *out = data;
    out->w = w;
    out->h = h;
}

static void output_done(void *data, struct wl_output *o) { (void)data; (void)o; }
static void output_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)data; (void)o; (void)factor;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

/* ---------------------------------------------------------------- xdg_output */
static void xdg_logical_position(void *data, struct zxdg_output_v1 *z, int32_t x, int32_t y) {
    (void)z;
    struct output_info *out = data;
    out->x = x;
    out->y = y;
}

static void xdg_logical_size(void *data, struct zxdg_output_v1 *z, int32_t w, int32_t h) {
    (void)z;
    struct output_info *out = data;
    out->lw = w;
    out->lh = h;
}

static void xdg_done(void *data, struct zxdg_output_v1 *z) { (void)data; (void)z; }
static void xdg_name(void *data, struct zxdg_output_v1 *z, const char *name) {
    (void)z;
    struct output_info *out = data;
    snprintf(out->name, sizeof out->name, "%s", name);
    out->have_name = 1;
}
static void xdg_description(void *data, struct zxdg_output_v1 *z, const char *d) {
    (void)data; (void)z; (void)d;
}

static const struct zxdg_output_v1_listener xdg_listener = {
    .logical_position = xdg_logical_position,
    .logical_size = xdg_logical_size,
    .done = xdg_done,
    .name = xdg_name,
    .description = xdg_description,
};

/* ---------------------------------------------------------------- registry */
static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver) {
    struct ctx *c = data;
    if (!strcmp(iface, wl_compositor_interface.name)) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name)) {
        c->scm = wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, 1);
    } else if (!strcmp(iface, zxdg_output_manager_v1_interface.name)) {
        uint32_t v = ver < 3 ? ver : 3;
        c->xdg_mgr = wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface, v);
    } else if (!strcmp(iface, wl_output_interface.name)) {
        struct output_info *out = calloc(1, sizeof *out);
        if (!out) return;
        /* v4 добавил события name/description; имена берём из xdg-output,
         * поэтому выше v3 не поднимаемся. */
        out->wl = wl_registry_bind(reg, name, &wl_output_interface, ver < 3 ? ver : 3);
        wl_output_add_listener(out->wl, &output_listener, out);
        out->next = c->outputs;
        c->outputs = out;
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

/* ---------------------------------------------------------------- shm buffer */
static int make_shm(struct frame_state *fs, uint32_t format, uint32_t w, uint32_t h,
                    uint32_t stride) {
    size_t size = (size_t)stride * h;
    int fd = memfd_create("inakenti-screencap", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(fs->ctx->shm, fd, (int32_t)size);
    if (!pool) { munmap(data, size); close(fd); return -1; }
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)w, (int32_t)h,
                                                         (int32_t)stride, format);
    if (!buffer) { wl_shm_pool_destroy(pool); munmap(data, size); close(fd); return -1; }

    /* старый буфер больше не нужен */
    if (fs->buffer) wl_buffer_destroy(fs->buffer);
    if (fs->pool) wl_shm_pool_destroy(fs->pool);
    if (fs->data && fs->data != MAP_FAILED) munmap(fs->data, fs->size);
    if (fs->fd >= 0) close(fs->fd);

    fs->fd = fd;
    fs->size = size;
    fs->data = data;
    fs->pool = pool;
    fs->buffer = buffer;
    fs->format = format;
    fs->w = w;
    fs->h = h;
    fs->stride = stride;
    return 0;
}

/* ---------------------------------------------------------------- frame */
static void frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                         uint32_t format, uint32_t w, uint32_t h, uint32_t stride) {
    struct frame_state *fs = data;
    if (format != WL_SHM_FORMAT_XRGB8888 && format != WL_SHM_FORMAT_ARGB8888)
        return;                              /* возьмём другой buffer-эвент */
    if (!fs->buffer || fs->format != format || fs->w != w || fs->h != h || fs->stride != stride) {
        if (make_shm(fs, format, w, h, stride) < 0) {
            fs->failed = 1;
            return;
        }
    }
    zwlr_screencopy_frame_v1_copy(frame, fs->buffer);
}

static void frame_flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t flags) {
    (void)frame;
    struct frame_state *fs = data;
    fs->y_invert = !!(flags & 1);
}

static void frame_ready(void *data, struct zwlr_screencopy_frame_v1 *frame,
                        uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec) {
    (void)sec_hi; (void)sec_lo; (void)nsec;
    struct frame_state *fs = data;
    fs->done = 1;
    zwlr_screencopy_frame_v1_destroy(frame);
    fs->frame = NULL;
}

static void frame_failed(void *data, struct zwlr_screencopy_frame_v1 *frame) {
    struct frame_state *fs = data;
    fs->failed = 1;
    zwlr_screencopy_frame_v1_destroy(frame);
    fs->frame = NULL;
}

static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
    .buffer = frame_buffer,
    .flags = frame_flags,
    .ready = frame_ready,
    .failed = frame_failed,
};

/* ---------------------------------------------------------------- emit */
static uint8_t *g_out;
static size_t g_out_cap;

static int emit_frame(struct frame_state *fs, int target_w) {
    uint32_t srcw = fs->w, srch = fs->h;
    if (!srcw || !srch) return -1;
    uint32_t dstw = srcw;
    if (target_w > 0 && (uint32_t)target_w < srcw) dstw = (uint32_t)target_w;
    uint32_t dsth = (uint32_t)(((uint64_t)srch * dstw + srcw / 2) / srcw);
    if (!dsth) dsth = 1;
    size_t need = (size_t)dstw * dsth * 3;
    if (need > g_out_cap) {
        uint8_t *p = realloc(g_out, need);
        if (!p) return -1;
        g_out = p;
        g_out_cap = need;
    }

    uint8_t *dst = g_out;
    for (uint32_t dy = 0; dy < dsth; dy++) {
        uint32_t sy0 = (uint32_t)((uint64_t)dy * srch / dsth);
        uint32_t sy1 = (uint32_t)((uint64_t)(dy + 1) * srch / dsth);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > srch) sy1 = srch;
        for (uint32_t dx = 0; dx < dstw; dx++) {
            uint32_t sx0 = (uint32_t)((uint64_t)dx * srcw / dstw);
            uint32_t sx1 = (uint32_t)((uint64_t)(dx + 1) * srcw / dstw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > srcw) sx1 = srcw;
            uint32_t sr = 0, sg = 0, sb = 0, n = 0;
            for (uint32_t sy = sy0; sy < sy1; sy++) {
                uint32_t yy = fs->y_invert ? (srch - 1 - sy) : sy;
                const uint8_t *row = (const uint8_t *)fs->data + (size_t)yy * fs->stride;
                for (uint32_t sx = sx0; sx < sx1; sx++) {
                    const uint8_t *p = row + (size_t)sx * 4;
                    sb += p[0];
                    sg += p[1];
                    sr += p[2];
                    n++;
                }
            }
            if (!n) n = 1;
            *dst++ = (uint8_t)(sr / n);
            *dst++ = (uint8_t)(sg / n);
            *dst++ = (uint8_t)(sb / n);
        }
    }

    uint8_t hdr[6] = {'S', 'C',
                      (uint8_t)(dstw & 0xFF), (uint8_t)(dstw >> 8),
                      (uint8_t)(dsth & 0xFF), (uint8_t)(dsth >> 8)};
    if (write_all(STDOUT_FILENO, hdr, sizeof hdr) < 0) return -1;
    if (write_all(STDOUT_FILENO, g_out, need) < 0) return -1;
    return 0;
}

/* ---------------------------------------------------------------- main */
static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s [-o OUTPUT] [-w WIDTH] [-r FPS]\n"
            "  -o  имя выхода (DP-3); без него — самый большой\n"
            "  -w  целевая ширина кадра (по умолчанию 480)\n"
            "  -r  предел кадров в секунду (0 — без предела)\n", argv0);
}

int main(int argc, char **argv) {
    const char *want = NULL;
    int target_w = 480;
    double max_fps = 30.0;
    int opt;
    while ((opt = getopt(argc, argv, "o:w:r:h")) != -1) {
        switch (opt) {
        case 'o': want = optarg; break;
        case 'w': target_w = atoi(optarg); break;
        case 'r': max_fps = atof(optarg); break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    if (target_w < 16) target_w = 16;
    if (max_fps < 0) max_fps = 0;

    struct ctx c = {0};
    c.display = wl_display_connect(NULL);
    if (!c.display) {
        fprintf(stderr, "screencap: нет соединения с Wayland ($WAYLAND_DISPLAY)\n");
        return 3;
    }
    c.registry = wl_display_get_registry(c.display);
    wl_registry_add_listener(c.registry, &registry_listener, &c);
    wl_display_roundtrip(c.display);          /* globals */
    if (!c.scm || !c.shm || !c.compositor) {
        fprintf(stderr, "screencap: композитор не даёт wlr-screencopy\n");
        return 3;
    }

    /* Имена выходов появляются во втором roundtrip. */
    struct zxdg_output_manager_v1 *mgr = c.xdg_mgr;
    for (struct output_info *o = c.outputs; o; o = o->next) {
        if (mgr) {
            o->xdg = zxdg_output_manager_v1_get_xdg_output(mgr, o->wl);
            zxdg_output_v1_add_listener(o->xdg, &xdg_listener, o);
        }
    }
    wl_display_roundtrip(c.display);

    struct output_info *chosen = NULL;
    if (want) {
        for (struct output_info *o = c.outputs; o; o = o->next)
            if (o->have_name && !strcmp(o->name, want)) { chosen = o; break; }
        if (!chosen)
            fprintf(stderr, "screencap: выход %s не найден, беру самый большой\n", want);
    }
    if (!chosen) {
        long best = -1;
        for (struct output_info *o = c.outputs; o; o = o->next) {
            int w = o->lw ? o->lw : o->w;
            int h = o->lh ? o->lh : o->h;
            long area = (long)w * h;
            if (area > best) { best = area; chosen = o; }
        }
    }
    if (!chosen) {
        fprintf(stderr, "screencap: нет включённых выходов\n");
        return 3;
    }

    struct frame_state fs = {.ctx = &c, .fd = -1};
    double next = now_s();
    const double period = max_fps > 0 ? 1.0 / max_fps : 0.0;

    for (;;) {
        fs.frame = zwlr_screencopy_manager_v1_capture_output(c.scm, 0, chosen->wl);
        if (!fs.frame) return 4;
        zwlr_screencopy_frame_v1_add_listener(fs.frame, &frame_listener, &fs);
        fs.done = fs.failed = 0;
        if (wl_display_flush(c.display) < 0) return 4;

        struct pollfd pfd = {.fd = wl_display_get_fd(c.display), .events = POLLIN};
        while (!fs.done && !fs.failed) {
            wl_display_dispatch_pending(c.display);
            if (wl_display_flush(c.display) < 0) return 4;
            int pr = poll(&pfd, 1, 3000);
            if (pr < 0) {
                if (errno == EINTR) continue;
                return 4;
            }
            if (pr == 0) {
                fprintf(stderr, "screencap: композитор не отдал кадр за 3 с\n");
                return 5;
            }
            if (pfd.revents & POLLIN) {
                if (wl_display_dispatch(c.display) < 0) return 4;
            } else if (pfd.revents & (POLLERR | POLLHUP)) {
                return 4;
            }
        }
        if (fs.failed) {
            fprintf(stderr, "screencap: кадр не скопирован\n");
            return 5;
        }
        if (emit_frame(&fs, target_w) < 0) return 0;   /* агент закрыл pipe */

        if (period > 0) {
            next += period;
            double t = now_s();
            if (next > t) {
                struct timespec ts;
                double d = next - t;
                ts.tv_sec = (time_t)d;
                ts.tv_nsec = (long)((d - (double)ts.tv_sec) * 1e9);
                nanosleep(&ts, NULL);
            } else if (t - next > 1.0) {
                next = t;                              /* не копим долг */
            }
        }
    }
}
