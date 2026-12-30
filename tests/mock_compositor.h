// A Wayland compositor with one invisible window, so tests decide when a frame counts as shown.
#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server.h>

#include "linux-dmabuf-server-protocol.h"
#include "xdg-shell-server-protocol.h"

#define REFRESH_MS 16
#define DRM_FORMAT(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

typedef struct {
    struct wl_display *display;
    struct wl_event_source *timer;
    pthread_t thread;
    atomic_bool shows_frames, stop;
    struct wl_list next_callbacks, callbacks; // a commit moves the first to the second
    struct wl_resource *next_buffer, *buffer;
} Compositor;

static void ignore_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static struct wl_resource *make(struct wl_client *client, struct wl_interface const *interface, uint32_t version, uint32_t id, void const *requests, void *data) {
    struct wl_resource *resource = wl_resource_create(client, interface, (int)version, id);
    wl_resource_set_implementation(resource, requests, data, NULL);
    return resource;
}

static void forget_callback(struct wl_resource *callback) {
    wl_list_remove(wl_resource_get_link(callback));
}

static void surface_frame(struct wl_client *client, struct wl_resource *surface, uint32_t id) {
    Compositor *c = wl_resource_get_user_data(surface);
    struct wl_resource *callback = wl_resource_create(client, &wl_callback_interface, 1, id);
    wl_resource_set_implementation(callback, NULL, NULL, forget_callback);
    wl_list_insert(c->next_callbacks.prev, wl_resource_get_link(callback));
}

static void surface_attach(struct wl_client *client, struct wl_resource *surface, struct wl_resource *buffer, int32_t x, int32_t y) {
    (void)client, (void)x, (void)y;
    ((Compositor *)wl_resource_get_user_data(surface))->next_buffer = buffer;
}

static void surface_commit(struct wl_client *client, struct wl_resource *surface) {
    (void)client;
    Compositor *c = wl_resource_get_user_data(surface);
    wl_list_insert_list(c->callbacks.prev, &c->next_callbacks);
    wl_list_init(&c->next_callbacks);
    if (!c->next_buffer) return;
    if (c->buffer) wl_buffer_send_release(c->buffer);
    c->buffer = c->next_buffer;
    c->next_buffer = NULL;
}

static void ignore_rect(struct wl_client *client, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client, (void)r, (void)x, (void)y, (void)w, (void)h;
}
static void ignore_region(struct wl_client *client, struct wl_resource *r, struct wl_resource *region) {
    (void)client, (void)r, (void)region;
}
static void ignore_int(struct wl_client *client, struct wl_resource *r, int32_t value) {
    (void)client, (void)r, (void)value;
}
static void ignore_uint(struct wl_client *client, struct wl_resource *r, uint32_t value) {
    (void)client, (void)r, (void)value;
}
static void ignore_string(struct wl_client *client, struct wl_resource *r, char const *value) {
    (void)client, (void)r, (void)value;
}
static void ignore_size(struct wl_client *client, struct wl_resource *r, int32_t w, int32_t h) {
    (void)client, (void)r, (void)w, (void)h;
}

static struct wl_surface_interface const surface_requests = {
    .destroy = ignore_destroy,
    .attach = surface_attach,
    .damage = ignore_rect,
    .frame = surface_frame,
    .set_opaque_region = ignore_region,
    .set_input_region = ignore_region,
    .commit = surface_commit,
    .set_buffer_transform = ignore_int,
    .set_buffer_scale = ignore_int,
    .damage_buffer = ignore_rect,
};

static void create_surface(struct wl_client *client, struct wl_resource *compositor, uint32_t id) {
    make(client, &wl_surface_interface, 4, id, &surface_requests, wl_resource_get_user_data(compositor));
}
static struct wl_region_interface const region_requests = {ignore_destroy, ignore_rect, ignore_rect};
static void create_region(struct wl_client *client, struct wl_resource *compositor, uint32_t id) {
    (void)compositor;
    make(client, &wl_region_interface, 1, id, &region_requests, NULL);
}
static struct wl_compositor_interface const compositor_requests = {
    .create_surface = create_surface, .create_region = create_region};

static struct xdg_toplevel_interface const toplevel_requests = {
    .destroy = ignore_destroy,
    .set_title = ignore_string,
    .set_app_id = ignore_string,
    .set_min_size = ignore_size,
    .set_max_size = ignore_size,
};

