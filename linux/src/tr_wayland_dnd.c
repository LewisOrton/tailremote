#include "tr_wayland_dnd.h"
#include "tr_json.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

enum {
    TR_DND_BTN_LEFT            = 0x110,
    TR_DND_MAX_OUTPUTS         = 16,
    TR_DND_OVERLAY_SIZE        = 8,
    TR_DND_TOTAL_TIMEOUT_MS    = 1500,
    TR_DND_CONFIG_TIMEOUT_MS   = 300,
    TR_DND_ENTER_TIMEOUT_MS    = 200,
    TR_DND_PRESS_TIMEOUT_MS    = 300,
    TR_DND_HOVER_SETTLE_MS     = 120,
    TR_DND_SEND_TIMEOUT_MS     = 250,
    TR_DND_PENDING_REAPER_MS   = 10000,
    TR_DND_HYPR_TIMEOUT_MS     = 400,
    TR_DND_HYPR_MAX_JSON       = 512 * 1024,
};

static pthread_mutex_t g_dnd_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

typedef struct {
    struct wl_output *output;
    uint32_t global_name;
    char name[64];
    int mode_w;
    int mode_h;
    int scale;
    int transform;
} dnd_output_t;

typedef struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_data_device_manager *ddm;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zwlr_virtual_pointer_manager_v1 *vptr_mgr;
    uint32_t vptr_mgr_ver;

    dnd_output_t outputs[TR_DND_MAX_OUTPUTS];
    size_t output_count;

    struct wl_pointer *pointer;
    struct wl_data_device *data_device;
    struct zwlr_virtual_pointer_v1 *vptr;

    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wl_buffer *buffer;
    struct wl_data_source *data_source;

    char *uri_list;
    size_t uri_len;

    bool configured;
    bool entered;
    bool drag_started;
    bool send_ok;
    bool dropped;
    bool finished;
    bool cancelled;
    bool done;
} dnd_ctx_t;

/* ---------- Hyprland Monitor Geometry Helper ---------- */

typedef struct {
    char name[64];
    int logical_w;
    int logical_h;
} hypr_mon_geom_t;

static char *run_hyprctl_monitors(void) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return NULL;
    }
    (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        (void)dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        char *argv[] = { "hyprctl", "-j", "monitors", NULL };
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pipefd[1]);
    int fl = fcntl(pipefd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pipefd[0], F_SETFL, fl | O_NONBLOCK);

    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        close(pipefd[0]);
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return NULL;
    }

    const uint64_t deadline = monotonic_ms() + TR_DND_HYPR_TIMEOUT_MS;
    bool ok = true;
    for (;;) {
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            ok = false;
            break;
        }
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (pr == 0) {
            ok = false;
            break;
        }
        if (pfd.revents & (POLLIN | POLLHUP)) {
            char tmp[2048];
            ssize_t n = read(pipefd[0], tmp, sizeof(tmp));
            if (n > 0) {
                if (len + (size_t)n >= TR_DND_HYPR_MAX_JSON) {
                    ok = false;
                    break;
                }
                if (len + (size_t)n + 1 > cap) {
                    size_t ncap = (len + (size_t)n + 1) * 2;
                    char *nb = (char *)realloc(buf, ncap);
                    if (!nb) {
                        ok = false;
                        break;
                    }
                    buf = nb;
                    cap = ncap;
                }
                memcpy(buf + len, tmp, (size_t)n);
                len += (size_t)n;
            } else if (n == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                ok = false;
                break;
            }
        } else if (pfd.revents & (POLLERR | POLLNVAL)) {
            ok = false;
            break;
        }
    }
    close(pipefd[0]);

    int status = 0;
    if (!ok) {
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        free(buf);
        return NULL;
    }
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0 && errno != EINTR) {
            ok = false;
            break;
        }
        if (monotonic_ms() >= deadline) {
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            ok = false;
            break;
        }
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 5 * 1000 * 1000 };
        nanosleep(&nap, NULL);
    }

    if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(buf);
        return NULL;
    }
    buf[len] = '\0';
    return buf;
}

