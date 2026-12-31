#include "engine.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <errno.h>
#include <math.h>
#include <mpv/client.h>
#include <mpv/render_gl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

// Blood does not let one package's include_dirs reach into another.
#include "../third_party/blood/pkg/ui/linux/ui_linux.h"

#define MS 1000000ll
#define RETRY_NS (1 * MS)
#define PRESENT_LIMIT_NS (50 * MS)
#define GPU_LIMIT_NS (1000 * MS)
// The position changes with every frame, but each wakeup makes the window redraw all but the video.
#define WAKE_INTERVAL_NS (100 * MS)

typedef struct {
    char text[256];
} Message;

// One generation of the window's shared textures.
typedef struct {
    uint64_t gen; // 0 for none
    uint64_t size;
    uint32_t w, h;
    int fds[UI_VIDEO_BUFFERS];
    uint8_t uuid[16];
} Target;

// How far the timed jump has come. An old picture can still be on its way when mpv says it seeks, so
// the new one has to be announced after that.
typedef enum { NOT_JUMPING, JUMP_ASKED, JUMP_SOUGHT, JUMP_ANNOUNCED, JUMP_DRAWN } Jump;

typedef struct {
    uint64_t host;
    uint32_t slot;
    mpv_handle *mpv;
    pthread_t thread;
    int event_fd; // a timer, set to wake the UI thread
    _Atomic int64_t next_wake;

    pthread_mutex_t mu; // never held while calling mpv, whose callbacks take it
    pthread_cond_t changed;
    bool started, stop;
    bool updated; // mpv may have a new picture
    Target next;  // not yet picked up by the render thread
    Message error; // why the render thread ended
    uint32_t drawn_w, drawn_h;
    Jump jump;
    uint64_t jump_frame;  // how many frames were published up to the new picture, and when
    int64_t jump_drawn_ns;
    int64_t jump_ns;
    uint64_t presented_before;
    int64_t unshown_since; // 0 while the window shows the newest frame
    int64_t longest_unshown_ns;

    // UI thread only.
    uint32_t w, h;
    bool error_reported;
    char *event; // did not fit in the caller's buffer
    mpv_handle *seeks; // hears of nothing else; NULL until a jump is timed
} Engine;

#define GL_FUNCTIONS(X) \
    X(PFNGLGETSTRINGIPROC, GetStringi) \
    X(PFNGLGETUNSIGNEDBYTEI_VEXTPROC, GetUnsignedBytei_vEXT) \
    X(PFNGLCREATEMEMORYOBJECTSEXTPROC, CreateMemoryObjectsEXT) \
    X(PFNGLDELETEMEMORYOBJECTSEXTPROC, DeleteMemoryObjectsEXT) \
    X(PFNGLMEMORYOBJECTPARAMETERIVEXTPROC, MemoryObjectParameterivEXT) \
    X(PFNGLIMPORTMEMORYFDEXTPROC, ImportMemoryFdEXT) \
    X(PFNGLTEXTURESTORAGEMEM2DEXTPROC, TextureStorageMem2DEXT) \
    X(PFNGLCREATETEXTURESPROC, CreateTextures) \
    X(DeleteTextures, DeleteTextures) \
    X(PFNGLCREATEFRAMEBUFFERSPROC, CreateFramebuffers) \
    X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers) \
    X(PFNGLNAMEDFRAMEBUFFERTEXTUREPROC, NamedFramebufferTexture) \
    X(PFNGLCHECKNAMEDFRAMEBUFFERSTATUSPROC, CheckNamedFramebufferStatus) \
    X(PFNGLFENCESYNCPROC, FenceSync) \
    X(PFNGLCLIENTWAITSYNCPROC, ClientWaitSync) \
    X(PFNGLDELETESYNCPROC, DeleteSync) \
    X(GetIntegerv, GetIntegerv)

typedef void (*DeleteTextures)(GLsizei, GLuint const *);
typedef void (*GetIntegerv)(GLenum, GLint *);

// Belongs to the render thread, the only one that makes GL calls.
typedef struct {
    struct wl_display *wayland;
    EGLDisplay display;
    EGLContext context;
    mpv_render_context *mpv;
    uint64_t gen;
    uint32_t w, h;
    bool jumped; // the picture being drawn is the timed jump's first
    GLuint memory[UI_VIDEO_BUFFERS], texture[UI_VIDEO_BUFFERS], framebuffer[UI_VIDEO_BUFFERS];
#define X(type, name) type name;
    GL_FUNCTIONS(X)
#undef X
} Renderer;

