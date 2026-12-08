#include "mpris.h"

#include <gio/gio.h>
#include <string.h>

/* MPRIS 2 export for Cascara (RELEASE_GOALS §4).
 *
 * Hand-rolled over GIO (no codegen, no extra dependency): the two MPRIS
 * interfaces plus the standard Properties interface are described in the
 * embedded introspection XML below and registered on the session bus under
 * org.mpris.MediaPlayer2.cascara at /org/mpris/MediaPlayer2. Everything
 * stateful lives behind MprisHooks so this file knows nothing about the
 * player; everything pushed to shells goes out as one PropertiesChanged
 * carrying the whole volatile set (status, loop, shuffle, volume, rate,
 * metadata), which is what media hubs and playerctl actually listen to.
 * Position is deliberately pull-only (Get): pushing it every tick would
 * spam the bus for a value no shell caches anyway. */

#define MPRIS_BUS_NAME "org.mpris.MediaPlayer2.cascara"
#define MPRIS_OBJ_PATH "/org/mpris/MediaPlayer2"

static const char MPRIS_INTROSPECTION_XML[] =
  "<node>"
  " <interface name=\"org.mpris.MediaPlayer2\">"
  "  <property name=\"Identity\" type=\"s\" access=\"read\"/>"
  "  <property name=\"DesktopEntry\" type=\"s\" access=\"read\"/>"
  "  <property name=\"SupportedUriSchemes\" type=\"as\" access=\"read\"/>"
  "  <property name=\"HasTrackList\" type=\"b\" access=\"read\"/>"
  "  <property name=\"CanQuit\" type=\"b\" access=\"read\"/>"
  "  <property name=\"CanRaise\" type=\"b\" access=\"read\"/>"
  "  <property name=\"CanSetFullscreen\" type=\"b\" access=\"read\"/>"
  "  <method name=\"Raise\"/>"
  "  <method name=\"Quit\"/>"
  "  <method name=\"OpenUri\">"
  "   <arg name=\"uri\" type=\"s\" direction=\"in\"/>"
  "  </method>"
  " </interface>"
  " <interface name=\"org.mpris.MediaPlayer2.Player\">"
  "  <property name=\"PlaybackStatus\" type=\"s\" access=\"read\"/>"
  "  <property name=\"LoopStatus\" type=\"s\" access=\"readwrite\"/>"
  "  <property name=\"Rate\" type=\"d\" access=\"read\"/>"
  "  <property name=\"Shuffle\" type=\"b\" access=\"readwrite\"/>"
  "  <property name=\"Volume\" type=\"d\" access=\"readwrite\"/>"
  "  <property name=\"Position\" type=\"x\" access=\"read\"/>"
  "  <property name=\"Metadata\" type=\"a{sv}\" access=\"read\"/>"
  "  <property name=\"MinimumRate\" type=\"d\" access=\"read\"/>"
  "  <property name=\"MaximumRate\" type=\"d\" access=\"read\"/>"
  "  <property name=\"CanGoNext\" type=\"b\" access=\"read\"/>"
  "  <property name=\"CanGoPrevious\" type=\"b\" access=\"read\"/>"
  "  <property name=\"CanPlay\" type=\"b\" access=\"read\"/>"
  "  <property name=\"CanPause\" type=\"b\" access=\"read\"/>"
  "  <property name=\"CanSeek\" type=\"b\" access=\"read\"/>"
  "  <property name=\"CanControl\" type=\"b\" access=\"read\"/>"
  "  <property name=\"Seekable\" type=\"b\" access=\"read\"/>"
  "  <method name=\"Play\"/>"
  "  <method name=\"Pause\"/>"
  "  <method name=\"PlayPause\"/>"
  "  <method name=\"Stop\"/>"
  "  <method name=\"Next\"/>"
  "  <method name=\"Previous\"/>"
  "  <method name=\"Seek\">"
  "   <arg name=\"Offset\" type=\"x\" direction=\"in\"/>"
  "  </method>"
  "  <method name=\"SetLoopStatus\">"
  "   <arg name=\"Status\" type=\"s\" direction=\"in\"/>"
  "  </method>"
  "  <method name=\"SetShuffle\">"
  "   <arg name=\"Value\" type=\"b\" direction=\"in\"/>"
  "  </method>"
  "  <method name=\"SetVolume\">"
  "   <arg name=\"Value\" type=\"d\" direction=\"in\"/>"
  "  </method>"
  "  <method name=\"OpenUri\">"
  "   <arg name=\"Uri\" type=\"s\" direction=\"in\"/>"
  "  </method>"
  " </interface>"
  " <interface name=\"org.freedesktop.DBus.Properties\">"
  "  <method name=\"Get\">"
  "   <arg name=\"interface_name\" type=\"s\" direction=\"in\"/>"
  "   <arg name=\"property_name\" type=\"s\" direction=\"in\"/>"
  "   <arg name=\"value\" type=\"v\" direction=\"out\"/>"
  "  </method>"
  "  <method name=\"Set\">"
  "   <arg name=\"interface_name\" type=\"s\" direction=\"in\"/>"
  "   <arg name=\"property_name\" type=\"s\" direction=\"in\"/>"
  "   <arg name=\"value\" type=\"v\" direction=\"in\"/>"
  "  </method>"
  "  <method name=\"GetAll\">"
  "   <arg name=\"interface_name\" type=\"s\" direction=\"in\"/>"
  "   <arg name=\"properties\" type=\"a{sv}\" direction=\"out\"/>"
  "  </method>"
  "  <signal name=\"PropertiesChanged\">"
  "   <arg name=\"interface_name\" type=\"s\"/>"
  "   <arg name=\"changed_properties\" type=\"a{sv}\"/>"
  "   <arg name=\"invalidated_properties\" type=\"as\"/>"
  "  </signal>"
  " </interface>"
  "</node>";