static bool query_hypr_monitor(const char *display_id, hypr_mon_geom_t *out) {
    char *json = run_hyprctl_monitors();
    if (!json) return false;

    tr_jv_t *root = tr_json_parse(json, strlen(json));
    free(json);
    if (!tr_jv_is_arr(root)) {
        tr_json_free(root);
        return false;
    }

    const tr_jv_t *first = NULL;
    const tr_jv_t *focused = NULL;
    const tr_jv_t *matched = NULL;

    size_t n = tr_jv_len(root);
    for (size_t i = 0; i < n; ++i) {
        const tr_jv_t *m = tr_jv_at(root, i);
        if (!tr_jv_is_obj(m)) continue;
        if (!first) first = m;
        if (!focused && tr_jv_bool(tr_jv_get(m, "focused"), false)) {
            focused = m;
        }
        if (display_id && display_id[0]) {
            const char *mname = tr_jv_str(tr_jv_get(m, "name"), "");
            int64_t mid = tr_jv_i64(tr_jv_get(m, "id"), -1);
            char id_str[32];
            snprintf(id_str, sizeof(id_str), "%lld", (long long)mid);
            if (strcmp(mname, display_id) == 0 || strcmp(id_str, display_id) == 0) {
                matched = m;
                break;
            }
        }
    }

    const tr_jv_t *pick = matched ? matched : (focused ? focused : first);
    if (!pick) {
        tr_json_free(root);
        return false;
    }

    const char *name = tr_jv_str(tr_jv_get(pick, "name"), "");
    int w = (int)tr_jv_i64(tr_jv_get(pick, "width"), 0);
    int h = (int)tr_jv_i64(tr_jv_get(pick, "height"), 0);
    double scale = tr_jv_num(tr_jv_get(pick, "scale"), 1.0);
    int transform = (int)tr_jv_i64(tr_jv_get(pick, "transform"), 0);
    if (scale <= 0.05) scale = 1.0;

    bool rotated = (transform & 1) != 0;
    int lw = (int)llround((double)(rotated ? h : w) / scale);
    int lh = (int)llround((double)(rotated ? w : h) / scale);
    snprintf(out->name, sizeof(out->name), "%s", name);
    out->logical_w = lw;
    out->logical_h = lh;

    tr_json_free(root);
    return lw > 0 && lh > 0;
}

/* ---------- Wayland Listeners ---------- */

static void ds_target(void *data, struct wl_data_source *src, const char *mime_type) {
    (void)data;
    (void)src;
    (void)mime_type;
}

static void ds_send(void *data, struct wl_data_source *src, const char *mime_type, int32_t fd) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    (void)src;
    (void)mime_type;
    if (fd < 0) return;

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    const uint64_t deadline = monotonic_ms() + TR_DND_SEND_TIMEOUT_MS;
    size_t off = 0;
    while (off < ctx->uri_len) {
        ssize_t w = write(fd, ctx->uri_list + off, ctx->uri_len - off);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = monotonic_ms();
            if (now >= deadline) break;
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, (int)(deadline - now));
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
            continue;
        }
        break;
    }
    close(fd);
    if (off == ctx->uri_len) {
        ctx->send_ok = true;
    } else {
        ctx->send_ok = false;
    }
}

static void ds_cancelled(void *data, struct wl_data_source *src) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    (void)src;
    ctx->cancelled = true;
    ctx->done = true;
}

static void ds_dnd_drop_performed(void *data, struct wl_data_source *src) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    (void)src;
    ctx->dropped = true;
}

static void ds_dnd_finished(void *data, struct wl_data_source *src) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    (void)src;
    ctx->finished = true;
    ctx->done = true;
}

static void ds_action(void *data, struct wl_data_source *src, uint32_t dnd_action) {
    (void)data;
    (void)src;
    (void)dnd_action;
}

static const struct wl_data_source_listener g_ds_listener = {
    .target             = ds_target,
    .send               = ds_send,
    .cancelled          = ds_cancelled,
    .dnd_drop_performed = ds_dnd_drop_performed,
    .dnd_finished       = ds_dnd_finished,
    .action             = ds_action,
};

static void dd_data_offer(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)data;
    (void)dd;
    if (offer) {
        wl_data_offer_destroy(offer);
    }
}

static void dd_enter(void *data, struct wl_data_device *dd, uint32_t serial,
                     struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
                     struct wl_data_offer *offer) {
    (void)data; (void)dd; (void)serial; (void)surface; (void)x; (void)y; (void)offer;
}

static void dd_leave(void *data, struct wl_data_device *dd) {
    (void)data; (void)dd;
}

static void dd_motion(void *data, struct wl_data_device *dd, uint32_t time,
                      wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)dd; (void)time; (void)x; (void)y;
}