static Message last_error;

[[gnu::format(printf, 2, 3)]] static bool fail(Message *out, char const *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(out->text, sizeof out->text, format, args);
    va_end(args);
    return false;
}

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 * MS + t.tv_nsec;
}

static void wake_ui(Engine *e) {
    int64_t at = atomic_load(&e->next_wake);
    struct itimerspec timer = {.it_value = {.tv_sec = at / (1000 * MS), .tv_nsec = at % (1000 * MS)}};
    timerfd_settime(e->event_fd, TFD_TIMER_ABSTIME, &timer, NULL);
}

// Render thread

static void close_fds(Target *t) {
    for (int i = 0; t->gen && i < UI_VIDEO_BUFFERS; i++) {
        if (t->fds[i] >= 0) close(t->fds[i]);
    }
    t->gen = 0;
}

static void drop_textures(Renderer *r) {
    if (!r->gen) return;
    r->DeleteFramebuffers(UI_VIDEO_BUFFERS, r->framebuffer);
    r->DeleteTextures(UI_VIDEO_BUFFERS, r->texture);
    r->DeleteMemoryObjectsEXT(UI_VIDEO_BUFFERS, r->memory);
    r->gen = 0;
}

static bool import_textures(Renderer *r, Target *t, Message *error) {
    drop_textures(r);
    r->gen = t->gen;
    r->w = t->w;
    r->h = t->h;
    r->CreateMemoryObjectsEXT(UI_VIDEO_BUFFERS, r->memory);
    r->CreateTextures(GL_TEXTURE_2D, UI_VIDEO_BUFFERS, r->texture);
    r->CreateFramebuffers(UI_VIDEO_BUFFERS, r->framebuffer);
    bool complete = true;
    for (int i = 0; i < UI_VIDEO_BUFFERS; i++) {
        r->MemoryObjectParameterivEXT(r->memory[i], GL_DEDICATED_MEMORY_OBJECT_EXT, &(GLint){1});
        r->ImportMemoryFdEXT(r->memory[i], t->size, GL_HANDLE_TYPE_OPAQUE_FD_EXT, t->fds[i]);
        t->fds[i] = -1; // GL owns it now
        r->TextureStorageMem2DEXT(r->texture[i], 1, GL_RGBA8, (GLsizei)t->w, (GLsizei)t->h, r->memory[i], 0);
        r->NamedFramebufferTexture(r->framebuffer[i], GL_COLOR_ATTACHMENT0, r->texture[i], 0);
        complete &= r->CheckNamedFramebufferStatus(r->framebuffer[i], GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    t->gen = 0;
    return complete || fail(error, "OpenGL cannot draw into the window's %ux%u textures", r->w, r->h);
}

static bool has_extension(Renderer const *r, char const *name) {
    GLint count = 0;
    r->GetIntegerv(GL_NUM_EXTENSIONS, &count);
    for (GLint i = 0; i < count; i++) {
        GLubyte const *extension = r->GetStringi(GL_EXTENSIONS, (GLuint)i);
        if (extension && strcmp((char const *)extension, name) == 0) return true;
    }
    return false;
}

static void *get_proc(void *unused, char const *name) {
    (void)unused;
    return (void *)eglGetProcAddress(name);
}

static void on_update(void *data) {
    Engine *e = data;
    pthread_mutex_lock(&e->mu);
    e->updated = true;
    if (e->jump == JUMP_SOUGHT) e->jump = JUMP_ANNOUNCED;
    pthread_cond_signal(&e->changed);
    pthread_mutex_unlock(&e->mu);
}

static bool open_renderer(Engine *e, Renderer *r, Target *t, Message *error) {
    r->wayland = wl_display_connect(NULL);
    if (!r->wayland) return fail(error, "cannot connect to the Wayland display: %s", strerror(errno));
    r->display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, r->wayland, NULL);
    EGLint const attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5, EGL_NONE};
    if (eglInitialize(r->display, NULL, NULL) && eglBindAPI(EGL_OPENGL_API)) {
        r->context = eglCreateContext(r->display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    }
    if (!r->context || !eglMakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE, r->context)) {
        return fail(error, "this GPU driver has no OpenGL 4.5 (EGL error 0x%x)", (unsigned)eglGetError());
    }
#define X(type, name) r->name = (type)eglGetProcAddress("gl" #name);
    GL_FUNCTIONS(X)
#undef X
    if (!has_extension(r, "GL_EXT_memory_object_fd")) {
        return fail(error, "this OpenGL driver cannot share frames with the window: it lacks GL_EXT_memory_object_fd");
    }
    uint8_t uuid[16] = {0};
    r->GetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, 0, uuid);
    if (memcmp(uuid, t->uuid, sizeof uuid) != 0) {
        return fail(error, "OpenGL and Vulkan use different GPUs, so they cannot share frames");
    }
    if (!import_textures(r, t, error)) return false;

    mpv_opengl_init_params gl = {.get_proc_address = get_proc};
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_OPENGL},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl},
        {MPV_RENDER_PARAM_WL_DISPLAY, r->wayland},
        {0},
    };
    int status = mpv_render_context_create(&r->mpv, e->mpv, params);
    if (status < 0) return fail(error, "mpv cannot draw with OpenGL: %s", mpv_error_string(status));
    mpv_render_context_set_update_callback(r->mpv, on_update, e);
    return true;
}

