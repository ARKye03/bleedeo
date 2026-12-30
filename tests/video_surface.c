#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "mock_compositor.h"
#include "native.h"
#include "ui_linux.h"

#define SLOT 1u
#define BUFFERS 4
#define W 64u
#define H 48u

typedef struct {
    uint8_t r, g, b;
} Rgb;

static const Rgb RED = {255, 0, 0}, GREEN = {0, 255, 0}, BLUE = {0, 0, 255};

static PFNGLCREATEMEMORYOBJECTSEXTPROC create_memory_objects;
static PFNGLDELETEMEMORYOBJECTSEXTPROC delete_memory_objects;
static PFNGLMEMORYOBJECTPARAMETERIVEXTPROC memory_object_parameteriv;
static PFNGLIMPORTMEMORYFDEXTPROC import_memory_fd;
static PFNGLTEXTURESTORAGEMEM2DEXTPROC texture_storage_mem_2d;
static PFNGLGETUNSIGNEDBYTEI_VEXTPROC get_unsigned_bytei_v;

static EGLDisplay display;
static EGLContext context = EGL_NO_CONTEXT;

static void open_gl(void) {
    display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    EGLint const attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5, EGL_NONE};
    if (eglInitialize(display, NULL, NULL) && eglBindAPI(EGL_OPENGL_API)) {
        context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    }
    if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
        fprintf(stderr, "no surfaceless OpenGL 4.5 context\n");
        exit(1);
    }
    create_memory_objects = (PFNGLCREATEMEMORYOBJECTSEXTPROC)eglGetProcAddress("glCreateMemoryObjectsEXT");
    delete_memory_objects = (PFNGLDELETEMEMORYOBJECTSEXTPROC)eglGetProcAddress("glDeleteMemoryObjectsEXT");
    memory_object_parameteriv = (PFNGLMEMORYOBJECTPARAMETERIVEXTPROC)eglGetProcAddress("glMemoryObjectParameterivEXT");
    import_memory_fd = (PFNGLIMPORTMEMORYFDEXTPROC)eglGetProcAddress("glImportMemoryFdEXT");
    texture_storage_mem_2d = (PFNGLTEXTURESTORAGEMEM2DEXTPROC)eglGetProcAddress("glTextureStorageMem2DEXT");
    get_unsigned_bytei_v = (PFNGLGETUNSIGNEDBYTEI_VEXTPROC)eglGetProcAddress("glGetUnsignedBytei_vEXT");
}

typedef struct {
    uint64_t gen;
    GLuint memory[BUFFERS], texture[BUFFERS], framebuffer[BUFFERS];
} Writer;

