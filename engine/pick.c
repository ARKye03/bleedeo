#include "engine.h"

#include <gio/gio.h>
#include <string.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define REQUEST_PATH "/org/freedesktop/portal/desktop/request/"

typedef struct {
    GMainLoop *loop;
    char *path;
    gboolean failed;
} Pick;

static void on_response(GDBusConnection *bus, const char *sender, const char *object, const char *interface,
                        const char *signal, GVariant *args, gpointer data) {
    (void)bus, (void)sender, (void)object, (void)interface, (void)signal;
    Pick *pick = data;
    guint32 response = 2;
    g_autoptr(GVariant) results = NULL;
    g_autofree const char **uris = NULL;
    if (g_variant_is_of_type(args, G_VARIANT_TYPE("(ua{sv})"))) g_variant_get(args, "(u@a{sv})", &response, &results);
    if (response == 0 && g_variant_lookup(results, "uris", "^a&s", &uris) && uris[0])
        pick->path = g_filename_from_uri(uris[0], NULL, NULL);
    pick->failed = response > 1 || (response == 0 && !pick->path);
    g_main_loop_quit(pick->loop);
}

static void on_vanished(GDBusConnection *bus, const char *name, gpointer data) {
    (void)bus, (void)name;
    Pick *pick = data;
    pick->failed = TRUE;
    g_main_loop_quit(pick->loop);
}

static GVariant *open_file_args(const char *token) {
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "filters",
                          g_variant_new_parsed("[('Videos', [(uint32 1, 'video/*')]), ('All files', [(uint32 0, '*')])]"));
    return g_variant_new("(ssa{sv})", "", "Open a video", &options);
}

int32_t bleedeo_engine_pick(uint8_t *buf, size_t cap) {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return -1;

    // The answer can beat the call's reply, so subscribe first, to the path the portal will use.
    g_autofree char *token = g_strdup_printf("bleedeo%u", g_random_int());
    g_autofree char *sender = g_strdelimit(g_strdup(g_dbus_connection_get_unique_name(bus) + 1), ".", '_');
    g_autofree char *request = g_strconcat(REQUEST_PATH, sender, "/", token, NULL);
    Pick pick = {.loop = g_main_loop_new(NULL, FALSE)};
    guint answer = g_dbus_connection_signal_subscribe(bus, PORTAL, "org.freedesktop.portal.Request", "Response", request,
                                                      NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_response, &pick, NULL);
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, PORTAL, "/org/freedesktop/portal/desktop", "org.freedesktop.portal.FileChooser", "OpenFile",
        open_file_args(token), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
    if (reply) {
        guint watch = g_bus_watch_name_on_connection(bus, PORTAL, G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, on_vanished, &pick, NULL);
        g_main_loop_run(pick.loop);
        g_bus_unwatch_name(watch);
    }
    g_dbus_connection_signal_unsubscribe(bus, answer);
    g_main_loop_unref(pick.loop);

    g_autofree char *path = pick.path;
    size_t len = path ? strlen(path) : 0;
    if (!reply || pick.failed || len > cap) return -1;
    if (len) memcpy(buf, path, len);
    return (int32_t)len;
}
