#include <EGL/egl.h>
#include <errno.h>
#include <poll.h>
#include <mpv/client.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>

#define SLOT 1u
#define W 320u
#define H 180u

#include "engine.h"
#include "headless_host.h"
#include "native.h"

#define GL_EXTENSIONS 0x1F03
#define GL_DEVICE_UUID_EXT 0x9597
#define GL_WAIT_FAILED 0x911D

static char clip[300], halves[300];

// The engine's calls to these are redirected here by the linker, to fake what a machine lacks and to
// see which size each frame was drawn at.
static unsigned long fake_api_version;
static bool hide_memory_fd, other_gpu, no_threads;
static atomic_bool gl_broken;
static struct {
    uint64_t gen;
    uint32_t w, h;
} opened[256];
static atomic_uint opened_count;
static _Atomic uint64_t last_gen;

unsigned long __real_mpv_client_api_version(void);
unsigned long __wrap_mpv_client_api_version(void) {
    return fake_api_version ? fake_api_version : __real_mpv_client_api_version();
}

static uint8_t const *(*real_get_stringi)(unsigned name, unsigned index);
static uint8_t const *get_stringi(unsigned name, unsigned index) {
    uint8_t const *text = real_get_stringi(name, index);
    bool hidden = name == GL_EXTENSIONS && text && strcmp((char const *)text, "GL_EXT_memory_object_fd") == 0;
    return hidden ? (uint8_t const *)"GL_hidden" : text;
}

static void get_other_uuid(unsigned name, unsigned index, uint8_t *data) {
    (void)index;
    if (name == GL_DEVICE_UUID_EXT) memset(data, 0xee, 16);
}

struct __GLsync;
static unsigned (*real_client_wait_sync)(struct __GLsync *sync, unsigned flags, uint64_t timeout);
static unsigned client_wait_sync(struct __GLsync *sync, unsigned flags, uint64_t timeout) {
    return atomic_load(&gl_broken) ? GL_WAIT_FAILED : real_client_wait_sync(sync, flags, timeout);
}

int __real_pthread_create(pthread_t *, pthread_attr_t const *, void *(*)(void *), void *);
int __wrap_pthread_create(pthread_t *thread, pthread_attr_t const *attr, void *(*run)(void *), void *data) {
    if (!no_threads) return __real_pthread_create(thread, attr, run, data);
    *thread = (pthread_t)0xdead0; // glibc also leaves a dangling id behind
    return EAGAIN;
}

typedef void (*Proc)(void);
Proc __real_eglGetProcAddress(char const *name);
Proc __wrap_eglGetProcAddress(char const *name) {
    Proc real = __real_eglGetProcAddress(name);
    if (hide_memory_fd && strcmp(name, "glGetStringi") == 0) {
        real_get_stringi = (uint8_t const *(*)(unsigned, unsigned))real;
        return (Proc)get_stringi;
    }
    if (strcmp(name, "glClientWaitSync") == 0) {
        real_client_wait_sync = (unsigned (*)(struct __GLsync *, unsigned, uint64_t))real;
        return (Proc)client_wait_sync;
    }
    if (other_gpu && strcmp(name, "glGetUnsignedBytei_vEXT") == 0) return (Proc)get_other_uuid;
    return real;
}

uint64_t __real_blood_linux_video_open(uint64_t, uint32_t, uint32_t, uint32_t, int *, uint64_t *, uint8_t *);
uint64_t __wrap_blood_linux_video_open(uint64_t host, uint32_t slot, uint32_t w, uint32_t h, int *fds, uint64_t *size, uint8_t *uuid) {
    uint64_t gen = __real_blood_linux_video_open(host, slot, w, h, fds, size, uuid);
    unsigned i = atomic_load(&opened_count) % 256;
    opened[i].gen = gen, opened[i].w = w, opened[i].h = h;
    atomic_fetch_add(&opened_count, 1);
    return gen;
}

uint64_t __real_blood_linux_video_publish(uint64_t, uint32_t, uint64_t, int32_t);
uint64_t __wrap_blood_linux_video_publish(uint64_t host, uint32_t slot, uint64_t gen, int32_t index) {
    uint64_t ok = __real_blood_linux_video_publish(host, slot, gen, index);
    if (ok) atomic_store(&last_gen, gen);
    return ok;
}

