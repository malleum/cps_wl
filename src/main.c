#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include <wayland-client.h>
#include <cairo/cairo.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define OVERLAY_W   80
#define OVERLAY_H   28
#define MAX_CLICKS  512
#define MAX_DEVS    32
#define MAX_OUTPUTS 16
#define UPDATE_MS   50
#define CPS_WINDOW_MS 300
#define DECAY_RATE  0.85  /* multiplier per update tick when raw < display */

static volatile sig_atomic_t running = 1;

static void on_signal(int sig) {
    (void)sig;
    running = 0;
}

struct output_info {
    struct wl_output *output;
    int32_t width, height;
    int32_t refresh; /* mHz */
};

struct state {
    /* wayland */
    struct wl_display            *display;
    struct wl_compositor         *compositor;
    struct wl_shm                *shm;
    struct zwlr_layer_shell_v1   *layer_shell;
    struct wl_surface            *surface;
    struct zwlr_layer_surface_v1 *layer_surface;

    /* outputs */
    struct output_info outputs[MAX_OUTPUTS];
    int n_outputs;

    /* buffer */
    struct wl_buffer *buffer;
    void             *shm_data;
    int               width, height;
    bool              configured;

    /* input */
    int input_fds[MAX_DEVS];
    int n_inputs;

    /* cps tracking — ring buffer of click timestamps (ms) */
    int64_t clicks[MAX_CLICKS];
    int     click_idx;

    /* smoothed display value */
    double display_cps;
};

/* ------------------------------------------------------------------ */
/*  Helpers                                                           */
/* ------------------------------------------------------------------ */

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void record_click(struct state *s) {
    s->clicks[s->click_idx] = now_ms();
    s->click_idx = (s->click_idx + 1) % MAX_CLICKS;
}

static int calc_cps(struct state *s) {
    int64_t cutoff = now_ms() - CPS_WINDOW_MS;
    int n = 0;
    for (int i = 0; i < MAX_CLICKS; i++)
        if (s->clicks[i] > cutoff)
            n++;
    /* 1 click in window → report 1, not 1/0.3 ≈ 3 */
    if (n <= 1) return n;
    return (int)(n / (CPS_WINDOW_MS / 1000.0) + 0.5);
}

static void cps_color(int cps, double *r, double *g, double *b) {
    if (cps <= 1) {
        /* black */
        *r = *g = *b = 0;
    } else if (cps <= 10) {
        /* black → red */
        double t = (cps - 1) / 9.0;
        *r = t; *g = 0; *b = 0;
    } else if (cps <= 20) {
        /* red */
        *r = 1; *g = 0; *b = 0;
    } else if (cps <= 30) {
        /* red → green */
        double t = (cps - 20) / 10.0;
        *r = 1.0 - t; *g = t; *b = 0;
    } else {
        /* green */
        *r = 0; *g = 1; *b = 0;
    }
}

/* ------------------------------------------------------------------ */
/*  SHM buffer                                                        */
/* ------------------------------------------------------------------ */

static struct wl_buffer *make_buffer(struct state *s) {
    int stride = s->width * 4;
    int size   = stride * s->height;

    int fd = memfd_create("cps-overlay", 0);
    if (fd < 0) { perror("memfd_create"); return NULL; }
    if (ftruncate(fd, size) < 0) { perror("ftruncate"); close(fd); return NULL; }

    s->shm_data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (s->shm_data == MAP_FAILED) { perror("mmap"); close(fd); return NULL; }

    struct wl_shm_pool *pool = wl_shm_create_pool(s->shm, fd, size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, s->width, s->height, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

/* ------------------------------------------------------------------ */
/*  Rendering                                                         */
/* ------------------------------------------------------------------ */

static void render(struct state *s) {
    if (!s->configured) return;

    int raw = calc_cps(s);

    /* snap up instantly, decay down smoothly */
    if (raw >= s->display_cps)
        s->display_cps = raw;
    else
        s->display_cps *= DECAY_RATE;

    /* cut off near zero */
    if (s->display_cps < 0.5) s->display_cps = 0;

    int cps = (int)(s->display_cps + 0.5);

    cairo_surface_t *cs = cairo_image_surface_create_for_data(
        s->shm_data, CAIRO_FORMAT_ARGB32,
        s->width, s->height, s->width * 4);
    cairo_t *cr = cairo_create(cs);

    /* clear to fully transparent */
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);

    if (cps > 0) {
        double r, g, b;
        cps_color(cps, &r, &g, &b);

        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        cairo_select_font_face(cr, "monospace",
            CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 18);

        char text[16];
        snprintf(text, sizeof(text), "%d", cps);

        /* white outline so text is readable on any background */
        cairo_set_source_rgba(cr, 1, 1, 1, 0.9);
        for (int dx = -1; dx <= 1; dx++)
            for (int dy = -1; dy <= 1; dy++) {
                if (!dx && !dy) continue;
                cairo_move_to(cr, 6 + dx, 20 + dy);
                cairo_show_text(cr, text);
            }

        /* colored text */
        cairo_set_source_rgb(cr, r, g, b);
        cairo_move_to(cr, 6, 20);
        cairo_show_text(cr, text);
    }

    cairo_destroy(cr);
    cairo_surface_destroy(cs);

    wl_surface_attach(s->surface, s->buffer, 0, 0);
    wl_surface_damage_buffer(s->surface, 0, 0, s->width, s->height);
    wl_surface_commit(s->surface);
}

/* ------------------------------------------------------------------ */
/*  Layer-surface callbacks                                           */
/* ------------------------------------------------------------------ */

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                          uint32_t serial, uint32_t w, uint32_t h) {
    (void)w; (void)h;
    struct state *s = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    if (!s->configured) {
        s->configured = true;
        s->buffer = make_buffer(s);
        render(s);
    }
}