struct Mpris {
  MprisHooks *hooks;
  void *user;
  GDBusConnection *conn;   /* ref held for the lifetime of the export */
  GDBusNodeInfo *node;     /* parsed introspection, owns the interfaces */
  guint name_id;
  gboolean gone;           /* name lost / taken / registration failed */
  gboolean registered;
  guint regs[3];           /* MediaPlayer2, Player, Properties */
};

/* ---- property values -------------------------------------------------- */

static GVariant *app_prop(Mpris *m, const char *name) {
  (void)m;
  if (!strcmp(name, "Identity"))
    return g_variant_new_string("Cascara");
  if (!strcmp(name, "DesktopEntry"))
    return g_variant_new_string("org.cascara.Player");
  if (!strcmp(name, "SupportedUriSchemes"))
    return g_variant_new_strv(NULL, 0); /* we add files, we do not open URIs */
  if (!strcmp(name, "HasTrackList"))
    return g_variant_new_boolean(FALSE);
  if (!strcmp(name, "CanQuit"))
    return g_variant_new_boolean(TRUE);
  if (!strcmp(name, "CanRaise"))
    return g_variant_new_boolean(TRUE);
  if (!strcmp(name, "CanSetFullscreen"))
    return g_variant_new_boolean(FALSE);
  return NULL;
}

static GVariant *player_prop(Mpris *m, const char *name) {
  if (!strcmp(name, "PlaybackStatus"))
    return g_variant_new_string(m->hooks->playback_status(m->user));
  if (!strcmp(name, "LoopStatus"))
    return g_variant_new_string(m->hooks->loop_status_get(m->user));
  if (!strcmp(name, "Rate") || !strcmp(name, "MinimumRate") ||
      !strcmp(name, "MaximumRate"))
    return g_variant_new_double(1.0);
  if (!strcmp(name, "Shuffle"))
    return g_variant_new_boolean(m->hooks->shuffle_get(m->user));
  if (!strcmp(name, "Volume"))
    return g_variant_new_double(m->hooks->volume_get(m->user));
  if (!strcmp(name, "Position"))
    return g_variant_new_int64(m->hooks->position_us(m->user));
  if (!strcmp(name, "Metadata")) {
    GVariantBuilder mb;
    g_variant_builder_init(&mb, G_VARIANT_TYPE("a{sv}"));
    m->hooks->metadata_fill(m->user, &mb);
    return g_variant_builder_end(&mb);
  }
  if (!strcmp(name, "CanGoNext") || !strcmp(name, "CanGoPrevious") ||
      !strcmp(name, "CanPlay") || !strcmp(name, "CanPause") ||
      !strcmp(name, "CanSeek") || !strcmp(name, "CanControl") ||
      !strcmp(name, "Seekable"))
    return g_variant_new_boolean(TRUE);
  return NULL;
}

static GVariant *prop_value(Mpris *m, const char *iface, const char *name) {
  if (!strcmp(iface, "org.mpris.MediaPlayer2"))
    return app_prop(m, name);
  if (!strcmp(iface, "org.mpris.MediaPlayer2.Player"))
    return player_prop(m, name);
  return NULL;
}

static const char *volatile_props[] = {
  "PlaybackStatus", "LoopStatus", "Shuffle", "Volume", "Rate", "Metadata",
  NULL
};

/* ---- D-Bus method dispatch -------------------------------------------- */