static uint8_t const *shown(uint64_t host) {
    static uint8_t pixels[W * H * 4];
    CHECK(blood_linux_read_pixels(host, pixels, sizeof pixels) == W * H * 4);
    return pixels;
}

static uint64_t published(uint64_t host) {
    UiVideoStats out = {0};
    CHECK(blood_linux_video_stats(host, SLOT, &out) == 1);
    return out.published;
}

static void run_ui(uint64_t host, uint64_t ms) {
    HostEvent events[8];
    uint64_t end = now_ms() + ms;
    for (uint64_t now; (now = now_ms()) < end;) blood_linux_poll(host, end - now, events, 8);
}

static uint64_t open_engine(uint64_t host) {
    uint64_t e = bleedeo_engine_open(host, SLOT);
    if (!e) {
        uint8_t why[300];
        int32_t len = bleedeo_engine_last_error(why, sizeof why);
        fprintf(stderr, "no engine: %.*s\n", len < 300 ? len : 300, why);
        exit(1);
    }
    return e;
}

static int32_t command(uint64_t e, char const *json) {
    return bleedeo_engine_command(e, (uint8_t const *)json, strlen(json));
}

static int32_t set(uint64_t e, char const *name, char const *value) {
    return bleedeo_engine_set(e, (uint8_t const *)name, strlen(name), (uint8_t const *)value, strlen(value));
}

static void load(uint64_t e, char const *path) {
    char json[400];
    snprintf(json, sizeof json, "[\"loadfile\", \"%s\"]", path);
    CHECK(command(e, json) == 0);
}

// Runs the UI until an event contains `text`, and answers that event, or "" after five seconds.
static char const *wait_for(uint64_t host, uint64_t e, char const *text) {
    static char event[1024];
    for (uint64_t end = now_ms() + 5000; now_ms() < end; run_ui(host, 5)) {
        for (int32_t len; (len = bleedeo_engine_next_event(e, (uint8_t *)event, sizeof event - 1)) > 0;) {
            event[len] = 0;
            if (strstr(event, text)) return event;
        }
    }
    fprintf(stderr, "never saw %s\n", text);
    failures++;
    return "";
}

static void wait_published(uint64_t host, uint64_t count) {
    for (uint64_t end = now_ms() + 5000; now_ms() < end && published(host) < count;) run_ui(host, 5);
    CHECK(published(host) >= count);
    run_ui(host, 10); // the last one may still be waiting for the window to show it
}

static void close_all(uint64_t host, uint64_t e) {
    uint64_t start = now_ms();
    bleedeo_engine_close(e);
    CHECK(now_ms() - start < 1000);
    blood_linux_close(host);
}

static void plays(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    CHECK(published(host) == 0);
    load(e, clip);
    wait_for(host, e, "\"file-loaded\"");
    wait_published(host, 20);
    UiVideoStats s;
    blood_linux_video_stats(host, SLOT, &s);
    CHECK(s.presented > 0 && s.app_scenes == 1);
    close_all(host, e);
}

static void the_picture_is_upright_and_keeps_its_colours(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    CHECK(set(e, "pause", "yes") == 0);
    load(e, halves);
    wait_published(host, 1);
    run_ui(host, 200);
    uint8_t const *bgra = shown(host);
    uint8_t const *top = bgra + (H / 4 * W + W / 2) * 4, *bottom = bgra + (H * 3 / 4 * W + W / 2) * 4;
    CHECK(top[2] > 245 && top[1] < 10 && top[0] < 10);
    CHECK(bottom[2] < 10 && bottom[1] < 10 && bottom[0] > 245);
    close_all(host, e);
}