static void dd_drop(void *data, struct wl_data_device *dd) {
    (void)data; (void)dd;
}

static void dd_selection(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)data; (void)dd; (void)offer;
}

static const struct wl_data_device_listener g_dd_listener = {
    .data_offer = dd_data_offer,
    .enter      = dd_enter,
    .leave      = dd_leave,
    .motion     = dd_motion,
    .drop       = dd_drop,
    .selection  = dd_selection,
};

static void ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                      struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    (void)ptr; (void)serial; (void)surface; (void)sx; (void)sy;
    ctx->entered = true;
}

static void ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                      struct wl_surface *surface) {
    (void)data; (void)ptr; (void)serial; (void)surface;
}

static void ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                       wl_fixed_t sx, wl_fixed_t sy) {
    (void)data; (void)ptr; (void)time; (void)sx; (void)sy;
}

static void ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                       uint32_t time, uint32_t button, uint32_t state) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    (void)ptr;
    (void)time;
    if (button == TR_DND_BTN_LEFT &&
        state == WL_POINTER_BUTTON_STATE_PRESSED &&
        !ctx->drag_started) {
        ctx->drag_started = true;
        ctx->data_source = wl_data_device_manager_create_data_source(ctx->ddm);
        if (!ctx->data_source) {
            ctx->done = true;
            return;
        }
        wl_data_source_add_listener(ctx->data_source, &g_ds_listener, ctx);
        wl_data_source_offer(ctx->data_source, "text/uri-list");
        wl_data_source_set_actions(ctx->data_source,
            WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
            WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
        wl_data_device_start_drag(ctx->data_device, ctx->data_source,
                                  ctx->surface, NULL, serial);

        struct wl_region *empty = wl_compositor_create_region(ctx->compositor);
        if (empty) {
            wl_surface_set_input_region(ctx->surface, empty);
            wl_region_destroy(empty);
        }
        wl_surface_commit(ctx->surface);
        wl_display_flush(ctx->display);
    }
}

static void ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                     uint32_t axis, wl_fixed_t val) {
    (void)data; (void)ptr; (void)time; (void)axis; (void)val;
}
static void ptr_frame(void *data, struct wl_pointer *ptr) { (void)data; (void)ptr; }
static void ptr_axis_source(void *data, struct wl_pointer *ptr, uint32_t s) { (void)data; (void)ptr; (void)s; }
static void ptr_axis_stop(void *data, struct wl_pointer *ptr, uint32_t t, uint32_t a) { (void)data; (void)ptr; (void)t; (void)a; }
static void ptr_axis_discrete(void *data, struct wl_pointer *ptr, uint32_t a, int32_t d) { (void)data; (void)ptr; (void)a; (void)d; }

static const struct wl_pointer_listener g_ptr_listener = {
    .enter         = ptr_enter,
    .leave         = ptr_leave,
    .motion        = ptr_motion,
    .button        = ptr_button,
    .axis          = ptr_axis,
    .frame         = ptr_frame,
    .axis_source   = ptr_axis_source,
    .axis_stop     = ptr_axis_stop,
    .axis_discrete = ptr_axis_discrete,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ctx->pointer) {
        ctx->pointer = wl_seat_get_pointer(seat);
        if (ctx->pointer) {
            wl_pointer_add_listener(ctx->pointer, &g_ptr_listener, ctx);
        }
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener g_seat_listener = {
    .capabilities = seat_caps,
    .name         = seat_name,
};

static void out_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                         int32_t pw, int32_t ph, int32_t subpixel,
                         const char *make, const char *model, int32_t transform) {
    dnd_output_t *o = (dnd_output_t *)data;
    (void)output; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model;
    o->transform = transform;
}

static void out_mode(void *data, struct wl_output *output, uint32_t flags,
                     int32_t w, int32_t h, int32_t refresh) {
    dnd_output_t *o = (dnd_output_t *)data;
    (void)output; (void)refresh;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        o->mode_w = w;
        o->mode_h = h;
    }
}

static void out_done(void *data, struct wl_output *output) { (void)data; (void)output; }

static void out_scale(void *data, struct wl_output *output, int32_t factor) {
    dnd_output_t *o = (dnd_output_t *)data;
    (void)output;
    if (factor > 0) o->scale = factor;
}

static void out_name(void *data, struct wl_output *output, const char *name) {
    dnd_output_t *o = (dnd_output_t *)data;
    (void)output;
    if (name) snprintf(o->name, sizeof(o->name), "%s", name);
}