static void close_renderer(Renderer *r) {
    if (r->mpv) mpv_render_context_free(r->mpv);
    drop_textures(r);
    if (r->display) {
        eglMakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (r->context) eglDestroyContext(r->display, r->context);
        eglTerminate(r->display);
        eglReleaseThread();
    }
    if (r->wayland) wl_display_disconnect(r->wayland);
}

// Draws and publishes the current picture. Answers false if there was no buffer for it, or its size is
// out of date. Sets `error` if OpenGL no longer works.
static bool draw(Engine *e, Renderer *r, Message *error) {
    int32_t index = blood_linux_video_acquire(e->host, e->slot, r->gen);
    if (index < 0) return false;
    pthread_mutex_lock(&e->mu);
    bool announced = e->jump == JUMP_ANNOUNCED;
    pthread_mutex_unlock(&e->mu);
    if (announced) {
        mpv_render_frame_info info = {0};
        mpv_render_context_get_info(r->mpv, (mpv_render_param){MPV_RENDER_PARAM_NEXT_FRAME_INFO, &info});
        uint64_t old = MPV_RENDER_FRAME_INFO_REDRAW | MPV_RENDER_FRAME_INFO_REPEAT;
        r->jumped |= (info.flags & MPV_RENDER_FRAME_INFO_PRESENT) && !(info.flags & old);
    }
    mpv_opengl_fbo target = {
        .fbo = (int)r->framebuffer[index], .w = (int)r->w, .h = (int)r->h, .internal_format = GL_RGBA8};
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &target},
        {0},
    };
    mpv_render_context_render(r->mpv, params); // returns when the picture is due
    GLsync fence = r->FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GLenum done = r->ClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, GPU_LIMIT_NS);
    r->DeleteSync(fence);
    if (done == GL_WAIT_FAILED) return fail(error, "OpenGL stopped drawing, perhaps because the GPU was reset");
    if (done != GL_ALREADY_SIGNALED && done != GL_CONDITION_SATISFIED) return false;
    int64_t drawn_ns = now_ns();
    if (!blood_linux_video_publish(e->host, e->slot, r->gen, index)) return false;
    UiVideoStats s = {0};
    blood_linux_video_stats(e->host, e->slot, &s);
    pthread_mutex_lock(&e->mu);
    e->drawn_w = r->w;
    e->drawn_h = r->h;
    if (r->jumped && e->jump == JUMP_ANNOUNCED) {
        e->jump = JUMP_DRAWN;
        e->jump_frame = s.published;
        e->jump_drawn_ns = drawn_ns;
    }
    pthread_mutex_unlock(&e->mu);
    r->jumped = false;
    return true;
}

static bool note_shown(Engine *e, UiVideoStats const *s) {
    bool all = s->presented + s->replaced >= s->published;
    int64_t now = now_ns();
    pthread_mutex_lock(&e->mu);
    if (e->unshown_since) {
        // Nobody may have looked since the present that ended the wait.
        bool ended = all || s->presented != e->presented_before;
        int64_t unshown = (ended ? (int64_t)s->last_present_ns : now) - e->unshown_since;
        if (unshown > e->longest_unshown_ns) e->longest_unshown_ns = unshown;
    }
    if (all) e->unshown_since = 0;
    else if (!e->unshown_since || s->presented != e->presented_before) e->unshown_since = now;
    e->presented_before = s->presented;
    // A newer frame may have replaced the new picture and still wait for its own present.
    bool shown = s->presented + s->replaced >= e->jump_frame && (int64_t)s->last_present_ns >= e->jump_drawn_ns;
    if (e->jump == JUMP_DRAWN && shown) {
        e->jump = NOT_JUMPING;
        e->jump_ns = (int64_t)s->last_present_ns;
    }
    pthread_mutex_unlock(&e->mu);
    return all;
}