static void seek_while_paused_publishes(void) {
    static uint8_t first[W * H * 4], second[W * H * 4];
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    CHECK(set(e, "pause", "yes") == 0);
    load(e, clip);
    wait_for(host, e, "\"playback-restart\"");
    run_ui(host, 300);
    memcpy(first, shown(host), sizeof first);

    uint64_t before = published(host);
    CHECK(command(e, "[\"seek\", 1, \"absolute+exact\"]") == 0);
    wait_published(host, before + 1);
    memcpy(second, shown(host), sizeof second);
    CHECK(memcmp(first, second, sizeof first) != 0);
    // mpv draws the same picture once more, up to 200 ms after a seek.
    run_ui(host, 500);
    CHECK(memcmp(second, shown(host), sizeof second) == 0);
    uint64_t after = published(host);
    CHECK(after <= before + 2);
    run_ui(host, 1000);
    CHECK(published(host) == after);

    CHECK(command(e, "[\"seek\", 0, \"absolute+exact\"]") == 0);
    wait_for(host, e, "\"playback-restart\"");
    run_ui(host, 300);
    CHECK(memcmp(first, shown(host), sizeof first) == 0);
    close_all(host, e);
}

static void resize_to(uint64_t host, uint64_t e, uint32_t w, uint32_t h) {
    blood_ui_set_logical_size(host, w, h);
    bleedeo_engine_resize(e);
    present_app_scene(host);
}

static void check_last_size(uint32_t w, uint32_t h) {
    uint64_t gen = atomic_load(&last_gen);
    bool found = false;
    for (int i = 0; i < 256; i++) {
        if (opened[i].gen != gen || !gen) continue;
        found = true;
        CHECK(opened[i].w == w && opened[i].h == h);
    }
    CHECK(found);
}

static void resize_during_playback(void) {
    memset(opened, 0, sizeof opened);
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    load(e, clip);
    wait_published(host, 1);
    for (uint32_t i = 1; i <= 50; i++) {
        resize_to(host, e, W + i * 7, H + i * 5);
        run_ui(host, 40);
    }
    run_ui(host, 200);
    check_last_size(W + 350, H + 250);
    unsigned count = atomic_load(&opened_count);
    bleedeo_engine_resize(e);
    CHECK(atomic_load(&opened_count) == count);
    close_all(host, e);
}

static void resize_while_paused_redraws(void) {
    memset(opened, 0, sizeof opened);
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    CHECK(set(e, "pause", "yes") == 0);
    load(e, clip);
    wait_for(host, e, "\"playback-restart\"");
    run_ui(host, 300);
    resize_to(host, e, W * 2, H * 2);
    run_ui(host, 300);
    check_last_size(W * 2, H * 2);
    uint64_t count = published(host);
    run_ui(host, 500);
    CHECK(published(host) == count);
    close_all(host, e);
}

static void nothing_is_drawn_while_paused(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    load(e, clip);
    wait_published(host, 5);
    CHECK(command(e, "[\"cycle\", \"pause\"]") == 0);
    run_ui(host, 500);
    UiVideoStats before, after;
    blood_linux_video_stats(host, SLOT, &before);
    run_ui(host, 2000);
    blood_linux_video_stats(host, SLOT, &after);
    CHECK(memcmp(&before, &after, sizeof before) == 0);
    close_all(host, e);
}

// Nothing presents the frames of a hidden window, and that must not slow the player down.
static void playback_goes_on_while_nothing_is_presented(void) {
    uint64_t host = open_host(), e = open_engine(host);
    load(e, clip);
    uint64_t end = now_ms() + 5000;
    while (published(host) == 0 && now_ms() < end) usleep(1000);
    uint64_t start = published(host);
    usleep(1000 * 1000);
    CHECK(published(host) - start >= 24); // the clip has 30 a second
    close_all(host, e);
}

static BleedeoStats stats(uint64_t e) {
    BleedeoStats s;
    bleedeo_engine_stats(e, &s);
    return s;
}

static void a_jump_ends_with_the_first_new_picture(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    CHECK(set(e, "pause", "yes") == 0);
    load(e, clip);
    wait_for(host, e, "\"playback-restart\"");
    run_ui(host, 300);

    bleedeo_engine_time_jump(e);
    uint64_t before = published(host);
    CHECK(set(e, "video-zoom", "0.1") == 0);
    wait_published(host, before + 1);
    run_ui(host, 100);
    CHECK(stats(e).jump_ns == 0);

    int64_t sent = bleedeo_engine_time_jump(e);
    CHECK(command(e, "[\"seek\", 1, \"absolute+exact\"]") == 0);
    run_ui(host, 500);
    BleedeoStats jumped = stats(e);
    CHECK(jumped.jump_ns > sent && jumped.jump_ns < jumped.now_ns);
    CHECK(set(e, "video-zoom", "0") == 0);
    run_ui(host, 300);
    CHECK(stats(e).jump_ns == jumped.jump_ns);

    CHECK(set(e, "loop-file", "inf") == 0 && set(e, "pause", "no") == 0);
    CHECK(command(e, "[\"seek\", 0, \"absolute+keyframes\"]") == 0);
    run_ui(host, 300);
    bleedeo_engine_time_jump(e);
    before = published(host);
    run_ui(host, 300);
    CHECK(published(host) > before + 4);
    CHECK(stats(e).jump_ns == 0);
    sent = bleedeo_engine_time_jump(e);
    CHECK(command(e, "[\"seek\", 0, \"absolute+keyframes\"]") == 0);
    run_ui(host, 300);
    CHECK(stats(e).jump_ns > sent);
    close_all(host, e);
}

