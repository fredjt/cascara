/* Fake org.freedesktop.Notifications server for the track-change
 * notification E2E (RELEASE_GOALS 0.2.0 §3).
 *
 * Owns the bus name, answers the notification-daemon interface, and prints
 * one NOTIFY|<summary>|<body>|<icon> line per Notify call, so the CI step
 * can assert which tracks were announced, in which order, and that a run
 * with the toggle off announces nothing. Same compile-and-run-against-a-
 * live-app pattern as tests/mpris_raw_probe.c; not a CTest suite because
 * it needs a session bus and a running app, which is what the CI step
 * (and the local verification run) provide.
 *
 * Usage:
 *   gcc tests/notify_probe.c -o /tmp/notify_probe \
 *       $(pkg-config --cflags --libs gio-unix-2.0 glib-2.0)
 *   /tmp/notify_probe > /tmp/notify.log 2>&1 &   # on the same session bus
 */
#include <gio/gio.h>
#include <glib-unix.h>
#include <string.h>

static const char *INTROSPECTION_XML =
  "<node>"
  "  <interface name='org.freedesktop.Notifications'>"
  "    <method name='Notify'>"
  "      <arg name='app_name' type='s' direction='in'/>"
  "      <arg name='replaces_id' type='u' direction='in'/>"
  "      <arg name='app_icon' type='s' direction='in'/>"
  "      <arg name='summary' type='s' direction='in'/>"
  "      <arg name='body' type='s' direction='in'/>"
  "      <arg name='actions' type='as' direction='in'/>"
  "      <arg name='hints' type='a{sv}' direction='in'/>"
  "      <arg name='expire_timeout' type='i' direction='in'/>"
  "      <arg name='id' type='u' direction='out'/>"
  "    </method>"
  "    <method name='CloseNotification'>"
  "      <arg name='id' type='u' direction='in'/>"
  "    </method>"
  "    <method name='GetCapabilities'>"
  "      <arg type='as' direction='out'/>"
  "    </method>"
  "    <method name='GetServerInformation'>"
  "      <arg name='name' type='s' direction='out'/>"
  "      <arg name='vendor' type='s' direction='out'/>"
  "      <arg name='version' type='s' direction='out'/>"
  "      <arg name='spec_version' type='s' direction='out'/>"
  "    </method>"
  "    <signal name='NotificationClosed'>"
  "      <arg name='id' type='u'/>"
  "      <arg name='reason' type='u'/>"
  "    </signal>"
  "  </interface>"
  "</node>";

static GMainLoop *loop;
static guint next_id = 1;

static void handle_method(GDBusConnection *conn, const char *sender,
                          const char *object_path, const char *interface_name,
                          const char *method_name, GVariant *parameters,
                          GDBusMethodInvocation *invocation, gpointer user_data) {
  (void)conn; (void)sender; (void)object_path; (void)interface_name;
  (void)user_data;
  if (!strcmp(method_name, "Notify")) {
    const char *app_name = NULL, *app_icon = NULL, *summary = NULL, *body = NULL;
    guint replaces = 0;
    g_variant_get_child(parameters, 0, "&s", &app_name);
    g_variant_get_child(parameters, 1, "u", &replaces);
    g_variant_get_child(parameters, 2, "&s", &app_icon);
    g_variant_get_child(parameters, 3, "&s", &summary);
    g_variant_get_child(parameters, 4, "&s", &body);
    (void)replaces; (void)app_name;
    /* summary/body/icon are borrowed for the duration of the call; the
     * printf below copies them out. Line-buffered stdout (set in main) so
     * the CI poll loop sees each notification as it lands. */
    g_print("NOTIFY|%s|%s|%s\n", summary, body, app_icon);
    g_dbus_method_invocation_return_value(invocation,
                                          g_variant_new("(u)", next_id++));
  } else if (!strcmp(method_name, "CloseNotification")) {
    g_dbus_method_invocation_return_value(invocation, NULL);
  } else if (!strcmp(method_name, "GetCapabilities")) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
    g_variant_builder_add(&b, "s", "body");
    g_variant_builder_add(&b, "s", "icon-static");
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(as)", &b));
  } else if (!strcmp(method_name, "GetServerInformation")) {
    g_dbus_method_invocation_return_value(invocation,
        g_variant_new("(ssss)", "cascara-notify-probe", "cascara CI",
                      "1.0", "1.2"));
  } else {
    g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
        G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method %s", method_name);
  }
}

static const GDBusInterfaceVTable vtable = { handle_method, NULL, NULL };

static void on_bus_acquired(GDBusConnection *conn, const char *name, gpointer u) {
  (void)name; (void)u;
  GError *e = NULL;
  GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(INTROSPECTION_XML, &e);
  if (!info) {
    g_printerr("notify-probe: bad introspection XML: %s\n", e->message);
    g_error_free(e);
    g_main_loop_quit(loop);
    return;
  }
  g_dbus_connection_register_object(conn, "/org/freedesktop/Notifications",
                                    info->interfaces[0], &vtable, NULL, NULL, &e);
  if (e) {
    g_printerr("notify-probe: register failed: %s\n", e->message);
    g_error_free(e);
    g_main_loop_quit(loop);
  }
  g_dbus_node_info_unref(info);
}

static void on_name_acquired(GDBusConnection *conn, const char *name, gpointer u) {
  (void)conn; (void)u;
  g_print("notify-probe: owns %s\n", name);
}

static void on_name_lost(GDBusConnection *conn, const char *name, gpointer u) {
  (void)conn; (void)u;
  g_printerr("notify-probe: never acquired %s (a real daemon owns it?)\n", name);
  g_main_loop_quit(loop);
}

static gboolean on_sigterm(gpointer d) {
  (void)d;
  g_main_loop_quit(loop);
  return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
  (void)argc; (void)argv;
  setvbuf(stdout, NULL, _IOLBF, 0);
  loop = g_main_loop_new(NULL, FALSE);
  g_unix_signal_add(SIGTERM, on_sigterm, NULL);
  g_unix_signal_add(SIGINT, on_sigterm, NULL);
  g_bus_own_name(G_BUS_TYPE_SESSION, "org.freedesktop.Notifications",
                 G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT |
                 G_BUS_NAME_OWNER_FLAGS_REPLACE,
                 on_bus_acquired, on_name_acquired, on_name_lost, NULL, NULL);
  g_main_loop_run(loop);
  return 0;
}