static bool all_shown(Engine *e, uint64_t *presented) {
    UiVideoStats s = {0};
    blood_linux_video_stats(e->host, e->slot, &s);
    *presented = s.presented;
    return note_shown(e, &s);
}

static void draw_frames(Engine *e, Renderer *r, Message *error) {
    bool owed = false, drawn = false;
    // Once swaps are reported, mpv waits for each. The window does not say when it presents a frame, so
    // look often, but not at all while it is hidden and presents none.
    int64_t swap_limit = 0;
    bool presenting = true;
    uint64_t presented = 0;
    for (;;) {
        pthread_mutex_lock(&e->mu);
        if (!e->stop && !e->updated && !e->next.gen) {
            int64_t retry = now_ns() + RETRY_NS;
            struct timespec until = {.tv_sec = retry / (1000 * MS), .tv_nsec = retry % (1000 * MS)};
            if (owed || swap_limit) pthread_cond_timedwait(&e->changed, &e->mu, &until);
            else pthread_cond_wait(&e->changed, &e->mu);
        }
        bool stop = e->stop, updated = e->updated;
        e->updated = false;
        Target next = e->next;
        if (!stop) e->next.gen = 0;
        pthread_mutex_unlock(&e->mu);
        if (stop) return;

        if (swap_limit) {
            uint64_t before = presented;
            bool shown = all_shown(e, &presented);
            presenting = shown || (presenting && now_ns() < swap_limit) || presented != before;
            if (shown || !presenting) {
                mpv_render_context_report_swap(r->mpv);
                swap_limit = 0;
            }
        }
        if (next.gen) {
            if (!import_textures(r, &next, error)) return;
            owed |= drawn;
        }
        if (updated && (mpv_render_context_update(r->mpv) & MPV_RENDER_UPDATE_FRAME)) owed = true;
        if (owed && draw(e, r, error)) {
            owed = false;
            drawn = true;
            swap_limit = now_ns() + PRESENT_LIMIT_NS;
        }
        if (error->text[0]) return;
    }
}

static void *render_main(void *data) {
    Engine *e = data;
    Renderer r = {0};
    Message error = {0};
    pthread_mutex_lock(&e->mu);
    Target first = e->next;
    e->next.gen = 0;
    pthread_mutex_unlock(&e->mu);
    bool ok = open_renderer(e, &r, &first, &error);
    close_fds(&first);
    if (ok) {
        pthread_mutex_lock(&e->mu);
        e->started = true;
        pthread_cond_broadcast(&e->changed);
        pthread_mutex_unlock(&e->mu);
        draw_frames(e, &r, &error);
    }
    close_renderer(&r);
    pthread_mutex_lock(&e->mu);
    e->error = error;
    e->started = true;
    pthread_cond_broadcast(&e->changed);
    pthread_mutex_unlock(&e->mu);
    wake_ui(e);
    return NULL;
}

// UI thread

static void on_wakeup(void *data) {
    wake_ui(data);
}

static bool open_textures(Engine *e, Target *t) {
    return blood_linux_video_size(e->host, &t->w, &t->h)
        && (t->gen = blood_linux_video_open(e->host, e->slot, t->w, t->h, t->fds, &t->size, t->uuid));
}