static void a_jump_that_is_not_presented_has_no_end(void) {
    uint64_t host = open_host(), e = open_engine(host);
    load(e, clip);
    wait_published(host, 5);
    bleedeo_engine_time_jump(e);
    CHECK(command(e, "[\"seek\", 0, \"absolute+keyframes\"]") == 0);
    uint64_t before = published(host);
    usleep(500 * 1000);
    CHECK(published(host) > before);
    CHECK(stats(e).jump_ns == 0);
    present_app_scene(host);
    run_ui(host, 100);
    CHECK(stats(e).jump_ns > 0);
    close_all(host, e);
}

static void playback_is_counted(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    BleedeoStats first = stats(e);
    CHECK(first.w == 0 && first.h == 0 && first.fps == 0 && first.drops == 0);
    CHECK(set(e, "loop-file", "inf") == 0);
    load(e, clip);
    wait_published(host, 20);
    BleedeoStats s = stats(e);
    CHECK(s.w == W && s.h == H && s.fps == 30);
    CHECK(s.presented >= 15 && s.app_scenes == 1);
    CHECK(s.cpu_ns > first.cpu_ns && s.now_ns > first.now_ns);
    // A stalled window leaves mpv's pictures without a taker.
    usleep(1000 * 1000);
    BleedeoStats late = stats(e);
    CHECK(late.replaced + late.drops > s.replaced + s.drops);
    CHECK(s.unshown_ns < 300 * 1000000ll && late.unshown_ns > 800 * 1000000ll);
    run_ui(host, 200);
    stats(e);
    run_ui(host, 200);
    CHECK(stats(e).unshown_ns < 100 * 1000000ll);
    close_all(host, e);
}

static void a_late_present_ends_the_wait_for_it(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    CHECK(set(e, "pause", "yes") == 0);
    load(e, clip);
    wait_for(host, e, "\"playback-restart\"");
    run_ui(host, 300);
    stats(e);
    uint64_t before = published(host);
    CHECK(set(e, "video-zoom", "0.1") == 0);
    for (uint64_t end = now_ms() + 5000; now_ms() < end && published(host) == before;) usleep(1000);
    usleep(200 * 1000);
    run_ui(host, 1000);
    int64_t unshown = stats(e).unshown_ns;
    CHECK(unshown > 100 * 1000000ll && unshown < 600 * 1000000ll);
    close_all(host, e);
}

static int settled(char const *path, int most) {
    int count = entries(path);
    for (int i = 0; i < 100 && count > most; i++, count = entries(path)) usleep(10 * 1000);
    return count;
}

static void close_during_playback(void) {
    int threads = 0, fds = 0;
    for (int round = 0; round < 6; round++) {
        uint64_t host = open_host();
        int before = entries("/proc/self/task");
        uint64_t e = open_engine(host);
        present_app_scene(host);
        load(e, clip);
        if (round != 1) wait_published(host, (uint64_t)round * 3);
        uint64_t start = now_ms();
        bleedeo_engine_close(e);
        CHECK(now_ms() - start < 1000);
        CHECK(settled("/proc/self/task", before) <= before);
        blood_linux_close(host);
        if (round == 1) {
            threads = entries("/proc/self/task");
            fds = open_fds();
        }
    }
    CHECK(settled("/proc/self/task", threads) <= threads);
    CHECK(settled("/proc/self/fd", fds) <= fds);
}