static void return_not_supported(GDBusMethodInvocation *inv) {
  /* Advertised with an empty SupportedUriSchemes, so per spec OpenUri must
   * answer NotSupported rather than pretend. */
  g_dbus_method_invocation_return_error(
      inv, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED,
      "Cascara adds files by path and does not open URIs");
}

/* Untrusted-input guard for every g_variant_get in this file. GIO validates
 * an incoming message body against the introspection XML before dispatch, so
 * the outer tuple types are already enforced — but a variant nested inside
 * "v" (Properties.Set's value argument) carries no signature of its own:
 * measured on the pre-fix build, Set("…Player", "Volume", <int32>) passed
 * validation, left the extracted double uninitialized (GLib-CRITICAL) and
 * fed garbage to set_volume(), and Set("…Player", "LoopStatus", <int32>)
 * segfaulted in strcmp over the uninitialized pointer — one malformed call
 * from any session-bus client killed the player. Every extraction below is
 * therefore preceded by an explicit type check that answers INVALID_ARGS
 * instead; the outer-tuple checks keep the code correct even if the
 * introspection XML and this file ever drift apart. */
static gboolean expect_type(GVariant *v, const GVariantType *type,
                            const char *what, GDBusMethodInvocation *inv) {
  if (g_variant_is_of_type(v, type))
    return TRUE;
  char *ts = g_variant_type_dup_string(type);
  g_dbus_method_invocation_return_error(
      inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
      "%s expects %s, got %s", what, ts, g_variant_get_type_string(v));
  g_free(ts);
  return FALSE;
}