static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)data; (void)ls;
    running = 0;
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
    .configure = ls_configure,
    .closed    = ls_closed,
};

/* ------------------------------------------------------------------ */
/*  Output tracking                                                   */
/* ------------------------------------------------------------------ */

static void output_geometry(void *data, struct wl_output *out,
                            int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t subpixel, const char *make,
                            const char *model, int32_t transform) {
    (void)data; (void)out; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *out,
                        uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)out;
    struct output_info *info = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        info->width   = w;
        info->height  = h;
        info->refresh = refresh;
    }
}

static void output_done(void *data, struct wl_output *out) {
    (void)data; (void)out;
}

static void output_scale(void *data, struct wl_output *out, int32_t factor) {
    (void)data; (void)out; (void)factor;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode     = output_mode,
    .done     = output_done,
    .scale    = output_scale,
};

static struct wl_output *pick_best_output(struct state *s) {
    int best = -1;
    int64_t best_pixels = 0;
    int32_t best_refresh = 0;

    for (int i = 0; i < s->n_outputs; i++) {
        int64_t pixels = (int64_t)s->outputs[i].width * s->outputs[i].height;
        if (pixels > best_pixels ||
            (pixels == best_pixels && s->outputs[i].refresh > best_refresh)) {
            best = i;
            best_pixels  = pixels;
            best_refresh = s->outputs[i].refresh;
        }
    }

    if (best >= 0) {
        fprintf(stderr, "cps-overlay: using output %d (%dx%d @ %d mHz)\n",
                best, s->outputs[best].width, s->outputs[best].height,
                s->outputs[best].refresh);
        return s->outputs[best].output;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Registry                                                          */
/* ------------------------------------------------------------------ */

static void reg_global(void *data, struct wl_registry *reg,
                       uint32_t name, const char *iface, uint32_t ver) {
    (void)ver;
    struct state *s = data;
    if (!strcmp(iface, wl_compositor_interface.name))
        s->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        s->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name))
        s->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
    else if (!strcmp(iface, wl_output_interface.name) && s->n_outputs < MAX_OUTPUTS) {
        struct output_info *info = &s->outputs[s->n_outputs++];
        info->output = wl_registry_bind(reg, name, &wl_output_interface, 2);
        wl_output_add_listener(info->output, &output_listener, info);
    }
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = {
    .global        = reg_global,
    .global_remove = reg_remove,
};

/* ------------------------------------------------------------------ */
/*  Input-device scanning                                             */
/* ------------------------------------------------------------------ */

static int open_mice(int *fds, int max) {
    int n = 0;
    DIR *d = opendir("/dev/input");
    if (!d) return 0;

    struct dirent *e;
    while ((e = readdir(d)) && n < max) {
        if (strncmp(e->d_name, "event", 5)) continue;

        char path[280];
        snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);

        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        unsigned long evbits[1 + EV_MAX / (8 * sizeof(long))] = {0};
        unsigned long keybits[1 + KEY_MAX / (8 * sizeof(long))] = {0};

        ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits);

        /* must support EV_KEY */
        if (!(evbits[EV_KEY / (8 * sizeof(long))]
              & (1UL << (EV_KEY % (8 * sizeof(long)))))) {
            close(fd);
            continue;
        }

        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);

        /* must have BTN_RIGHT */
        if (keybits[BTN_RIGHT / (8 * sizeof(long))]
            & (1UL << (BTN_RIGHT % (8 * sizeof(long))))) {
            fds[n++] = fd;
            fprintf(stderr, "cps-overlay: monitoring %s\n", path);
        } else {
            close(fd);
        }
    }

    closedir(d);
    return n;
}

/* ------------------------------------------------------------------ */
/*  Main                                                              */
/* ------------------------------------------------------------------ */