static void out_description(void *data, struct wl_output *output, const char *desc) {
    (void)data; (void)output; (void)desc;
}

static const struct wl_output_listener g_out_listener = {
    .geometry    = out_geometry,
    .mode        = out_mode,
    .done        = out_done,
    .scale       = out_scale,
    .name        = out_name,
    .description = out_description,
};

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                         uint32_t serial, uint32_t w, uint32_t h) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    (void)w; (void)h;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    wl_surface_attach(ctx->surface, ctx->buffer, 0, 0);
    wl_surface_damage_buffer(ctx->surface, 0, 0, TR_DND_OVERLAY_SIZE, TR_DND_OVERLAY_SIZE);
    wl_surface_commit(ctx->surface);
    ctx->configured = true;
}

static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    (void)ls;
    ctx->done = true;
}

static const struct zwlr_layer_surface_v1_listener g_ls_listener = {
    .configure = ls_configure,
    .closed    = ls_closed,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        ctx->compositor = (struct wl_compositor *)wl_registry_bind(
            reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        ctx->shm = (struct wl_shm *)wl_registry_bind(
            reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        ctx->seat = (struct wl_seat *)wl_registry_bind(
            reg, name, &wl_seat_interface, ver < 5 ? ver : 5);
        if (ctx->seat) {
            wl_seat_add_listener(ctx->seat, &g_seat_listener, ctx);
        }
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        ctx->ddm = (struct wl_data_device_manager *)wl_registry_bind(
            reg, name, &wl_data_device_manager_interface, ver < 3 ? ver : 3);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        ctx->layer_shell = (struct zwlr_layer_shell_v1 *)wl_registry_bind(
            reg, name, &zwlr_layer_shell_v1_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
        uint32_t bind_ver = ver < 2 ? ver : 2;
        ctx->vptr_mgr = (struct zwlr_virtual_pointer_manager_v1 *)wl_registry_bind(
            reg, name, &zwlr_virtual_pointer_manager_v1_interface, bind_ver);
        ctx->vptr_mgr_ver = bind_ver;
    } else if (strcmp(iface, wl_output_interface.name) == 0 &&
               ctx->output_count < TR_DND_MAX_OUTPUTS) {
        uint32_t bind_ver = ver < 4 ? ver : 4;
        dnd_output_t *o = &ctx->outputs[ctx->output_count];
        memset(o, 0, sizeof(*o));
        o->scale = 1;
        o->global_name = name;
        o->output = (struct wl_output *)wl_registry_bind(
            reg, name, &wl_output_interface, bind_ver);
        if (o->output) {
            wl_output_add_listener(o->output, &g_out_listener, o);
            ctx->output_count++;
        }
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener g_reg_listener = {
    .global        = reg_global,
    .global_remove = reg_global_remove,
};

static struct wl_buffer *create_transparent_shm_buffer(struct wl_shm *shm, int w, int h) {
    int stride = w * 4;
    int size = stride * h;
    int fd = memfd_create("tailremote-dnd", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, size) != 0) {
        close(fd);
        return NULL;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    close(fd);
    if (!pool) return NULL;
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    return buf;
}

static bool dispatch_until(dnd_ctx_t *ctx, uint64_t deadline, bool *stop_flag) {
    int fd = wl_display_get_fd(ctx->display);
    for (;;) {
        if (wl_display_dispatch_pending(ctx->display) < 0) return false;
        if (ctx->done || (stop_flag && *stop_flag)) return true;
        if (wl_display_flush(ctx->display) < 0 && errno != EAGAIN) return false;

        uint64_t now = monotonic_ms();
        if (now >= deadline) return true;

        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) return true;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
        if (pfd.revents & POLLIN) {
            if (wl_display_dispatch(ctx->display) < 0) return false;
        }
    }
}

static void cleanup_interactive_resources(dnd_ctx_t *ctx, bool button_pressed) {
    if (!ctx) return;
    if (button_pressed && ctx->vptr && ctx->display) {
        zwlr_virtual_pointer_v1_button(ctx->vptr, (uint32_t)monotonic_ms(),
                                       TR_DND_BTN_LEFT,
                                       WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(ctx->vptr);
    }
    if (ctx->layer_surface) {
        zwlr_layer_surface_v1_destroy(ctx->layer_surface);
        ctx->layer_surface = NULL;
    }
    if (ctx->surface) {
        wl_surface_destroy(ctx->surface);
        ctx->surface = NULL;
    }
    if (ctx->buffer) {
        wl_buffer_destroy(ctx->buffer);
        ctx->buffer = NULL;
    }
    if (ctx->vptr) {
        zwlr_virtual_pointer_v1_destroy(ctx->vptr);
        ctx->vptr = NULL;
    }
    if (ctx->pointer) {
        wl_pointer_destroy(ctx->pointer);
        ctx->pointer = NULL;
    }
    if (ctx->display) {
        wl_display_flush(ctx->display);
    }
}

static void cleanup_all_resources(dnd_ctx_t *ctx, bool button_pressed) {
    if (!ctx) return;
    cleanup_interactive_resources(ctx, button_pressed);
    if (ctx->data_source) wl_data_source_destroy(ctx->data_source);
    if (ctx->data_device) wl_data_device_destroy(ctx->data_device);
    if (ctx->vptr_mgr) zwlr_virtual_pointer_manager_v1_destroy(ctx->vptr_mgr);
    if (ctx->layer_shell) zwlr_layer_shell_v1_destroy(ctx->layer_shell);
    if (ctx->ddm) wl_data_device_manager_destroy(ctx->ddm);
    if (ctx->seat) wl_seat_destroy(ctx->seat);
    if (ctx->shm) wl_shm_destroy(ctx->shm);
    if (ctx->compositor) wl_compositor_destroy(ctx->compositor);
    for (size_t i = 0; i < ctx->output_count; ++i) {
        if (ctx->outputs[i].output) wl_output_destroy(ctx->outputs[i].output);
    }
    if (ctx->registry) wl_registry_destroy(ctx->registry);
    if (ctx->display) wl_display_disconnect(ctx->display);
    free(ctx->uri_list);
    free(ctx);
}

static void *dnd_pending_reaper_thread(void *arg) {
    dnd_ctx_t *ctx = (dnd_ctx_t *)arg;
    dispatch_until(ctx, monotonic_ms() + TR_DND_PENDING_REAPER_MS, NULL);
    cleanup_all_resources(ctx, false);
    return NULL;
}

tr_wl_dnd_result_t tr_wayland_dnd_drop(double norm_x, double norm_y,
                                       const char *display_id,
                                       const char *uri_list, size_t uri_len) {
    if (!uri_list || uri_len == 0) {
        return TR_WL_DND_UNAVAILABLE;
    }
    if (!isfinite(norm_x)) norm_x = 0.5;
    if (!isfinite(norm_y)) norm_y = 0.5;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;

    dnd_ctx_t *ctx = (dnd_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        return TR_WL_DND_UNAVAILABLE;
    }
    ctx->uri_list = (char *)malloc(uri_len);
    if (!ctx->uri_list) {
        free(ctx);
        return TR_WL_DND_UNAVAILABLE;
    }
    memcpy(ctx->uri_list, uri_list, uri_len);
    ctx->uri_len = uri_len;

    pthread_mutex_lock(&g_dnd_mu);

    const uint64_t total_deadline = monotonic_ms() + TR_DND_TOTAL_TIMEOUT_MS;
    bool button_pressed = false;
    tr_wl_dnd_result_t result = TR_WL_DND_UNAVAILABLE;

    ctx->display = wl_display_connect(NULL);
    if (!ctx->display) {
        goto done;
    }
    ctx->registry = wl_display_get_registry(ctx->display);
    if (!ctx->registry) {
        goto done;
    }
    wl_registry_add_listener(ctx->registry, &g_reg_listener, ctx);
    if (wl_display_roundtrip(ctx->display) < 0 ||
        wl_display_roundtrip(ctx->display) < 0) {
        goto done;
    }

    if (!ctx->compositor || !ctx->shm || !ctx->seat || !ctx->ddm ||
        !ctx->layer_shell || !ctx->vptr_mgr || !ctx->pointer) {
        goto done;
    }

    /* Resolve target monitor logical size and matching wl_output */
    struct wl_output *target_output = NULL;
    int logical_w = 0;
    int logical_h = 0;

    hypr_mon_geom_t hmon;
    memset(&hmon, 0, sizeof(hmon));
    if (query_hypr_monitor(display_id, &hmon)) {
        logical_w = hmon.logical_w;
        logical_h = hmon.logical_h;
        for (size_t i = 0; i < ctx->output_count; ++i) {
            if (hmon.name[0] && strcmp(ctx->outputs[i].name, hmon.name) == 0) {
                target_output = ctx->outputs[i].output;
                break;
            }
        }
    }

    if (!target_output && ctx->output_count > 0) {
        size_t pick = 0;
        if (display_id && display_id[0]) {
            for (size_t i = 0; i < ctx->output_count; ++i) {
                if (strcmp(ctx->outputs[i].name, display_id) == 0) {
                    pick = i;
                    break;
                }
            }
        }
        target_output = ctx->outputs[pick].output;
        if (logical_w <= 0 || logical_h <= 0) {
            dnd_output_t *o = &ctx->outputs[pick];
            int sc = o->scale > 0 ? o->scale : 1;
            bool rot = (o->transform & 1) != 0;
            logical_w = (rot ? o->mode_h : o->mode_w) / sc;
            logical_h = (rot ? o->mode_w : o->mode_h) / sc;
        }
    }

    if (logical_w < 16 || logical_h < 16) {
        logical_w = 1920;
        logical_h = 1080;
    }

    int half = TR_DND_OVERLAY_SIZE / 2;
    int tx = (int)llround(norm_x * (double)logical_w);
    int ty = (int)llround(norm_y * (double)logical_h);
    if (tx < half) tx = half;
    if (ty < half) ty = half;
    if (tx > logical_w - half - 1) tx = logical_w - half - 1;
    if (ty > logical_h - half - 1) ty = logical_h - half - 1;

    ctx->data_device = wl_data_device_manager_get_data_device(ctx->ddm, ctx->seat);
    if (ctx->data_device) {
        wl_data_device_add_listener(ctx->data_device, &g_dd_listener, ctx);
    }
    if (ctx->vptr_mgr_ver >= 2 && target_output) {
        ctx->vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(
            ctx->vptr_mgr, ctx->seat, target_output);
    } else {
        ctx->vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
            ctx->vptr_mgr, ctx->seat);
    }
    if (!ctx->data_device || !ctx->vptr) {
        goto done;
    }

    ctx->buffer = create_transparent_shm_buffer(ctx->shm, TR_DND_OVERLAY_SIZE, TR_DND_OVERLAY_SIZE);
    ctx->surface = wl_compositor_create_surface(ctx->compositor);
    if (!ctx->buffer || !ctx->surface) {
        goto done;
    }

    ctx->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        ctx->layer_shell, ctx->surface, target_output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "tailremote-dnd");
    if (!ctx->layer_surface) {
        goto done;
    }
    zwlr_layer_surface_v1_add_listener(ctx->layer_surface, &g_ls_listener, ctx);
    zwlr_layer_surface_v1_set_size(ctx->layer_surface, TR_DND_OVERLAY_SIZE, TR_DND_OVERLAY_SIZE);
    zwlr_layer_surface_v1_set_anchor(ctx->layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_exclusive_zone(ctx->layer_surface, -1);
    zwlr_layer_surface_v1_set_margin(ctx->layer_surface, ty - half, 0, 0, tx - half);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        ctx->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(ctx->surface);
    wl_display_flush(ctx->display);

    uint64_t cfg_deadline = monotonic_ms() + TR_DND_CONFIG_TIMEOUT_MS;
    if (cfg_deadline > total_deadline) cfg_deadline = total_deadline;
    if (!dispatch_until(ctx, cfg_deadline, &ctx->configured) || !ctx->configured) {
        goto done;
    }
    if (wl_display_roundtrip(ctx->display) < 0) {
        goto done;
    }

    /* Move pointer onto the transparent overlay surface and wait for pointer.enter */
    zwlr_virtual_pointer_v1_motion_absolute(ctx->vptr, (uint32_t)monotonic_ms(),
                                            (uint32_t)tx, (uint32_t)ty,
                                            (uint32_t)logical_w, (uint32_t)logical_h);
    zwlr_virtual_pointer_v1_frame(ctx->vptr);
    wl_display_flush(ctx->display);

    uint64_t enter_deadline = monotonic_ms() + TR_DND_ENTER_TIMEOUT_MS;
    if (enter_deadline > total_deadline) enter_deadline = total_deadline;
    uint64_t retry_at = monotonic_ms() + 40;
    if (!dispatch_until(ctx, retry_at < enter_deadline ? retry_at : enter_deadline, &ctx->entered) ||
        !ctx->entered) {
        if (!ctx->entered && monotonic_ms() < enter_deadline) {
            zwlr_virtual_pointer_v1_motion_absolute(ctx->vptr, (uint32_t)monotonic_ms(),
                                                    (uint32_t)(tx + 1), (uint32_t)(ty + 1),
                                                    (uint32_t)logical_w, (uint32_t)logical_h);
            zwlr_virtual_pointer_v1_frame(ctx->vptr);
            wl_display_flush(ctx->display);
            dispatch_until(ctx, enter_deadline, &ctx->entered);
        }
    }
    if (!ctx->entered) {
        goto done;
    }

    zwlr_virtual_pointer_v1_button(ctx->vptr, (uint32_t)monotonic_ms(),
                                   TR_DND_BTN_LEFT,
                                   WL_POINTER_BUTTON_STATE_PRESSED);
    zwlr_virtual_pointer_v1_frame(ctx->vptr);
    wl_display_flush(ctx->display);
    button_pressed = true;

    uint64_t press_deadline = monotonic_ms() + TR_DND_PRESS_TIMEOUT_MS;
    if (press_deadline > total_deadline) press_deadline = total_deadline;
    if (!dispatch_until(ctx, press_deadline, &ctx->drag_started) || !ctx->drag_started) {
        goto done;
    }

    /* First nudge: enter the target surface beneath the overlay with the active drag */
    int tx2 = (tx + 2 < logical_w) ? tx + 2 : tx - 2;
    int ty2 = (ty + 2 < logical_h) ? ty + 2 : ty - 2;
    zwlr_virtual_pointer_v1_motion_absolute(ctx->vptr, (uint32_t)monotonic_ms(),
                                            (uint32_t)tx2, (uint32_t)ty2,
                                            (uint32_t)logical_w, (uint32_t)logical_h);
    zwlr_virtual_pointer_v1_frame(ctx->vptr);
    wl_display_flush(ctx->display);

    uint64_t enter_settle = monotonic_ms() + 35;
    if (enter_settle > total_deadline) enter_settle = total_deadline;
    dispatch_until(ctx, enter_settle, NULL);

    /* Second move to exact (tx, ty): delivers wl_data_device.motion at exact local coords */
    zwlr_virtual_pointer_v1_motion_absolute(ctx->vptr, (uint32_t)monotonic_ms(),
                                            (uint32_t)tx, (uint32_t)ty,
                                            (uint32_t)logical_w, (uint32_t)logical_h);
    zwlr_virtual_pointer_v1_frame(ctx->vptr);
    wl_display_flush(ctx->display);

    uint64_t hover_deadline = monotonic_ms() + TR_DND_HOVER_SETTLE_MS;
    if (hover_deadline > total_deadline) hover_deadline = total_deadline;
    dispatch_until(ctx, hover_deadline, NULL);

    /* Release BTN_LEFT to perform the drop */
    zwlr_virtual_pointer_v1_button(ctx->vptr, (uint32_t)monotonic_ms(),
                                   TR_DND_BTN_LEFT,
                                   WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(ctx->vptr);
    wl_display_flush(ctx->display);
    button_pressed = false;

    /* Wait for dnd_finished or cancelled up to total_deadline */
    dispatch_until(ctx, total_deadline, NULL);

    if (ctx->dropped && ctx->send_ok && ctx->finished && !ctx->cancelled) {
        result = TR_WL_DND_OK;
    } else if (ctx->dropped && ctx->send_ok && !ctx->cancelled) {
        result = TR_WL_DND_PENDING;
    } else {
        result = TR_WL_DND_REJECTED;
    }

done:
    if (result == TR_WL_DND_PENDING) {
        cleanup_interactive_resources(ctx, button_pressed);
        pthread_mutex_unlock(&g_dnd_mu);

        pthread_attr_t attr;
        pthread_t tid;
        bool spawned = false;
        if (pthread_attr_init(&attr) == 0) {
            (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&tid, &attr, dnd_pending_reaper_thread, ctx) == 0) {
                spawned = true;
            }
            pthread_attr_destroy(&attr);
        }
        if (!spawned) {
            dispatch_until(ctx, monotonic_ms() + 2000, NULL);
            cleanup_all_resources(ctx, false);
        }
        return result;
    }

    cleanup_all_resources(ctx, button_pressed);
    pthread_mutex_unlock(&g_dnd_mu);
    return result;
}