static void handle_method_call(GDBusConnection *conn, const char *sender,
                               const char *path, const char *iface,
                               const char *method, GVariant *params,
                               GDBusMethodInvocation *inv, gpointer user) {
  (void)conn; (void)sender; (void)path;
  Mpris *m = user;
  GVariant *reply = NULL;

  if (!strcmp(iface, "org.freedesktop.DBus.Properties")) {
    if (!strcmp(method, "Get")) {
      const char *piface, *pname;
      if (!expect_type(params, G_VARIANT_TYPE("(ss)"), "Get", inv))
        return;
      g_variant_get(params, "(ss)", &piface, &pname);
      GVariant *v = prop_value(m, piface, pname);
      if (!v) {
        g_dbus_method_invocation_return_error(
            inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY,
            "No property %s on %s", pname, piface);
        return;
      }
      GVariantBuilder vb;
      g_variant_builder_init(&vb, G_VARIANT_TYPE("(v)"));
      /* builder_add consumes `v` for the "v" format; no extra unref. */
      g_variant_builder_add(&vb, "v", v);
      g_dbus_method_invocation_return_value(inv, g_variant_builder_end(&vb));
      return;
    }
    if (!strcmp(method, "GetAll")) {
      const char *piface;
      if (!expect_type(params, G_VARIANT_TYPE("(s)"), "GetAll", inv))
        return;
      g_variant_get(params, "(s)", &piface);
      GVariantBuilder b;
      g_variant_builder_init(&b, G_VARIANT_TYPE("(a{sv})"));
      g_variant_builder_open(&b, G_VARIANT_TYPE("a{sv}"));
      for (int i = 0; m->node->interfaces[i]; i++) {
        GDBusInterfaceInfo *ii = m->node->interfaces[i];
        if (strcmp(ii->name, piface))
          continue;
        for (int j = 0; ii->properties[j]; j++) {
          GDBusPropertyInfo *pi = ii->properties[j];
          if (!(pi->flags & G_DBUS_PROPERTY_INFO_FLAGS_READABLE) &&
              !(pi->flags & G_DBUS_PROPERTY_INFO_FLAGS_WRITABLE))
            continue;
          GVariant *v = prop_value(m, piface, pi->name);
          if (v)
            g_variant_builder_add(&b, "{sv}", pi->name, v); /* consumes v */
        }
      }
      g_variant_builder_close(&b);
      g_dbus_method_invocation_return_value(inv, g_variant_builder_end(&b));
      return;
    }
    if (!strcmp(method, "Set")) {
      const char *piface, *pname;
      GVariant *wrapped;
      if (!expect_type(params, G_VARIANT_TYPE("(ssv)"), "Set", inv))
        return;
      g_variant_get(params, "(ssv)", &piface, &pname, &wrapped);
      if (strcmp(piface, "org.mpris.MediaPlayer2.Player")) {
        g_dbus_method_invocation_return_error(
            inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE,
            "%s has no writable properties", piface);
        return;
      }
      if (!strcmp(pname, "Shuffle")) {
        gboolean on;
        if (!expect_type(wrapped, G_VARIANT_TYPE_BOOLEAN,
                         "Shuffle value", inv))
          return;
        g_variant_get(wrapped, "b", &on);
        m->hooks->set_shuffle(m->user, on);
      } else if (!strcmp(pname, "Volume")) {
        double v;
        if (!expect_type(wrapped, G_VARIANT_TYPE_DOUBLE,
                         "Volume value", inv))
          return;
        g_variant_get(wrapped, "d", &v);
        if (v < 0.0 || v > 1.0) {
          g_dbus_method_invocation_return_error(
              inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
              "Volume must be within 0..1, got %f", v);
          return;
        }
        m->hooks->set_volume(m->user, v);
      } else if (!strcmp(pname, "LoopStatus")) {
        const char *s;
        if (!expect_type(wrapped, G_VARIANT_TYPE_STRING,
                         "LoopStatus value", inv))
          return;
        g_variant_get(wrapped, "s", &s);
        if (strcmp(s, "None") && strcmp(s, "Playlist") &&
            strcmp(s, "Track")) {
          g_dbus_method_invocation_return_error(
              inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
              "LoopStatus must be None, Playlist or Track, got %s", s);
          return;
        }
        m->hooks->set_loop_status(m->user, s);
      } else {
        g_dbus_method_invocation_return_error(
            inv, G_DBUS_ERROR, G_DBUS_ERROR_PROPERTY_READ_ONLY,
            "%s is read-only", pname);
        return;
      }
      mpris_notify(m);
      g_dbus_method_invocation_return_value(inv, NULL);
      return;
    }
    g_dbus_method_invocation_return_error(
        inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
        "Unknown method %s", method);
    return;
  }

  if (!strcmp(iface, "org.mpris.MediaPlayer2")) {
    if (!strcmp(method, "Raise"))
      m->hooks->raise(m->user);
    else if (!strcmp(method, "Quit"))
      m->hooks->quit(m->user);
    else if (!strcmp(method, "OpenUri"))
      return_not_supported(inv);
    else {
      g_dbus_method_invocation_return_error(
          inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
          "Unknown method %s", method);
      return;
    }
    g_dbus_method_invocation_return_value(inv, reply);
    return;
  }

  if (!strcmp(iface, "org.mpris.MediaPlayer2.Player")) {
    if (!strcmp(method, "Play"))
      m->hooks->play(m->user);
    else if (!strcmp(method, "Pause"))
      m->hooks->pause(m->user);
    else if (!strcmp(method, "PlayPause"))
      m->hooks->play_pause(m->user);
    else if (!strcmp(method, "Stop"))
      m->hooks->stop(m->user);
    else if (!strcmp(method, "Next"))
      m->hooks->next(m->user);
    else if (!strcmp(method, "Previous"))
      m->hooks->previous(m->user);
    else if (!strcmp(method, "Seek")) {
      gint64 off;
      if (!expect_type(params, G_VARIANT_TYPE("(x)"), "Seek", inv))
        return;
      g_variant_get(params, "(x)", &off);
      m->hooks->seek(m->user, off);
    } else if (!strcmp(method, "SetLoopStatus")) {
      const char *s;
      if (!expect_type(params, G_VARIANT_TYPE("(s)"), "SetLoopStatus", inv))
        return;
      g_variant_get(params, "(s)", &s);
      if (strcmp(s, "None") && strcmp(s, "Playlist") && strcmp(s, "Track")) {
        g_dbus_method_invocation_return_error(
            inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
            "LoopStatus must be None, Playlist or Track, got %s", s);
        return;
      }
      m->hooks->set_loop_status(m->user, s);
      mpris_notify(m);
      g_dbus_method_invocation_return_value(inv, NULL);
      return;
    } else if (!strcmp(method, "SetShuffle")) {
      gboolean on;
      if (!expect_type(params, G_VARIANT_TYPE("(b)"), "SetShuffle", inv))
        return;
      g_variant_get(params, "(b)", &on);
      m->hooks->set_shuffle(m->user, on);
      mpris_notify(m);
      g_dbus_method_invocation_return_value(inv, NULL);
      return;
    } else if (!strcmp(method, "SetVolume")) {
      double v;
      if (!expect_type(params, G_VARIANT_TYPE("(d)"), "SetVolume", inv))
        return;
      g_variant_get(params, "(d)", &v);
      if (v < 0.0 || v > 1.0) {
        g_dbus_method_invocation_return_error(
            inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
            "Volume must be within 0..1, got %f", v);
        return;
      }
      m->hooks->set_volume(m->user, v);
      mpris_notify(m);
      g_dbus_method_invocation_return_value(inv, NULL);
      return;
    } else if (!strcmp(method, "OpenUri")) {
      return_not_supported(inv);
      return;
    } else {
      g_dbus_method_invocation_return_error(
          inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
          "Unknown method %s", method);
      return;
    }
    mpris_notify(m);
    g_dbus_method_invocation_return_value(inv, NULL);
    return;
  }

  g_dbus_method_invocation_return_error(
      inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE,
      "Unknown interface %s", iface);
}