static void missing_file(void) {
    uint64_t host = open_host(), e = open_engine(host);
    load(e, "/nowhere/a \\\"quoted\\\" \\u00e9 \\ud83c\\udfac.mkv");
    char const *event = wait_for(host, e, "\"end-file\"");
    CHECK(strstr(event, "\"reason\":\"error\""));
    CHECK(strstr(event, "\"file_error\":\""));
    CHECK(strstr(event, "\"path\":\"/nowhere/a \\\"quoted\\\" é 🎬.mkv\""));
    load(e, clip);
    wait_for(host, e, "\"file-loaded\"");
    close_all(host, e);
}

static void a_path_that_is_not_utf8_still_gives_valid_events(void) {
    uint64_t host = open_host(), e = open_engine(host);
    load(e, "/nowhere/\xff\xc3.mkv");
    CHECK(strstr(wait_for(host, e, "\"end-file\""), "\"path\":\"/nowhere/\uFFFD\uFFFD.mkv\""));
    close_all(host, e);
}

static void events_wake_the_fd_and_wait_for_a_big_enough_buffer(void) {
    uint64_t host = open_host(), e = open_engine(host);
    uint8_t buf[1024];
    while (bleedeo_engine_next_event(e, buf, sizeof buf) > 0) {}
    load(e, "/nowhere/file.mkv");
    struct pollfd fd = {.fd = bleedeo_engine_event_fd(e), .events = POLLIN};
    int32_t len = 0;
    for (int i = 0; i < 100 && len == 0; i++) {
        CHECK(poll(&fd, 1, 5000) == 1);
        len = bleedeo_engine_next_event(e, buf, 3);
    }
    CHECK(len < -3);
    CHECK(bleedeo_engine_next_event(e, buf, sizeof buf) == -len);
    CHECK(buf[0] == '{' && buf[-len - 1] == '}');
    close_all(host, e);
}

static void bad_commands_are_refused(void) {
    uint64_t host = open_host(), e = open_engine(host);
    char const *const bad[] = {"", "[", "[]", "{}", "[\"a\"", "[\"a\",]", "[\"a\" \"b\"]", "[\"a\"] x", "[\"\\u12\"]",
                               "[\"\\ud800\"]", "[\"\\u0000\"]", "[\"\\x\"]", "[null]", "[[\"a\"]]", "[tru]", "[\"seek\", 1-]"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        if (command(e, bad[i]) >= 0) {
            fprintf(stderr, "accepted %s\n", bad[i]);
            failures++;
        }
    }
    CHECK(command(e, "[\"no-such-command\"]") < 0);
    CHECK(command(e, " [ \"set\" , \"speed\" , 1.5e0 ] ") == 0);
    CHECK(command(e, "[\"set\", \"mute\", true]") == 0);
    CHECK(command(e, "[\"set\", \"aid\", \"no\"]") == 0);
    CHECK(command(e, "[\"frame-step\", 1, \"play\"]") == 0);
    CHECK(command(e, "[\"frame-step\", -2, \"seek\"]") == 0);
    CHECK(command(e, "[\"seek\", 5]") == 0);
    CHECK(strstr(wait_for(host, e, "\"command-failed\""), "\"error\":\""));
    CHECK(set(e, "no-such-property", "1") < 0 || *wait_for(host, e, "\"command-failed\""));
    close_all(host, e);
}

static void hardware_decoding_is_reported(void) {
    uint64_t host = open_host(), e = open_engine(host);
    load(e, clip);
    CHECK(strstr(wait_for(host, e, "\"hwdec-current\",\"data\""), "\"data\":\"vaapi\""));
    close_all(host, e);
    setenv("LIBVA_DRIVER_NAME", "missing", 1);
    host = open_host(), e = open_engine(host);
    present_app_scene(host);
    load(e, clip);
    CHECK(strstr(wait_for(host, e, "\"hwdec-current\",\"data\""), "\"data\":\"no\""));
    wait_published(host, 5);
    unsetenv("LIBVA_DRIVER_NAME");
    close_all(host, e);
}

// Runs the UI for `ms` and keeps the last event for each property.
#define PROPERTIES 11
static char last_value[PROPERTIES][512];
static char const *const properties[PROPERTIES] = {"path", "time-pos", "duration", "pause", "seeking", "volume", "mute", "speed", "hwdec-current", "track-list", "eof-reached"};