static bool start_mpv(Engine *e) {
    unsigned long version = mpv_client_api_version(), built = MPV_CLIENT_API_VERSION;
    if (version >> 16 != built >> 16 || version < built) {
        return fail(&last_error, "the installed libmpv has client API %lu.%lu, but bleedeo needs %lu.%lu or a later %lu.x",
                    version >> 16, version & 0xffff, built >> 16, built & 0xffff, built >> 16);
    }
    e->mpv = mpv_create();
    if (!e->mpv) return fail(&last_error, "mpv did not start; it needs the C numeric locale");
    static char const *const options[][2] = {
        {"config", "no"}, {"vo", "libmpv"}, {"hwdec", "vaapi"}, {"keep-open", "yes"}, {"keep-open-pause", "no"},
        {"ytdl", "no"}, {"load-scripts", "no"},
    };
    int status = 0;
    for (size_t i = 0; i < sizeof options / sizeof *options; i++) {
        status = mpv_set_option_string(e->mpv, options[i][0], options[i][1]);
        if (status < 0) return fail(&last_error, "mpv refused %s=%s: %s", options[i][0], options[i][1], mpv_error_string(status));
    }
    mpv_set_wakeup_callback(e->mpv, on_wakeup, e);
    static char const *const observed[] = {
        "path", "time-pos", "duration", "pause", "seeking", "volume", "mute", "speed", "hwdec-current", "track-list",
        "eof-reached",
    };
    for (size_t i = 0; i < sizeof observed / sizeof *observed; i++) {
        mpv_observe_property(e->mpv, 0, observed[i], MPV_FORMAT_STRING);
    }
    status = mpv_initialize(e->mpv);
    return status >= 0 || fail(&last_error, "mpv did not start: %s", mpv_error_string(status));
}

static bool start_rendering(Engine *e) {
    if (!open_textures(e, &e->next)) return fail(&last_error, "the window cannot share its video textures");
    e->w = e->next.w;
    e->h = e->next.h;
    if (pthread_create(&e->thread, NULL, render_main, e) != 0) {
        e->thread = 0; // glibc may have set it to a thread that is already gone
        return fail(&last_error, "cannot start the render thread");
    }
    pthread_mutex_lock(&e->mu);
    while (!e->started) pthread_cond_wait(&e->changed, &e->mu);
    last_error = e->error;
    pthread_mutex_unlock(&e->mu);
    if (!last_error.text[0]) return true;
    pthread_join(e->thread, NULL);
    e->thread = 0;
    return false;
}

void bleedeo_engine_close(uint64_t handle) {
    Engine *e = (Engine *)handle;
    if (!e) return;
    if (e->thread) {
        pthread_mutex_lock(&e->mu);
        e->stop = true;
        pthread_cond_broadcast(&e->changed);
        pthread_mutex_unlock(&e->mu);
        pthread_join(e->thread, NULL);
    }
    if (e->seeks) mpv_destroy(e->seeks);
    if (e->mpv) mpv_terminate_destroy(e->mpv);
    close_fds(&e->next);
    blood_linux_video_close(e->host, e->slot);
    if (e->event_fd >= 0) close(e->event_fd);
    pthread_cond_destroy(&e->changed);
    pthread_mutex_destroy(&e->mu);
    free(e->event);
    free(e);
}

uint64_t bleedeo_engine_open(uint64_t host, uint32_t slot) {
    Engine *e = calloc(1, sizeof *e);
    if (!e) return 0;
    e->host = host;
    e->slot = slot;
    pthread_mutex_init(&e->mu, NULL);
    pthread_condattr_t clock;
    pthread_condattr_init(&clock);
    pthread_condattr_setclock(&clock, CLOCK_MONOTONIC);
    pthread_cond_init(&e->changed, &clock);
    pthread_condattr_destroy(&clock);
    e->next_wake = 1; // a timer set to 0 never fires
    e->event_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (e->event_fd < 0) fail(&last_error, "cannot create a timer: %s", strerror(errno));
    else if (start_mpv(e) && start_rendering(e)) return (uint64_t)e;
    bleedeo_engine_close((uint64_t)e);
    return 0;
}

int32_t bleedeo_engine_last_error(uint8_t *buf, size_t cap) {
    size_t len = strlen(last_error.text);
    memcpy(buf, last_error.text, len < cap ? len : cap);
    return (int32_t)len;
}

int32_t bleedeo_engine_event_fd(uint64_t e) {
    return ((Engine *)e)->event_fd;
}

void bleedeo_engine_resize(uint64_t handle) {
    Engine *e = (Engine *)handle;
    uint32_t w, h;
    Target t = {0};
    if (!blood_linux_video_size(e->host, &w, &h) || (w == e->w && h == e->h) || !open_textures(e, &t)) return;
    e->w = t.w;
    e->h = t.h;
    pthread_mutex_lock(&e->mu);
    close_fds(&e->next);
    e->next = t;
    pthread_cond_signal(&e->changed);
    pthread_mutex_unlock(&e->mu);
}