int main(void) {
    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    struct state s = {0};
    s.width  = OVERLAY_W;
    s.height = OVERLAY_H;

    /* --- open input devices --- */
    s.n_inputs = open_mice(s.input_fds, MAX_DEVS);
    if (!s.n_inputs) {
        fprintf(stderr,
            "No mouse devices found.\n"
            "Ensure read access to /dev/input/event* "
            "(add user to 'input' group).\n");
        return 1;
    }

    /* --- connect to wayland --- */
    s.display = wl_display_connect(NULL);
    if (!s.display) {
        fprintf(stderr, "Cannot connect to Wayland display.\n");
        return 1;
    }

    struct wl_registry *reg = wl_display_get_registry(s.display);
    wl_registry_add_listener(reg, &reg_listener, &s);
    wl_display_roundtrip(s.display);
    /* second roundtrip to receive wl_output mode/done events */
    wl_display_roundtrip(s.display);

    if (!s.compositor || !s.shm || !s.layer_shell) {
        fprintf(stderr, "Missing required Wayland interfaces.");
        if (!s.layer_shell)
            fprintf(stderr,
                " Compositor lacks wlr-layer-shell"
                " (need Sway, Hyprland, or similar).");
        fprintf(stderr, "\n");
        return 1;
    }

    struct wl_output *target = pick_best_output(&s);

    /* --- create overlay surface --- */
    s.surface = wl_compositor_create_surface(s.compositor);
    s.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        s.layer_shell, s.surface, target,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "cps-counter");

    zwlr_layer_surface_v1_set_size(s.layer_surface, s.width, s.height);
    zwlr_layer_surface_v1_set_anchor(s.layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_margin(s.layer_surface, 10, 10, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(s.layer_surface, -1);
    zwlr_layer_surface_v1_add_listener(s.layer_surface, &ls_listener, &s);

    wl_surface_commit(s.surface);
    wl_display_roundtrip(s.display);

    /* --- timer for periodic redraws --- */
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec its = {
        .it_interval = { .tv_nsec = UPDATE_MS * 1000000L },
        .it_value    = { .tv_nsec = UPDATE_MS * 1000000L },
    };
    timerfd_settime(tfd, 0, &its, NULL);

    /* --- epoll setup --- */
    int efd = epoll_create1(0);
    struct epoll_event ev;
    int wlfd = wl_display_get_fd(s.display);

    ev.events = EPOLLIN; ev.data.fd = wlfd;
    epoll_ctl(efd, EPOLL_CTL_ADD, wlfd, &ev);

    ev.events = EPOLLIN; ev.data.fd = tfd;
    epoll_ctl(efd, EPOLL_CTL_ADD, tfd, &ev);

    for (int i = 0; i < s.n_inputs; i++) {
        ev.events = EPOLLIN; ev.data.fd = s.input_fds[i];
        epoll_ctl(efd, EPOLL_CTL_ADD, s.input_fds[i], &ev);
    }

    /* --- main loop --- */
    struct epoll_event evs[64];

    while (running) {
        while (wl_display_prepare_read(s.display) != 0)
            wl_display_dispatch_pending(s.display);
        wl_display_flush(s.display);

        int n = epoll_wait(efd, evs, 64, -1);
        if (n < 0) {
            wl_display_cancel_read(s.display);
            if (errno == EINTR) continue;
            break;
        }

        bool wl_readable = false;
        bool need_render  = false;

        for (int i = 0; i < n; i++) {
            if (evs[i].data.fd == wlfd) {
                wl_readable = true;
            } else if (evs[i].data.fd == tfd) {
                uint64_t exp;
                if (read(tfd, &exp, sizeof(exp)) < 0) {;}
                need_render = true;
            } else {
                /* input device */
                struct input_event ie;
                while (read(evs[i].data.fd, &ie, sizeof(ie)) == (ssize_t)sizeof(ie))
                    if (ie.type == EV_KEY && ie.code == BTN_RIGHT && ie.value == 1)
                        record_click(&s);
            }
        }

        if (wl_readable)
            wl_display_read_events(s.display);
        else
            wl_display_cancel_read(s.display);

        wl_display_dispatch_pending(s.display);

        if (need_render)
            render(&s);
    }

    /* --- cleanup --- */
    zwlr_layer_surface_v1_destroy(s.layer_surface);
    wl_surface_destroy(s.surface);
    if (s.buffer) wl_buffer_destroy(s.buffer);
    close(tfd);
    close(efd);
    for (int i = 0; i < s.n_inputs; i++)
        close(s.input_fds[i]);
    for (int i = 0; i < s.n_outputs; i++)
        wl_output_destroy(s.outputs[i].output);
    wl_display_disconnect(s.display);

    return 0;
}