static void collect(uint64_t host, uint64_t e, uint64_t ms) {
    char event[4096], name[64];
    memset(last_value, 0, sizeof last_value);
    for (uint64_t end = now_ms() + ms; now_ms() < end; run_ui(host, 5)) {
        for (int32_t len; (len = bleedeo_engine_next_event(e, (uint8_t *)event, sizeof event - 1)) > 0;) {
            event[len] = 0;
            for (int i = 0; i < PROPERTIES; i++) {
                snprintf(name, sizeof name, "\"name\":\"%s\"", properties[i]);
                if (strstr(event, name)) snprintf(last_value[i], sizeof last_value[i], "%s", event);
            }
        }
    }
}

static char const *value_of(char const *property) {
    for (int i = 0; i < PROPERTIES; i++) {
        if (strcmp(properties[i], property) == 0) return last_value[i];
    }
    return "";
}

static void the_player_state_is_reported(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    CHECK(set(e, "volume", "40") == 0 && set(e, "mute", "yes") == 0 && set(e, "speed", "0.5") == 0);
    load(e, clip);
    collect(host, e, 1000);
    CHECK(strstr(value_of("path"), "clip.mkv\""));
    CHECK(strstr(value_of("duration"), "\"data\":\"2.0"));
    CHECK(strstr(value_of("time-pos"), "\"data\":\"0."));
    CHECK(strstr(value_of("pause"), "\"data\":\"no\""));
    CHECK(strstr(value_of("seeking"), "\"data\":\"no\""));
    CHECK(strstr(value_of("volume"), "\"data\":\"40"));
    CHECK(strstr(value_of("mute"), "\"data\":\"yes\""));
    CHECK(strstr(value_of("speed"), "\"data\":\"0.5"));
    CHECK(strstr(value_of("track-list"), "\\\"type\\\":\\\"video\\\""));
    CHECK(command(e, "[\"stop\"]") == 0);
    collect(host, e, 500);
    CHECK(*value_of("duration") && !strstr(value_of("duration"), "\"data\""));
    close_all(host, e);
}

static void the_end_can_be_left_again(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    load(e, clip);
    wait_published(host, 5);
    collect(host, e, 200);
    CHECK(command(e, "[\"seek\", 10, \"absolute+exact\"]") == 0);
    collect(host, e, 1000);
    CHECK(strstr(value_of("eof-reached"), "\"data\":\"yes\""));
    CHECK(!*value_of("pause"));
    CHECK(command(e, "[\"seek\", 0, \"absolute+exact\"]") == 0);
    collect(host, e, 1000);
    CHECK(strstr(value_of("eof-reached"), "\"data\":\"no\""));
    CHECK(!*value_of("pause"));
    char const *pos = strstr(value_of("time-pos"), "\"data\":\"");
    double at = pos ? atof(pos + strlen("\"data\":\"")) : 0;
    CHECK(at > 0.2 && at < 1.5);
    close_all(host, e);
}

static void a_burst_of_jumps_leaves_no_backlog(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    CHECK(set(e, "pause", "yes") == 0);
    load(e, clip);
    wait_for(host, e, "\"playback-restart\"");
    collect(host, e, 300);
    uint64_t before = published(host);
    for (int i = 0; i < 15; i++) CHECK(command(e, "[\"seek\", 0.1, \"relative+exact\"]") == 0);
    collect(host, e, 1000);
    CHECK(strstr(value_of("seeking"), "\"data\":\"no\""));
    char const *pos = strstr(value_of("time-pos"), "\"data\":\"");
    double at = pos ? atof(pos + strlen("\"data\":\"")) : 0;
    CHECK(at > 1.4 && at < 1.6);
    uint64_t after = published(host);
    CHECK(after > before);
    run_ui(host, 500);
    CHECK(published(host) == after);
    if (failures) fprintf(stderr, "at %f after %d pictures\n", at, (int)(after - before));
    close_all(host, e);
}

