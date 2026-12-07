#pragma once
#include <glib.h>
#include <glib-object.h>

/* MPRIS 2 export (RELEASE_GOALS section 4): the app owns
 * org.mpris.MediaPlayer2.<suffix> on the session bus and exposes the
 * Player and MediaPlayer2 interfaces at /org/mpris/MediaPlayer2, so
 * playerctl, desktop media hubs and out-of-window media keys (Wayland)
 * can drive playback.
 *
 * The module never touches AppWin directly: main.c passes a MprisHooks
 * table of plain function pointers, which keeps this file testable and
 * independent of the player internals. All callbacks run on the main
 * context (GDBus dispatches from the connection's thread = ours). */

typedef struct Mpris Mpris;

typedef struct {
  /* --- state reads (property Get / GetAll) --- */
  const char *(*playback_status)(void *u); /* "Playing" / "Paused" / "Stopped" */
  void (*metadata_fill)(void *u, GVariantBuilder *b /* a{sv} */);
  gboolean (*shuffle_get)(void *u);
  const char *(*loop_status_get)(void *u); /* "None" / "Playlist" / "Track" */
  double (*volume_get)(void *u);
  gint64 (*position_us)(void *u);

  /* --- commands (D-Bus methods) --- */
  void (*play)(void *u);
  void (*pause)(void *u);
  void (*play_pause)(void *u);
  void (*stop)(void *u);
  void (*next)(void *u);
  void (*previous)(void *u);
  void (*seek)(void *u, gint64 offset_us);
  void (*set_shuffle)(void *u, gboolean on);
  void (*set_loop_status)(void *u, const char *status);
  void (*set_volume)(void *u, double v);

  /* --- application level (MediaPlayer2) --- */
  void (*raise)(void *u);
  void (*quit)(void *u);
} MprisHooks;

/* Start the export. Returns NULL when there is no session bus or the bus
 * name is already taken (another player owns MPRIS); a NULL handle simply
 * disables every export call, so callers never need to check. */
Mpris *mpris_new(MprisHooks *hooks, void *user_data);

/* Push PropertiesChanged for everything that can change without a method
 * call (status, metadata, loop, shuffle, volume). No-op when the handle is
 * NULL or the name was lost. */
void mpris_notify(Mpris *m);

/* Unregister, drop the bus name and release our connection reference. */
void mpris_unref(Mpris *m);