static bool read_hex4(uint8_t const **at, uint8_t const *end, uint32_t *out) {
    if (end - *at < 4) return false;
    *out = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t c = *(*at)++;
        uint8_t digit = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : 16;
        if (digit == 16) return false;
        *out = *out << 4 | digit;
    }
    return true;
}

static char *put_utf8(char *out, uint32_t c) {
    if (c < 0x80) {
        *out++ = (char)c;
        return out;
    }
    int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    *out++ = (char)((0xff00 >> (more + 1) & 0xff) | c >> (6 * more));
    while (more-- > 0) *out++ = (char)(0x80 | (c >> (6 * more) & 0x3f));
    return out;
}

// Reads the rest of a string after its opening quote. The result is never longer than the source.
static bool read_string(uint8_t const **at, uint8_t const *end, char **out) {
    static char const escapes[] = "\"\"\\\\//b\bf\fn\nr\rt\t";
    while (*at < end) {
        uint8_t c = *(*at)++;
        if (c == '"') return true;
        if (c == 0) return false;
        if (c != '\\') {
            *(*out)++ = (char)c;
            continue;
        }
        if (*at == end) return false;
        c = *(*at)++;
        if (c == 'u') {
            uint32_t code, low;
            if (!read_hex4(at, end, &code) || code == 0 || (code >= 0xdc00 && code < 0xe000)) return false;
            if (code >= 0xd800 && code < 0xdc00) {
                if (end - *at < 2 || *(*at)++ != '\\' || *(*at)++ != 'u') return false;
                if (!read_hex4(at, end, &low) || low < 0xdc00 || low >= 0xe000) return false;
                code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
            }
            *out = put_utf8(*out, code);
            continue;
        }
        size_t i = 0;
        while (escapes[i] && escapes[i] != (char)c) i += 2;
        if (!escapes[i]) return false;
        *(*out)++ = escapes[i + 1];
    }
    return false;
}

// Numbers and booleans become the text that mpv reads them from.
static bool read_scalar(uint8_t const **at, uint8_t const *end, char **out) {
    char const *start = *out;
    while (*at < end && (strchr("+-.", **at) || (**at >= '0' && **at <= '9') || (**at >= 'A' && (**at | 32) <= 'z'))) {
        *(*out)++ = (char)*(*at)++;
    }
    **out = 0;
    if (strcmp(start, "true") == 0) *out = stpcpy((char *)start, "yes");
    else if (strcmp(start, "false") == 0) *out = stpcpy((char *)start, "no");
    else {
        char *rest;
        strtod(start, &rest);
        return rest != start && !*rest && strspn(start, "0123456789+-.eE") == strlen(start);
    }
    return true;
}

static void skip_space(uint8_t const **at, uint8_t const *end) {
    while (*at < end && (**at == ' ' || **at == '\t' || **at == '\n' || **at == '\r')) ++*at;
}

static bool read_command(uint8_t const *at, uint8_t const *end, char *out, char const **args) {
    skip_space(&at, end);
    if (at == end || *at++ != '[') return false;
    for (;;) {
        skip_space(&at, end);
        *args++ = out;
        bool ok = at < end && *at == '"' ? (at++, read_string(&at, end, &out)) : read_scalar(&at, end, &out);
        if (!ok) return false;
        *out++ = 0;
        skip_space(&at, end);
        if (at == end) return false;
        if (*at == ']') break;
        if (*at++ != ',') return false;
    }
    at++;
    skip_space(&at, end);
    return at == end;
}

int32_t bleedeo_engine_command(uint64_t e, uint8_t const *json, size_t len) {
    char *text = malloc(len + 1);
    char const **args = calloc(len / 2 + 2, sizeof *args);
    int32_t status = !text || !args ? MPV_ERROR_NOMEM
        : read_command(json, json + len, text, args) ? mpv_command_async(((Engine *)e)->mpv, 0, args)
                                                     : MPV_ERROR_INVALID_PARAMETER;
    free(args);
    free(text);
    return status < 0 ? status : 0;
}

int32_t bleedeo_engine_set(uint64_t e, uint8_t const *name, size_t name_len, uint8_t const *value, size_t value_len) {
    char *name_text = strndup((char const *)name, name_len), *value_text = strndup((char const *)value, value_len);
    int32_t status = MPV_ERROR_NOMEM;
    if (name_text && value_text) {
        status = mpv_set_property_async(((Engine *)e)->mpv, 0, name_text, MPV_FORMAT_STRING, &value_text);
    }
    free(name_text);
    free(value_text);
    return status < 0 ? status : 0;
}

