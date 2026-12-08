/* Raw MPRIS client for the malformed-input regression (bugfix round, 2026-12-08).
 *
 * Properties.Set carries its value inside a "v" slot, and a variant nested in
 * a "v" has no signature of its own: GIO validates the outer message tuple
 * against the introspection XML but cannot check the inner type. On the
 * pre-fix build a client could therefore send Set("...Player", "LoopStatus",
 * <int32>) and crash cascara (g_variant_get left the output pointer
 * uninitialized; strcmp over it segfaulted), or Set("...Player", "Volume",
 * <int32>) and feed an uninitialized double to set_volume().
 *
 * This tool sends every known malformed shape the way a non-introspecting
 * client would (g_dbus_connection_call does not consult introspection), so
 * CI can prove the handlers answer INVALID_ARGS instead of misbehaving.
 *
 * Usage:
 *   gcc tests/mpris_raw_probe.c -o /tmp/mpris_raw_probe \
 *       $(pkg-config --cflags --libs gio-unix-2.0 glib-2.0)
 *   # with cascara running on the same session bus:
 *   /tmp/mpris_raw_probe <case>
 *
 * Cases: get-noargs get-ints set-wrapped-int set-wrapped-str
 *        setloop-wrapped-int seek-double seek-noargs setvolume-string
 *        setshuffle-int setloop-int getall-noargs
 * The CI "MPRIS malformed-input regression" step runs all of them against a
 * live app and fails if it dies or emits a GLib-CRITICAL. */
#include <gio/gio.h>
#include <string.h>

#define DEST "org.mpris.MediaPlayer2.cascara"
#define PATH "/org/mpris/MediaPlayer2"
#define PROPS "org.freedesktop.DBus.Properties"
#define PLAYER "org.mpris.MediaPlayer2.Player"

typedef struct { const char *name, *iface, *method; GVariant *(*mk)(void); } Case;

static GVariant *v_get_noargs(void)   { return g_variant_new("()"); }
static GVariant *v_get_ints(void)     { return g_variant_new("(ii)", 1, 2); }
static GVariant *v_set_wrapped_int(void) {
  return g_variant_new("(ssv)", PLAYER, "Volume", g_variant_new_int32(5));
}
static GVariant *v_set_wrapped_str_for_bool(void) {
  return g_variant_new("(ssv)", PLAYER, "Shuffle", g_variant_new_string("yes"));
}
static GVariant *v_seek_double(void)  { return g_variant_new("(d)", 1.5); }
static GVariant *v_seek_noargs(void)  { return g_variant_new("()"); }
static GVariant *v_setvol_string(void){ return g_variant_new("(s)", "0.5"); }
static GVariant *v_setshuffle_int(void){ return g_variant_new("(i)", 1); }
static GVariant *v_setloop_int(void)  { return g_variant_new("(i)", 3); }
static GVariant *v_getall_noargs(void){ return g_variant_new("()"); }
static GVariant *v_setloop_wrapped_int(void) {
  return g_variant_new("(ssv)", PLAYER, "LoopStatus", g_variant_new_int32(3));
}

static Case cases[] = {
  { "get-noargs",        PROPS,  "Get",      v_get_noargs },
  { "get-ints",          PROPS,  "Get",      v_get_ints },
  { "set-wrapped-int",   PROPS,  "Set",      v_set_wrapped_int },
  { "set-wrapped-str",   PROPS,  "Set",      v_set_wrapped_str_for_bool },
  { "seek-double",       PLAYER, "Seek",     v_seek_double },
  { "seek-noargs",       PLAYER, "Seek",     v_seek_noargs },
  { "setvolume-string",  PLAYER, "SetVolume",v_setvol_string },
  { "setshuffle-int",    PLAYER, "SetShuffle", v_setshuffle_int },
  { "setloop-int",       PLAYER, "SetLoopStatus", v_setloop_int },
  { "getall-noargs",     PROPS,  "GetAll",   v_getall_noargs },
  { "setloop-wrapped-int", PROPS, "Set",     v_setloop_wrapped_int },
};

int main(int argc, char **argv) {
  if (argc < 2) { g_printerr("usage: probe <case>\n"); return 2; }
  for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
    if (strcmp(cases[i].name, argv[1])) continue;
    GError *e = NULL;
    GDBusConnection *c = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &e);
    if (!c) { g_printerr("no bus: %s\n", e ? e->message : "?"); return 1; }
    GVariant *params = cases[i].mk();
    GVariant *r = g_dbus_connection_call_sync(c, DEST, PATH, cases[i].iface,
                                              cases[i].method, params, NULL,
                                              G_DBUS_CALL_FLAGS_NONE, 5000,
                                              NULL, &e);
    if (e) g_printerr("  reply-error: %s\n", e->message);
    else g_print("  reply: %s\n", g_variant_print(r, FALSE));
    if (r) g_variant_unref(r);
    g_variant_unref(params);
    g_object_unref(c);
    return 0;
  }
  g_printerr("unknown case\n");
  return 2;
}