static void get_toplevel(struct wl_client *client, struct wl_resource *xdg_surface, uint32_t id) {
    struct wl_resource *toplevel = make(client, &xdg_toplevel_interface, 2, id, &toplevel_requests, NULL);
    struct wl_array states;
    wl_array_init(&states);
    xdg_toplevel_send_configure(toplevel, 0, 0, &states);
    xdg_surface_send_configure(xdg_surface, 1);
}
static struct xdg_surface_interface const xdg_surface_requests = {
    .destroy = ignore_destroy,
    .get_toplevel = get_toplevel,
    .set_window_geometry = ignore_rect,
    .ack_configure = ignore_uint,
};
static void get_xdg_surface(struct wl_client *client, struct wl_resource *base, uint32_t id, struct wl_resource *surface) {
    (void)base, (void)surface;
    make(client, &xdg_surface_interface, 2, id, &xdg_surface_requests, NULL);
}
static struct xdg_wm_base_interface const base_requests = {
    .destroy = ignore_destroy, .get_xdg_surface = get_xdg_surface, .pong = ignore_uint};

static void add_plane(struct wl_client *client, struct wl_resource *params, int32_t fd, uint32_t plane, uint32_t offset, uint32_t stride, uint32_t hi, uint32_t lo) {
    (void)client, (void)params, (void)plane, (void)offset, (void)stride, (void)hi, (void)lo;
    close(fd);
}
static void forget_buffer(struct wl_resource *buffer) {
    Compositor *c = wl_resource_get_user_data(buffer);
    if (c->buffer == buffer) c->buffer = NULL;
    if (c->next_buffer == buffer) c->next_buffer = NULL;
}
static struct wl_buffer_interface const buffer_requests = {ignore_destroy};
static void create_buffer(struct wl_client *client, struct wl_resource *params, uint32_t id, int32_t w, int32_t h, uint32_t format, uint32_t flags) {
    (void)w, (void)h, (void)format, (void)flags;
    struct wl_resource *buffer = wl_resource_create(client, &wl_buffer_interface, 1, id);
    wl_resource_set_implementation(buffer, &buffer_requests, wl_resource_get_user_data(params), forget_buffer);
}
static struct zwp_linux_buffer_params_v1_interface const params_requests = {
    .destroy = ignore_destroy, .add = add_plane, .create_immed = create_buffer};
static void create_params(struct wl_client *client, struct wl_resource *dmabuf, uint32_t id) {
    make(client, &zwp_linux_buffer_params_v1_interface, 3, id, &params_requests, wl_resource_get_user_data(dmabuf));
}
static struct zwp_linux_dmabuf_v1_interface const dmabuf_requests = {
    .destroy = ignore_destroy, .create_params = create_params};

static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    make(client, &wl_compositor_interface, version, id, &compositor_requests, data);
}
static void bind_base(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    make(client, &xdg_wm_base_interface, version, id, &base_requests, data);
}
static void bind_dmabuf(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *dmabuf = make(client, &zwp_linux_dmabuf_v1_interface, version, id, &dmabuf_requests, data);
    uint32_t const formats[] = {DRM_FORMAT('A', 'R', '2', '4'), DRM_FORMAT('X', 'R', '2', '4')};
    for (int i = 0; i < 2; i++) zwp_linux_dmabuf_v1_send_modifier(dmabuf, formats[i], 0, 0);
}

static int refresh(void *data) {
    Compositor *c = data;
    if (atomic_load(&c->stop)) {
        wl_display_terminate(c->display);
        return 0;
    }
    if (atomic_load(&c->shows_frames)) {
        struct wl_resource *callback, *next;
        wl_resource_for_each_safe(callback, next, &c->callbacks) {
            wl_callback_send_done(callback, 0);
            wl_resource_destroy(callback);
        }
    }
    wl_event_source_timer_update(c->timer, REFRESH_MS);
    return 0;
}

static void *run_compositor(void *data) {
    wl_display_run(((Compositor *)data)->display);
    return NULL;
}

// The next window this process opens belongs to the new compositor.
static Compositor *start_compositor(void) {
    Compositor *c = calloc(1, sizeof *c);
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) abort();
    atomic_init(&c->shows_frames, true);
    wl_list_init(&c->callbacks);
    wl_list_init(&c->next_callbacks);
    c->display = wl_display_create();
    wl_global_create(c->display, &wl_compositor_interface, 4, c, bind_compositor);
    wl_global_create(c->display, &xdg_wm_base_interface, 2, c, bind_base);
    wl_global_create(c->display, &zwp_linux_dmabuf_v1_interface, 3, c, bind_dmabuf);
    wl_client_create(c->display, ends[0]);
    c->timer = wl_event_loop_add_timer(wl_display_get_event_loop(c->display), refresh, c);
    wl_event_source_timer_update(c->timer, REFRESH_MS);
    char fd[16];
    snprintf(fd, sizeof fd, "%d", ends[1]);
    setenv("WAYLAND_SOCKET", fd, 1);
    setenv("WAYLAND_DISPLAY", "mock", 1);
    pthread_create(&c->thread, NULL, run_compositor, c);
    return c;
}

static void stop_compositor(Compositor *c) {
    atomic_store(&c->stop, true);
    pthread_join(c->thread, NULL);
    wl_display_destroy_clients(c->display);
    wl_display_destroy(c->display);
    free(c);
}