static int utf8_length(uint8_t const *s) {
    int n = s[0] < 0x80 ? 1 : s[0] < 0xc2 ? 0 : s[0] < 0xe0 ? 2 : s[0] < 0xf0 ? 3 : s[0] < 0xf5 ? 4 : 0;
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xc0) != 0x80) return 0;
    }
    bool overlong = (s[0] == 0xe0 && s[1] < 0xa0) || (s[0] == 0xf0 && s[1] < 0x90);
    bool surrogate = s[0] == 0xed && s[1] >= 0xa0, too_high = s[0] == 0xf4 && s[1] >= 0x90;
    return overlong || surrogate || too_high ? 0 : n;
}

// File names need not be UTF-8, but JSON is.
static void put_field(FILE *out, char const *name, char const *value) {
    fprintf(out, ",\"%s\":\"", name);
    for (uint8_t const *s = (uint8_t const *)value; *s;) {
        int n = utf8_length(s);
        if (n == 0) fputs("\uFFFD", out);
        else if (*s < 0x20) fprintf(out, "\\u%04x", *s);
        else fprintf(out, "%s%.*s", *s == '"' || *s == '\\' ? "\\" : "", n, (char const *)s);
        s += n ? n : 1;
    }
    fputc('"', out);
}

static char const *entry_path(mpv_event_property const *playlist, uint32_t id) {
    if (playlist->format != MPV_FORMAT_NODE) return NULL;
    mpv_node const *root = playlist->data;
    for (int i = 0; root->format == MPV_FORMAT_NODE_ARRAY && i < root->u.list->num; i++) {
        mpv_node_list const *entry = root->u.list->values[i].u.list;
        char const *path = NULL;
        bool found = false;
        for (int k = 0; k < entry->num; k++) {
            if (strcmp(entry->keys[k], "id") == 0) found = (uint32_t)entry->values[k].u.int64 == id;
            if (strcmp(entry->keys[k], "filename") == 0) path = entry->values[k].u.string;
        }
        if (found) return path;
    }
    return NULL;
}

// Writes what follows the event's name. Answers false if there is nothing to report (yet).
static bool put_event(Engine *e, FILE *out, mpv_event const *event) {
    static char const *const reasons[] = {
        [MPV_END_FILE_REASON_EOF] = "eof",     [MPV_END_FILE_REASON_STOP] = "stop",
        [MPV_END_FILE_REASON_QUIT] = "quit",   [MPV_END_FILE_REASON_ERROR] = "error",
        [MPV_END_FILE_REASON_REDIRECT] = "redirect",
    };
    switch (event->event_id) {
    case MPV_EVENT_END_FILE: {
        mpv_event_end_file const *end = event->data;
        if (end->reason == MPV_END_FILE_REASON_ERROR) {
            // The event does not name the file, but the playlist still does. The reply says it all.
            uint64_t about = (uint64_t)end->playlist_entry_id << 32 | (uint32_t)-end->error;
            if (mpv_get_property_async(e->mpv, about, "playlist", MPV_FORMAT_NODE) >= 0) return false;
        }
        bool known = (size_t)end->reason < sizeof reasons / sizeof *reasons && reasons[end->reason];
        fputs("\"end-file\"", out);
        put_field(out, "reason", known ? reasons[end->reason] : "unknown");
        return true;
    }
    case MPV_EVENT_GET_PROPERTY_REPLY: {
        char const *path = event->error < 0 ? NULL : entry_path(event->data, (uint32_t)(event->reply_userdata >> 32));
        fputs("\"end-file\"", out);
        put_field(out, "reason", "error");
        put_field(out, "file_error", mpv_error_string(-(int)(uint32_t)event->reply_userdata));
        if (path) put_field(out, "path", path);
        return true;
    }
    case MPV_EVENT_PROPERTY_CHANGE: {
        mpv_event_property const *property = event->data;
        fputs("\"property-change\"", out);
        put_field(out, "name", property->name);
        if (property->format == MPV_FORMAT_STRING) put_field(out, "data", *(char **)property->data);
        return true;
    }
    case MPV_EVENT_COMMAND_REPLY:
    case MPV_EVENT_SET_PROPERTY_REPLY:
        if (event->error >= 0) return false;
        fputs("\"command-failed\"", out);
        put_field(out, "error", mpv_error_string(event->error));
        return true;
    default:
        fprintf(out, "\"%s\"", mpv_event_name(event->event_id));
        return true;
    }
}

