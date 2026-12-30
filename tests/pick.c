// Runs bleedeo_engine_pick against a pretend file picker on a private bus.
#include "engine.h"

#include <assert.h>
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

static const char XML[] = "<node><interface name='org.freedesktop.portal.FileChooser'><method name='OpenFile'>"
                          "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
                          "<arg type='o' direction='out'/></method></interface></node>";

static const char *answer; // the Response's arguments; NULL to leave the bus instead
static GMainLoop *loop;
static GMutex lock;
static GCond ready;
static gboolean owned;

static void open_file(GDBusConnection *bus, const char *sender, const char *object, const char *interface, const char *method,
                      GVariant *args, GDBusMethodInvocation *call, gpointer data) {
    (void)object, (void)interface, (void)method, (void)data;
    g_autoptr(GVariant) options = g_variant_get_child_value(args, 2);
    const char *token = NULL;
    assert(g_variant_lookup(options, "handle_token", "&s", &token));
    g_autofree char *who = g_strdelimit(g_strdup(sender + 1), ".", '_');
    g_autofree char *request = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s", who, token);
    if (answer) // before the reply, which the portal may do
        g_dbus_connection_emit_signal(bus, sender, request, "org.freedesktop.portal.Request", "Response",
                                      g_variant_new_parsed(answer), NULL);
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", request));
    if (!answer) g_main_loop_quit(loop);
}

static void on_owned(GDBusConnection *bus, const char *name, gpointer data) {
    (void)bus, (void)name, (void)data;
    g_mutex_lock(&lock);
    owned = TRUE;
    g_cond_signal(&ready);
    g_mutex_unlock(&lock);
}

static gpointer portal(gpointer address) {
    g_autoptr(GMainContext) context = g_main_context_new();
    g_main_context_push_thread_default(context);
    loop = g_main_loop_new(context, FALSE);
    GDBusConnection *bus = g_dbus_connection_new_for_address_sync(
        address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(XML, NULL);
    GDBusInterfaceVTable table = {.method_call = open_file};
    assert(bus && g_dbus_connection_register_object(bus, "/org/freedesktop/portal/desktop", node->interfaces[0], &table, NULL, NULL, NULL));
    g_bus_own_name_on_connection(bus, "org.freedesktop.portal.Desktop", G_BUS_NAME_OWNER_FLAGS_NONE, on_owned, NULL, NULL, NULL);
    g_main_loop_run(loop);
    g_dbus_connection_flush_sync(bus, NULL, NULL);
    g_dbus_connection_close_sync(bus, NULL, NULL);
    g_main_context_pop_thread_default(context);
    return NULL;
}

int main(void) {
    GTestDBus *bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(bus);
    uint8_t buf[64];
    assert(bleedeo_engine_pick(buf, sizeof buf) == -1); // nobody offers a picker

    GThread *thread = g_thread_new("portal", portal, (gpointer)g_test_dbus_get_bus_address(bus));
    g_mutex_lock(&lock);
    while (!owned) g_cond_wait(&ready, &lock);
    g_mutex_unlock(&lock);

    answer = "(uint32 0, {'uris': <['file:///tmp/a%20b.mkv']>})";
    assert(bleedeo_engine_pick(buf, sizeof buf) == 12 && !memcmp(buf, "/tmp/a b.mkv", 12));
    assert(bleedeo_engine_pick(buf, 11) == -1); // no room
    answer = "(uint32 1, @a{sv} {})"; // cancelled
    assert(bleedeo_engine_pick(buf, sizeof buf) == 0);
    answer = "(uint32 2, @a{sv} {})";
    assert(bleedeo_engine_pick(buf, sizeof buf) == -1);
    answer = "(uint32 0, {'uris': <['https://example.com/a.mkv']>})";
    assert(bleedeo_engine_pick(buf, sizeof buf) == -1);
    answer = NULL;
    assert(bleedeo_engine_pick(buf, sizeof buf) == -1); // the picker went away
    g_thread_join(thread);
    return 0;
}