// The position changes with every frame, and each wakeup makes the window redraw its controls.
static void playing_wakes_the_window_only_so_often(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    load(e, clip);
    wait_published(host, 5);
    struct pollfd fd = {.fd = bleedeo_engine_event_fd(e), .events = POLLIN};
    uint8_t buf[4096];
    int wakeups = 0;
    for (uint64_t end = now_ms() + 1000; now_ms() < end; run_ui(host, 1)) {
        if (poll(&fd, 1, 0) != 1) continue;
        wakeups++;
        while (bleedeo_engine_next_event(e, buf, sizeof buf) > 0) {}
    }
    CHECK(wakeups >= 5 && wakeups <= 11);
    if (failures) fprintf(stderr, "%d wakeups\n", wakeups);
    close_all(host, e);
}

static void broken_drawing_is_fatal(void) {
    uint64_t host = open_host(), e = open_engine(host);
    present_app_scene(host);
    load(e, clip);
    wait_published(host, 5);
    atomic_store(&gl_broken, true);
    CHECK(strstr(wait_for(host, e, "\"fatal\""), "\"error\":\"OpenGL"));
    atomic_store(&gl_broken, false);
    close_all(host, e);
}

static void check_open_fails(uint64_t host, char const *first, char const *second) {
    uint8_t small[] = "....";
    char why[400] = "";
    CHECK(bleedeo_engine_open(host, SLOT) == 0);
    int32_t len = bleedeo_engine_last_error((uint8_t *)why, sizeof why - 1);
    if (len <= 3 || !strstr(why, first) || !strstr(why, second)) {
        fprintf(stderr, "unhelpful message: %s\n", why);
        failures++;
    }
    CHECK(bleedeo_engine_last_error(small, 3) == len && small[3] == '.');
}

static void unsupported_machines_get_a_reason(void) {
    uint64_t host = open_host();
    char needed[32];
    snprintf(needed, sizeof needed, "%lu.%lu", MPV_CLIENT_API_VERSION >> 16, MPV_CLIENT_API_VERSION & 0xffff);
    fake_api_version = MPV_MAKE_VERSION(3, 1);
    check_open_fails(host, "3.1", needed);
    fake_api_version = MPV_MAKE_VERSION(2, 0);
    check_open_fails(host, "2.0", needed);
    fake_api_version = 0;
    hide_memory_fd = true;
    check_open_fails(host, "OpenGL", "GL_EXT_memory_object_fd");
    int fds = open_fds(); // the window has made its own by now
    hide_memory_fd = false;
    other_gpu = true;
    check_open_fails(host, "different GPUs", "OpenGL");
    other_gpu = false;
    no_threads = true;
    check_open_fails(host, "render thread", "");
    no_threads = false;
    char *wayland = strdup(getenv("WAYLAND_DISPLAY"));
    setenv("WAYLAND_DISPLAY", "nowhere", 1);
    check_open_fails(host, "Wayland", "");
    setenv("WAYLAND_DISPLAY", wayland, 1);
    free(wayland);
    CHECK(settled("/proc/self/fd", fds) <= fds);
    uint64_t e = open_engine(host);
    close_all(host, e);
    check_open_fails(0, "window", "");
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    snprintf(clip, sizeof clip, "%s/clip.mkv", argv[1]);
    snprintf(halves, sizeof halves, "%s/halves.mkv", argv[1]);
    if (!getenv("WAYLAND_DISPLAY")) {
        fprintf(stderr, "needs a Wayland session\n");
        return 1;
    }
    // Mesa's cache writer thread opens files at any moment, which would break the fd counts.
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    plays();
    the_picture_is_upright_and_keeps_its_colours();
    seek_while_paused_publishes();
    resize_during_playback();
    resize_while_paused_redraws();
    nothing_is_drawn_while_paused();
    playback_goes_on_while_nothing_is_presented();
    a_jump_ends_with_the_first_new_picture();
    a_jump_that_is_not_presented_has_no_end();
    playback_is_counted();
    a_late_present_ends_the_wait_for_it();
    close_during_playback();
    missing_file();
    a_path_that_is_not_utf8_still_gives_valid_events();
    events_wake_the_fd_and_wait_for_a_big_enough_buffer();
    bad_commands_are_refused();
    hardware_decoding_is_reported();
    the_player_state_is_reported();
    the_end_can_be_left_again();
    a_burst_of_jumps_leaves_no_backlog();
    playing_wakes_the_window_only_so_often();
    broken_drawing_is_fatal();
    unsupported_machines_get_a_reason();
    return failures != 0;
}