static const GDBusInterfaceVTable mpris_vtable = {
  handle_method_call, NULL, NULL, { 0, 0, 0 }
};

/* ---- bus-name lifecycle ------------------------------------------------ */

static void on_acquired(GDBusConnection *conn, const char *name, gpointer u) {
  (void)name;
  Mpris *m = u;
  m->conn = conn;
  GError *e = NULL;
  for (int i = 0; m->node->interfaces[i]; i++) {
    m->regs[i] = g_dbus_connection_register_object(
        conn, MPRIS_OBJ_PATH, m->node->interfaces[i], &mpris_vtable, m,
        NULL, &e);
    if (!m->regs[i]) {
      g_printerr("[mpris] register %s failed: %s\n",
                 m->node->interfaces[i]->name, e ? e->message : "?");
      if (e) g_error_free(e);
      for (int j = 0; j < i; j++)
        g_dbus_connection_unregister_object(conn, m->regs[j]);
      m->gone = TRUE;
      return;
    }
  }
  m->registered = TRUE;
}

static void on_name_lost(GDBusConnection *conn, const char *name, gpointer u) {
  (void)conn; (void)name;
  Mpris *m = u;
  if (m->registered) {
    for (int i = 0; m->node->interfaces[i]; i++)
      g_dbus_connection_unregister_object(conn, m->regs[i]);
    m->registered = FALSE;
    g_printerr("[mpris] bus name lost: export disabled\n");
  } else {
    g_printerr("[mpris] %s already owned by another player: MPRIS disabled\n",
               MPRIS_BUS_NAME);
  }
  m->gone = TRUE;
}

/* ---- public API -------------------------------------------------------- */

Mpris *mpris_new(MprisHooks *hooks, void *user_data) {
  Mpris *m = g_new0(Mpris, 1);
  m->hooks = hooks;
  m->user = user_data;

  GError *e = NULL;
  m->conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &e);
  if (!m->conn) {
    g_printerr("[mpris] no session bus (%s): MPRIS disabled\n",
               e ? e->message : "unknown");
    if (e) g_error_free(e);
    g_free(m);
    return NULL;
  }
  m->node = g_dbus_node_info_new_for_xml(MPRIS_INTROSPECTION_XML, &e);
  if (!m->node) {
    g_printerr("[mpris] introspection parse failed: %s\n",
               e ? e->message : "?");
    if (e) g_error_free(e);
    g_object_unref(m->conn);
    g_free(m);
    return NULL;
  }
  m->name_id = g_bus_own_name_on_connection(m->conn, MPRIS_BUS_NAME,
                                            G_BUS_NAME_OWNER_FLAGS_NONE,
                                            on_acquired, on_name_lost, m,
                                            NULL);
  return m;
}

void mpris_notify(Mpris *m) {
  if (!m || m->gone || !m->registered)
    return;
  GVariantBuilder b, empty;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
  for (int i = 0; volatile_props[i]; i++) {
    GVariant *v = player_prop(m, volatile_props[i]);
    if (v)
      g_variant_builder_add(&b, "{sv}", volatile_props[i], v); /* consumes v */
  }
  /* g_variant_new takes a builder for every array slot, 'as' included. */
  g_variant_builder_init(&empty, G_VARIANT_TYPE("as"));
  GVariant *sig = g_variant_new("(sa{sv}as)", "org.mpris.MediaPlayer2.Player",
                                &b, &empty);
  /* dest NULL = broadcast: the owner of our own name is us, and the shells
   * that care subscribe to the broadcast, not to a unicast. */
  g_dbus_connection_emit_signal(m->conn, NULL, MPRIS_OBJ_PATH,
                                "org.freedesktop.DBus.Properties",
                                "PropertiesChanged", sig, NULL);
}

void mpris_unref(Mpris *m) {
  if (!m)
    return;
  if (m->conn) {
    if (m->registered)
      for (int i = 0; m->node->interfaces[i]; i++)
        g_dbus_connection_unregister_object(m->conn, m->regs[i]);
    if (m->name_id)
      g_bus_unown_name(m->name_id);
    g_object_unref(m->conn);
  }
  g_dbus_node_info_unref(m->node);
  g_free(m);
}