static Writer open_writer(uint64_t host, uint32_t w, uint32_t h) {
    Writer writer = {0};
    int fds[BUFFERS] = {-1, -1, -1, -1};
    uint64_t size = 0;
    uint8_t uuid[16] = {0}, gl_uuid[16] = {0};
    writer.gen = blood_linux_video_open(host, SLOT, w, h, fds, &size, uuid);
    CHECK(writer.gen != 0);
    if (!writer.gen) return writer;
    get_unsigned_bytei_v(GL_DEVICE_UUID_EXT, 0, gl_uuid);
    CHECK(memcmp(uuid, gl_uuid, sizeof uuid) == 0);
    create_memory_objects(BUFFERS, writer.memory);
    glCreateTextures(GL_TEXTURE_2D, BUFFERS, writer.texture);
    glCreateFramebuffers(BUFFERS, writer.framebuffer);
    for (int i = 0; i < BUFFERS; i++) {
        memory_object_parameteriv(writer.memory[i], GL_DEDICATED_MEMORY_OBJECT_EXT, &(GLint){1});
        import_memory_fd(writer.memory[i], size, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fds[i]);
        texture_storage_mem_2d(writer.texture[i], 1, GL_RGBA8, (GLsizei)w, (GLsizei)h, writer.memory[i], 0);
        glNamedFramebufferTexture(writer.framebuffer[i], GL_COLOR_ATTACHMENT0, writer.texture[i], 0);
        CHECK(glCheckNamedFramebufferStatus(writer.framebuffer[i], GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    }
    CHECK(glGetError() == GL_NO_ERROR);
    return writer;
}

static void free_writer(Writer *writer) {
    glDeleteFramebuffers(BUFFERS, writer->framebuffer);
    glDeleteTextures(BUFFERS, writer->texture);
    delete_memory_objects(BUFFERS, writer->memory);
}

static void fill(Writer const *writer, int32_t index, Rgb colour) {
    GLfloat const rgba[4] = {colour.r / 255.0f, colour.g / 255.0f, colour.b / 255.0f, 1.0f};
    glClearNamedFramebufferfv(writer->framebuffer[index], GL_COLOR, 0, rgba);
    GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GLenum done = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000u);
    CHECK(done == GL_ALREADY_SIGNALED || done == GL_CONDITION_SATISFIED);
    glDeleteSync(fence);
}

static int32_t publish(uint64_t host, Writer const *writer, Rgb colour) {
    int32_t index = blood_linux_video_acquire(host, SLOT, writer->gen);
    CHECK(index >= 0 && index < BUFFERS);
    if (index < 0) return index;
    fill(writer, index, colour);
    CHECK(blood_linux_video_publish(host, SLOT, writer->gen, index) == 1);
    return index;
}

static uint64_t open_host(void) {
    uint64_t host = blood_linux_open_kind(W, H, (uint8_t const *)"test", 4, UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    if (!host) {
        fprintf(stderr, "no headless host\n");
        exit(1);
    }
    return host;
}

static void present_app_scene(uint64_t host) {
    uint32_t w = 0, h = 0;
    CHECK(blood_linux_video_size(host, &w, &h) == 1);
    ImageInst image = {
        .rect = {0, 0, (float)w, (float)h},
        .uv = {0, 0, 1, 1},
        .tint = {1, 1, 1, 1},
        .image = UI_IMAGE_EXTERNAL | SLOT,
    };
    CHECK(blood_linux_present(host, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &image, 1, NULL, 0, 2, 0) > 0);
}

static Rgb shown(uint64_t host) {
    static uint8_t pixels[256 * 256 * 4];
    uint64_t size = blood_linux_read_pixels(host, NULL, 0);
    uint32_t w = (uint32_t)(size >> 32), h = (uint32_t)size;
    CHECK(blood_linux_read_pixels(host, pixels, sizeof pixels) == (uint64_t)w * h * 4);
    uint8_t const *middle = pixels + ((size_t)h / 2 * w + w / 2) * 4;
    return (Rgb){middle[2], middle[1], middle[0]};
}

static bool same(Rgb a, Rgb b) {
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

static UiVideoStats stats(uint64_t host) {
    UiVideoStats out = {0};
    CHECK(blood_linux_video_stats(host, SLOT, &out) == 1);
    return out;
}

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static uint64_t poll_ui(uint64_t host, uint64_t wait_ms) {
    HostEvent events[8];
    return blood_linux_poll(host, wait_ms, events, 8);
}

static void published_colour_is_shown(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    publish(host, &writer, RED);
    present_app_scene(host);
    CHECK(same(shown(host), RED));
    UiVideoStats s = stats(host);
    CHECK(s.published == 1 && s.presented == 1 && s.replaced == 0 && s.app_scenes == 1);
    CHECK(s.last_present_ns > 0);
    present_app_scene(host);
    s = stats(host);
    CHECK(s.presented == 1 && s.app_scenes == 2);
    free_writer(&writer);
    blood_linux_close(host);
}

static void nothing_is_shown_before_the_first_publish(void) {
    uint64_t host = open_host();
    present_app_scene(host);
    Rgb background = shown(host);
    Writer writer = open_writer(host, W, H);
    fill(&writer, blood_linux_video_acquire(host, SLOT, writer.gen), RED);
    present_app_scene(host);
    CHECK(same(shown(host), background));
    CHECK(stats(host).presented == 0);
    free_writer(&writer);
    blood_linux_close(host);
}

static void newest_frame_wins(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    publish(host, &writer, RED);
    publish(host, &writer, GREEN);
    present_app_scene(host);
    CHECK(same(shown(host), GREEN));
    UiVideoStats s = stats(host);
    CHECK(s.published == 2 && s.presented == 1 && s.replaced == 1);
    free_writer(&writer);
    blood_linux_close(host);
}

static void never_hands_out_a_visible_buffer(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    int32_t visible = -1, previous = -1;
    for (int frame = 0; frame < 24; frame++) {
        int32_t first = publish(host, &writer, RED);
        CHECK(first != visible && first != previous);
        int32_t waiting = first;
        if (frame % 3 == 0) {
            waiting = publish(host, &writer, GREEN);
            CHECK(waiting != visible && waiting != previous && waiting != first);
        }
        int32_t next = blood_linux_video_acquire(host, SLOT, writer.gen);
        CHECK(next >= 0 && next != visible && next != previous && next != waiting);
        CHECK(blood_linux_video_acquire(host, SLOT, writer.gen) == next);
        present_app_scene(host);
        previous = visible;
        visible = waiting;
    }
    free_writer(&writer);
    blood_linux_close(host);
}

static void only_an_acquired_buffer_can_be_published(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    CHECK(blood_linux_video_publish(host, SLOT, writer.gen, 0) == 0);
    int32_t index = publish(host, &writer, RED);
    CHECK(blood_linux_video_publish(host, SLOT, writer.gen, index) == 0);
    CHECK(blood_linux_video_publish(host, SLOT, writer.gen, -1) == 0);
    CHECK(blood_linux_video_publish(host, SLOT, writer.gen, BUFFERS) == 0);
    CHECK(stats(host).published == 1);
    free_writer(&writer);
    blood_linux_close(host);
}

static void resize_keeps_the_old_picture(void) {
    uint64_t host = open_host();
    Writer small = open_writer(host, W, H);
    publish(host, &small, RED);
    present_app_scene(host);
    blood_ui_set_logical_size(host, W * 2, H * 2);
    Writer large = open_writer(host, W * 2, H * 2);
    CHECK(large.gen != small.gen);
    present_app_scene(host);
    CHECK(same(shown(host), RED));
    Writer larger = open_writer(host, W * 3, H * 3);
    present_app_scene(host);
    CHECK(same(shown(host), RED));
    publish(host, &larger, GREEN);
    present_app_scene(host);
    CHECK(same(shown(host), GREEN));
    free_writer(&small);
    free_writer(&large);
    free_writer(&larger);
    blood_linux_close(host);
}

static void resize_keeps_a_frame_that_was_still_waiting(void) {
    uint64_t host = open_host();
    Writer before = open_writer(host, W, H);
    publish(host, &before, RED);
    present_app_scene(host);
    publish(host, &before, BLUE);
    Writer after = open_writer(host, W * 2, H * 2);
    poll_ui(host, 0);
    CHECK(same(shown(host), BLUE));
    CHECK(stats(host).presented == 2);
    free_writer(&before);
    free_writer(&after);
    blood_linux_close(host);
}

static void stale_generation_is_ignored(void) {
    uint64_t host = open_host();
    Writer before = open_writer(host, W, H);
    int32_t index = blood_linux_video_acquire(host, SLOT, before.gen);
    fill(&before, index, RED);
    Writer after = open_writer(host, W, H);
    CHECK(blood_linux_video_acquire(host, SLOT, after.gen) == index);
    CHECK(blood_linux_video_publish(host, SLOT, before.gen, index) == 0);
    CHECK(blood_linux_video_acquire(host, SLOT, before.gen) == -1);
    CHECK(stats(host).published == 0);
    publish(host, &after, GREEN);
    present_app_scene(host);
    CHECK(same(shown(host), GREEN));
    free_writer(&before);
    free_writer(&after);
    blood_linux_close(host);
}

static void bad_calls_fail(void) {
    uint64_t host = open_host();
    int fds[BUFFERS] = {-1, -1, -1, -1};
    uint64_t size = 0;
    uint8_t uuid[16] = {0};
    UiVideoStats s;
    CHECK(blood_linux_video_open(0, SLOT, W, H, fds, &size, uuid) == 0);
    CHECK(blood_linux_video_open(host, 0, W, H, fds, &size, uuid) == 0);
    CHECK(blood_linux_video_open(host, UI_MAX_EXTERNAL + 1, W, H, fds, &size, uuid) == 0);
    CHECK(blood_linux_video_open(host, SLOT, 0, H, fds, &size, uuid) == 0);
    CHECK(blood_linux_video_open(host, SLOT, 1u << 20, H, fds, &size, uuid) == 0);
    CHECK(fds[0] == -1);
    CHECK(blood_linux_video_acquire(host, SLOT, 1) == -1);
    CHECK(blood_linux_video_publish(host, SLOT, 1, 0) == 0);
    CHECK(blood_linux_video_stats(host, SLOT, &s) == 0);
    CHECK(blood_linux_video_close(host, SLOT) == 0);
    Writer writer = open_writer(host, W, H);
    CHECK(blood_linux_video_open(host, SLOT + 1, W, H, fds, &size, uuid) == 0);
    CHECK(blood_linux_video_open(host, SLOT, 0, H, fds, &size, uuid) == 0);
    publish(host, &writer, RED);
    CHECK(blood_linux_video_close(host, SLOT) == 1);
    CHECK(blood_linux_video_acquire(host, SLOT, writer.gen) == -1);
    free_writer(&writer);
    blood_linux_close(host);
}

typedef struct {
    uint64_t host;
    Writer const *writer;
    atomic_bool stop;
} Racer;

static void *publish_without_pause(void *arg) {
    Racer *racer = arg;
    while (!atomic_load(&racer->stop)) {
        int32_t index = blood_linux_video_acquire(racer->host, SLOT, racer->writer->gen);
        if (index >= 0) blood_linux_video_publish(racer->host, SLOT, racer->writer->gen, index);
    }
    return NULL;
}

static void close_during_publish(void) {
    for (int round = 0; round < 12; round++) {
        uint64_t host = open_host();
        Writer writer = open_writer(host, W, H);
        for (int i = 0; i < BUFFERS; i++) fill(&writer, i, RED);
        Racer racer = {.host = host, .writer = &writer};
        pthread_t thread;
        pthread_create(&thread, NULL, publish_without_pause, &racer);
        for (int frame = 0; frame < 8; frame++) present_app_scene(host);
        CHECK(same(shown(host), RED));
        if (round % 2) CHECK(blood_linux_video_close(host, SLOT) == 1);
        blood_linux_close(host);
        atomic_store(&racer.stop, true);
        pthread_join(thread, NULL);
        free_writer(&writer);
    }
}

static void *publish_soon(void *arg) {
    Racer *racer = arg;
    usleep(50 * 1000);
    int32_t index = blood_linux_video_acquire(racer->host, SLOT, racer->writer->gen);
    blood_linux_video_publish(racer->host, SLOT, racer->writer->gen, index);
    return NULL;
}

static void waiting_ui_shows_new_frames_without_the_app(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    present_app_scene(host);
    for (int i = 0; i < BUFFERS; i++) fill(&writer, i, GREEN);
    Racer racer = {.host = host, .writer = &writer};
    pthread_t thread;
    pthread_create(&thread, NULL, publish_soon, &racer);
    uint64_t start = now_ms();
    CHECK(poll_ui(host, 300) == 0);
    CHECK(now_ms() - start >= 290);
    pthread_join(thread, NULL);
    CHECK(same(shown(host), GREEN));
    UiVideoStats s = stats(host);
    CHECK(s.presented == 1 && s.app_scenes == 1);
    free_writer(&writer);
    blood_linux_close(host);
}

static void *wake_soon(void *unused) {
    usleep(50 * 1000);
    blood_linux_wake_ui();
    return unused;
}

static void an_app_wake_still_ends_the_wait(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    pthread_t thread;
    pthread_create(&thread, NULL, wake_soon, NULL);
    uint64_t start = now_ms();
    CHECK(poll_ui(host, 2000) == 0);
    CHECK(now_ms() - start < 1000);
    pthread_join(thread, NULL);
    free_writer(&writer);
    blood_linux_close(host);
}

static void an_old_layout_is_not_redrawn_at_a_new_size(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    publish(host, &writer, RED);
    present_app_scene(host);
    blood_ui_set_logical_size(host, W * 2, H * 2);
    publish(host, &writer, GREEN);
    poll_ui(host, 0);
    CHECK(stats(host).presented == 1);
    present_app_scene(host);
    CHECK(stats(host).presented == 2);
    CHECK(same(shown(host), GREEN));
    free_writer(&writer);
    blood_linux_close(host);
}

static void count_hook(void *calls, void *device, void *encoder, void *target, uint32_t w, uint32_t h) {
    (void)device, (void)encoder, (void)target, (void)w, (void)h;
    ++*(int *)calls;
}

static void a_hooked_scene_is_not_redrawn(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    int calls = 0;
    CHECK(blood_linux_post_next(host, count_hook, &calls) == 1);
    publish(host, &writer, RED);
    present_app_scene(host);
    CHECK(calls == 1);
    publish(host, &writer, GREEN);
    poll_ui(host, 0);
    CHECK(stats(host).presented == 1);
    present_app_scene(host);
    CHECK(stats(host).presented == 2);
    CHECK(blood_linux_post_next(host, count_hook, &calls) == 1);
    publish(host, &writer, BLUE);
    poll_ui(host, 0);
    CHECK(calls == 1 && stats(host).presented == 2);
    present_app_scene(host);
    CHECK(calls == 2 && stats(host).presented == 3);
    free_writer(&writer);
    blood_linux_close(host);
}

static void nothing_is_drawn_while_idle(void) {
    uint64_t host = open_host();
    Writer writer = open_writer(host, W, H);
    publish(host, &writer, RED);
    present_app_scene(host);
    UiVideoStats before = stats(host);
    uint64_t start = now_ms();
    CHECK(poll_ui(host, 2000) == 0);
    CHECK(now_ms() - start >= 1990);
    UiVideoStats after = stats(host);
    CHECK(memcmp(&before, &after, sizeof before) == 0);
    free_writer(&writer);
    blood_linux_close(host);
}

static void old_generations_are_freed(void) {
    uint64_t host = open_host();
    uint64_t kib_before = 0;
    int fds_before = 0;
    for (int i = 0; i < 8; i++) {
        Writer writer = open_writer(host, 1920, 1080);
        publish(host, &writer, RED);
        present_app_scene(host);
        free_writer(&writer);
        glFinish();
        if (i == 1) {
            kib_before = gpu_kib();
            fds_before = open_fds();
        }
    }
    if (kib_before == 0) fprintf(stderr, "skipped: driver does not report GPU memory\n");
    // One generation is about 32 MiB; a leak would hold six more.
    CHECK(gpu_kib() < kib_before + 40 * 1024);
    CHECK(open_fds() == fds_before);
    blood_linux_close(host);
}

static uint64_t open_window(void) {
    uint64_t host = blood_linux_open_kind(W, H, (uint8_t const *)"test", 4, 0);
    if (!host) {
        fprintf(stderr, "no window on the mock compositor\n");
        exit(1);
    }
    // wgpu probes its own EGL backend on this thread and leaves no context current.
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
    return host;
}

static void a_window_shows_at_most_one_frame_per_refresh(void) {
    Compositor *compositor = start_compositor();
    uint64_t host = open_window();
    Writer writer = open_writer(host, W, H);
    present_app_scene(host);
    for (int i = 0; i < 120; i++) {
        publish(host, &writer, i % 2 ? RED : GREEN);
        CHECK(poll_ui(host, 4) == 0);
    }
    poll_ui(host, 100);
    UiVideoStats s = stats(host);
    CHECK(s.published == 120 && s.published == s.presented + s.replaced);
    CHECK(s.presented >= 15 && s.replaced > 0);
    CHECK(s.app_scenes == 1);
    free_writer(&writer);
    blood_linux_close(host);
    stop_compositor(compositor);
}

static void a_hidden_window_never_blocks(void) {
    Compositor *compositor = start_compositor();
    uint64_t host = open_window();
    Writer writer = open_writer(host, W, H);
    present_app_scene(host);
    poll_ui(host, 100);
    atomic_store(&compositor->shows_frames, false);
    publish(host, &writer, RED);
    poll_ui(host, 0);
    uint64_t presented = stats(host).presented;
    for (int i = 0; i < 40; i++) {
        publish(host, &writer, GREEN);
        uint64_t start = now_ms();
        CHECK(poll_ui(host, 5) == 0);
        CHECK(now_ms() - start < 90); // a present that waits for the display takes 100
    }
    CHECK(stats(host).presented == presented);
    atomic_store(&compositor->shows_frames, true);
    poll_ui(host, 100);
    UiVideoStats s = stats(host);
    CHECK(s.presented == presented + 1 && s.app_scenes == 1);
    atomic_store(&compositor->shows_frames, false);
    publish(host, &writer, RED);
    poll_ui(host, 0);
    free_writer(&writer);
    blood_linux_close(host);
    stop_compositor(compositor);
}

static void an_old_scene_is_not_redrawn_after_hiding(void) {
    Compositor *compositor = start_compositor();
    uint64_t host = open_window();
    Writer writer = open_writer(host, W, H);
    publish(host, &writer, RED);
    present_app_scene(host);
    poll_ui(host, 100);
    CHECK(blood_linux_set_visible(host, 0) == 1);
    publish(host, &writer, GREEN);
    CHECK(blood_linux_set_visible(host, 1) == 1);
    poll_ui(host, 50);
    CHECK(stats(host).presented == 1);
    present_app_scene(host);
    CHECK(stats(host).presented == 2);
    free_writer(&writer);
    blood_linux_close(host);
    stop_compositor(compositor);
}

int main(void) {
    // Mesa's cache writer thread opens files at any moment, which would break the fd counts.
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    open_gl();
    published_colour_is_shown();
    nothing_is_shown_before_the_first_publish();
    newest_frame_wins();
    never_hands_out_a_visible_buffer();
    only_an_acquired_buffer_can_be_published();
    resize_keeps_the_old_picture();
    resize_keeps_a_frame_that_was_still_waiting();
    stale_generation_is_ignored();
    bad_calls_fail();
    close_during_publish();
    waiting_ui_shows_new_frames_without_the_app();
    an_app_wake_still_ends_the_wait();
    an_old_layout_is_not_redrawn_at_a_new_size();
    a_hooked_scene_is_not_redrawn();
    nothing_is_drawn_while_idle();
    old_generations_are_freed();
    a_window_shows_at_most_one_frame_per_refresh();
    a_hidden_window_never_blocks();
    an_old_scene_is_not_redrawn_after_hiding();
    return failures != 0;
}