// Answers false if there are no more events.
static bool take_event(Engine *e) {
    pthread_mutex_lock(&e->mu);
    Message error = e->error;
    pthread_mutex_unlock(&e->mu);
    bool fatal = error.text[0] && !e->error_reported;
    e->error_reported |= fatal;
    for (;;) {
        mpv_event const *event = fatal ? NULL : mpv_wait_event(e->mpv, 0);
        if (event && event->event_id == MPV_EVENT_NONE) return false;
        char *text = NULL;
        size_t len;
        FILE *out = open_memstream(&text, &len);
        if (!out) return false;
        fputs("{\"event\":", out);
        bool report = true;
        if (event) {
            report = put_event(e, out, event);
        } else {
            fputs("\"fatal\"", out);
            put_field(out, "error", error.text);
        }
        fputc('}', out);
        if (fclose(out) == 0 && report) {
            e->event = text;
            return true;
        }
        free(text);
        if (fatal) return false;
    }
}

int32_t bleedeo_engine_next_event(uint64_t handle, uint8_t *buf, size_t cap) {
    Engine *e = (Engine *)handle;
    uint64_t fired;
    if (read(e->event_fd, &fired, sizeof fired) == sizeof fired) atomic_store(&e->next_wake, now_ns() + WAKE_INTERVAL_NS);
    if (!e->event && !take_event(e)) return 0;
    size_t len = strlen(e->event);
    if (len > cap) return -(int32_t)len;
    memcpy(buf, e->event, len);
    free(e->event);
    e->event = NULL;
    return (int32_t)len;
}

static void on_seek(void *data) {
    Engine *e = data;
    pthread_mutex_lock(&e->mu);
    if (e->jump == JUMP_ASKED) e->jump = JUMP_SOUGHT;
    pthread_mutex_unlock(&e->mu);
}

int64_t bleedeo_engine_time_jump(uint64_t handle) {
    Engine *e = (Engine *)handle;
    if (!e->seeks && (e->seeks = mpv_create_client(e->mpv, "seeks"))) {
        for (int id = MPV_EVENT_NONE + 1; id < 64; id++) mpv_request_event(e->seeks, id, id == MPV_EVENT_SEEK);
        mpv_set_wakeup_callback(e->seeks, on_seek, e);
    }
    // Only an emptied queue calls on_seek again.
    while (e->seeks && mpv_wait_event(e->seeks, 0)->event_id != MPV_EVENT_NONE) {}
    pthread_mutex_lock(&e->mu);
    e->jump = JUMP_ASKED;
    e->jump_ns = 0;
    pthread_mutex_unlock(&e->mu);
    return now_ns();
}

void bleedeo_engine_stats(uint64_t handle, BleedeoStats *out) {
    Engine *e = (Engine *)handle;
    BleedeoStats s = {0};
    mpv_get_property(e->mpv, "frame-drop-count", MPV_FORMAT_INT64, &s.drops);
    mpv_get_property(e->mpv, "decoder-frame-drop-count", MPV_FORMAT_INT64, &s.decoder_drops);
    mpv_get_property(e->mpv, "container-fps", MPV_FORMAT_DOUBLE, &s.fps);
    UiVideoStats video = {0};
    blood_linux_video_stats(e->host, e->slot, &video);
    s.presented = (int64_t)video.presented;
    s.replaced = (int64_t)video.replaced;
    s.app_scenes = (int64_t)video.app_scenes;
    note_shown(e, &video);
    UiDisplayMetrics screen = {0};
    if (blood_linux_window_display(e->host, &screen, 1)) {
        s.screen_w = (uint32_t)lroundf(screen.frame[2] * screen.scale);
        s.screen_h = (uint32_t)lroundf(screen.frame[3] * screen.scale);
    }
    pthread_mutex_lock(&e->mu);
    s.w = e->drawn_w;
    s.h = e->drawn_h;
    s.jump_ns = e->jump_ns;
    s.unshown_ns = e->longest_unshown_ns;
    e->longest_unshown_ns = 0;
    pthread_mutex_unlock(&e->mu);
    struct timespec used;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &used);
    s.cpu_ns = used.tv_sec * 1000 * MS + used.tv_nsec;
    s.now_ns = now_ns();
    *out = s;
}
