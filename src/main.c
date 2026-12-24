// Cascara — a feature-rich GTK4 music player for Linux.
//
// UI:      GTK 4 (C)
// Audio:   GStreamer pipeline "filesrc ! decodebin ! audioconvert ! [rgvolume !] volume ! autoaudiosink"
//          (rgvolume = optional per-track loudness normalization, RELEASE_GOALS §1)
// Tags:    built-in ID3v2 / Vorbis-comment readers + FLAC/WAV duration (metadata.cpp, C++)

#include <gtk/gtk.h>
#include <glib.h>
#include <glib/gstdio.h> /* g_rename: the §4 corrupt-store quarantine */
#include <gio/gio.h>
#include <gst/gst.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <limits.h>
#include <stdatomic.h>
#include <math.h>

#include "meta_c.h"
#include "mpris.h"
#include "i18n.h"
#include "favorites.h" /* the §3 favorites migration (favorites_path/migrate) */

#ifndef G_FUNC
#define G_FUNC(f) ((void (*)(void))(f))
#endif

#include "cascara.h"
/* App                                                                 */
/* ------------------------------------------------------------------ */

 gboolean on_window_close_request(GtkWidget *win, gpointer user_data) {
  (void)win;
  AppWin *w = user_data;
  if (gap_debug()) g_printerr("[session] close-request: saving session\n");
  if (w->tick_id) {
    g_source_remove(w->tick_id);
    w->tick_id = 0;
  }
  settings_save(w); /* geometry rides along with the close (RELEASE_GOALS §2) */
  save_session(w);
  if (gap_debug()) g_printerr("[session] close-request: saved, quitting\n");
  g_application_quit(G_APPLICATION(w->app));
  return FALSE; /* allow the window to close */
}

/* ------------------------------------------------------------------ */
/* MPRIS 2 glue (RELEASE_GOALS §4)                                     */
/* ------------------------------------------------------------------ */

 void mpris_sync(AppWin *w) {
  if (w->mpris)
    mpris_notify(w->mpris);
}

/* MPRIS PlaybackStatus values: spec-mandated literals (see i18n.h) —
 * deliberately NOT wrapped in _(); they are protocol, not UI prose. */
static const char *mpris_playback_status(void *u) {
  AppWin *w = u;
  switch (w->player.state) {
    case PL_PLAYING: return "Playing";
    case PL_PAUSED: return "Paused";
    default: return "Stopped";
  }
}

static void mpris_metadata_fill(void *u, GVariantBuilder *b) {
  AppWin *w = u;
  if (w->current == G_MAXUINT || w->current >= g_list_length(w->tracks))
    return; /* empty metadata dict: spec-legal, shells show "unknown" */
  Track *t = g_list_nth_data(w->tracks, w->current);
  if (!t)
    return;
  char *tid = g_strdup_printf("/org/mpris/MediaPlayer2/Track/%u", w->current);
  g_variant_builder_add(b, "{sv}", "mpris:trackid", g_variant_new_string(tid));
  g_free(tid);
  g_variant_builder_add(b, "{sv}", "mpris:length",
                        g_variant_new_int64((gint64)(t->duration * 1000000.0)));
  g_variant_builder_add(b, "{sv}", "xesam:title",
                        g_variant_new_string(t->title[0] ? t->title
                                                         : file_stem(t->path)));
  if (t->artist[0]) {
    const char *one[] = { t->artist, NULL };
    g_variant_builder_add(b, "{sv}", "xesam:artist",
                          g_variant_new_strv(one, 1));
  }
  if (t->album[0])
    g_variant_builder_add(b, "{sv}", "xesam:album",
                          g_variant_new_string(t->album));
  if (t->album_artist[0]) {
    const char *one[] = { t->album_artist, NULL };
    g_variant_builder_add(b, "{sv}", "xesam:albumArtist",
                          g_variant_new_strv(one, 1));
  }
  if (t->track > 0)
    g_variant_builder_add(b, "{sv}", "xesam:trackNumber",
                          g_variant_new_int32(t->track));
  if (t->disc > 0)
    g_variant_builder_add(b, "{sv}", "xesam:discNumber",
                          g_variant_new_int32(t->disc));
  char *uri = g_filename_to_uri(t->path, NULL, NULL);
  if (uri) {
    g_variant_builder_add(b, "{sv}", "xesam:url", g_variant_new_string(uri));
    g_free(uri);
  }
  /* mpris:artUrl (RELEASE_GOALS 0.3.0 §2 DoD): the embedded cover mirrored
   * verbatim into the cache dir by update_cover()/cover_cache_refresh().
   * The property is simply absent for a track without artwork, so removing
   * the art drops it on the next sync. */
  char *art = art_cache_uri(t->path);
  if (art) {
    g_variant_builder_add(b, "{sv}", "mpris:artUrl",
                          g_variant_new_string(art));
    g_free(art);
  }
}

static gboolean mpris_shuffle_get(void *u) { return ((AppWin *)u)->shuffle; }

/* MPRIS LoopStatus values: spec-mandated literals, not UI prose — see
 * mpris_playback_status above. */
static const char *mpris_loop_get(void *u) {
  switch (((AppWin *)u)->repeat_mode) {
    case REPEAT_ALL: return "Playlist";
    case REPEAT_ONE: return "Track";
    default: return "None";
  }
}

static double mpris_volume_get(void *u) {
  AppWin *w = u;
  return w->volume_scale ? gtk_range_get_value(GTK_RANGE(w->volume_scale))
                         : w->volume;
}

static gint64 mpris_position_us(void *u) {
  double p = player_position((AppWin *)u);
  return p < 0.0 ? 0 : (gint64)(p * 1000000.0);
}

static void mpris_play(void *u) {
  AppWin *w = u;
  if (w->player.state == PL_PLAYING)
    return;
  if (w->player.state == PL_PAUSED)
    player_play(w);
  else if (g_list_length(w->tracks) > 0)
    select_and_play(w, w->current == G_MAXUINT ? 0 : w->current);
  update_now_playing(w);
}

static void mpris_pause(void *u) {
  AppWin *w = u;
  if (w->player.state == PL_PLAYING)
    player_pause(w);
  update_now_playing(w);
}

static void mpris_play_pause(void *u) { toggle_play_pause(u); }

static void mpris_stop(void *u) {
  AppWin *w = u;
  if (w->player.state == PL_STOPPED)
    return;
  if (w->player.state == PL_PLAYING)
    player_pause(w);
  player_seek(w, 0.0);
  update_now_playing(w);
}

static void mpris_next(void *u) { advance(u, 1); }
static void mpris_previous(void *u) { advance(u, -1); }

static void mpris_seek(void *u, gint64 offset_us) {
  AppWin *w = u;
  double p = player_position(w);
  if (p < 0.0)
    return; /* nothing loaded: a seek would be lost anyway */
  double target = p + offset_us / 1000000.0;
  if (w->current != G_MAXUINT && w->current < g_list_length(w->tracks)) {
    Track *t = g_list_nth_data(w->tracks, w->current);
    if (t && t->duration > 0.0 && target > t->duration)
      target = t->duration;
  }
  if (target < 0.0)
    target = 0.0;
  player_seek(w, target);
}

static void mpris_set_shuffle(void *u, gboolean on) {
  AppWin *w = u;
  if (w->shuffle == on)
    return;
  toggle_shuffle(w); /* invalidate queue, persist, refresh buttons */
}

static void mpris_set_loop_status(void *u, const char *status) {
  AppWin *w = u;
  RepeatMode rm = REPEAT_OFF;
  if (!strcmp(status, "Track"))
    rm = REPEAT_ONE;
  else if (!strcmp(status, "Playlist"))
    rm = REPEAT_ALL;
  else
    return;
  if (w->repeat_mode == rm)
    return;
  w->repeat_mode = rm;
  settings_save(w);
  update_mode_buttons(w);
}

static void mpris_set_volume(void *u, double v) {
  AppWin *w = u;
  if (w->volume_scale)
    gtk_range_set_value(GTK_RANGE(w->volume_scale), v); /* fires on_volume_changed */
  else
    w->volume = v;
}

static void mpris_raise(void *u) {
  AppWin *w = u;
  if (w->window)
    gtk_window_present(GTK_WINDOW(w->window));
}

static void mpris_quit(void *u) {
  AppWin *w = u;
  if (w->window)
    gtk_window_close(GTK_WINDOW(w->window)); /* saves the session, then quits */
  else
    g_application_quit(G_APPLICATION(w->app));
}

static MprisHooks mpris_hooks = {
  mpris_playback_status, mpris_metadata_fill, mpris_shuffle_get,
  mpris_loop_get,        mpris_volume_get,    mpris_position_us,
  mpris_play,            mpris_pause,         mpris_play_pause,
  mpris_stop,            mpris_next,          mpris_previous,
  mpris_seek,            mpris_set_shuffle,   mpris_set_loop_status,
  mpris_set_volume,      mpris_raise,         mpris_quit,
};

/* §4 "Corrupt-store resilience": set when this launch's library_open()
 * was refused (corrupt or foreign file) and a fresh store was built in
 * its place. store_mirror_folders is the registered-folder list lifted
 * out of library-folders.ini before the window exists; on_activate
 * replays it, and the shutdown frees it. */
static gboolean store_recovered = FALSE;
static GPtrArray *store_mirror_folders = NULL;

gboolean store_recovered_flag(void) { return store_recovered; }

static void on_activate(GtkApplication *app, gpointer user_data) {
  AppWin *w = user_data;
  if (w->window) {
    gtk_window_present(GTK_WINDOW(w->window));
    return;
  }
  build_window(w);
  gtk_window_present(GTK_WINDOW(w->window));
  /* §4: this launch rebuilt a refused store — say so, and replay the
   * mirrored folder registrations before the launch rescan below picks
   * them up (library_rescan_schedule at the end of this function). */
  if (store_recovered) {
    show_toast(w, _("Library store was unreadable — rebuilt it"));
    for (guint i = 0;
         store_mirror_folders && i < store_mirror_folders->len; i++) {
      GError *rerr = NULL;
      if (!library_register_folder(w->lib,
                                   store_mirror_folders->pdata[i], &rerr))
        g_warning("[cascara] could not replay folder registration %s: %s",
                  (const char *)store_mirror_folders->pdata[i],
                  rerr ? rerr->message : "unknown error");
      g_clear_error(&rerr);
    }
  }
  /* Favorites first: the restored rows are built with their star state. */
  favorites_init(w);
  smart_init(w); /* smart playlists from the playlists keyfile */
  restore_session(w);
  /* Named playlists: validate the persisted binding, sync header/picker. */
  init_named_playlists(w);

  w->mpris = mpris_new(&mpris_hooks, w);

  /* Library (0.4.0 §1): rescan the registered folders once the main loop
   * is up — store-only, so session semantics are unchanged. */
  library_rescan_schedule(w);
}

/* ------------------------------------------------------------------ */
/* Single-instance file opening (RELEASE_GOALS §4)                     */
/* ------------------------------------------------------------------ */

static char *open_file_path(GFile *file) {
  char *p = g_file_get_path(file);
  if (p && g_file_test(p, G_FILE_TEST_IS_REGULAR))
    return p;
  /* Never drop a command-line path silently: a bad mount or a typo must
   * name itself in the log instead of leaving the player mysteriously
   * idle with an empty queue. */
  g_warning("command-line path is not a readable regular file, skipping: %s",
            p ? p : g_file_peek_path(file));
  g_free(p);
  return NULL;
}

static GList *open_collect(GFile **files, gint n_files) {
  GList *paths = NULL;
  for (gint i = 0; i < n_files; i++) {
    char *p = open_file_path(files[i]);
    if (p)
      paths = g_list_append(paths, p);
  }
  return paths;
}

static void on_open(GtkApplication *app, GFile **files, gint n_files,
                    const char *hint, gpointer user_data) {
  AppWin *w = user_data;
  (void)app;
  (void)hint; /* the CLI handoff carries no hint */

  if (!w->window) {
    /* First launch arrived through ::open — build everything here. */
    build_window(w);
    favorites_init(w); /* before the first rows: they carry their stars */
    smart_init(w);
    GList *paths = open_collect(files, n_files);
    if (paths) {
      if (w->playlist_name) {
        g_free(w->playlist_name);
        w->playlist_name = NULL;
        settings_save(w);
      }
      add_paths_or_playlists(w, paths, TRUE, TRUE); /* steals `paths` */
    } else {
      /* Nothing usable on the command line: behave like a plain launch. */
      restore_session(w);
    }
    init_named_playlists(w);
    w->mpris = mpris_new(&mpris_hooks, w);
    library_rescan_schedule(w); /* first launch came through ::open */
    gtk_window_present(GTK_WINDOW(w->window));
    return;
  }

  GList *paths = open_collect(files, n_files);
  if (paths)
    add_paths_or_playlists(w, paths, TRUE, TRUE); /* steals `paths` */
  gtk_window_present(GTK_WINDOW(w->window));
}

/* ------------------------------------------------------------------ */
/* Media keys                                                          */
/* ------------------------------------------------------------------ */

static void on_play_action(GSimpleAction *a, GVariant *p, gpointer u) {
  (void)a; (void)p;
  toggle_play_pause(u);
}
static void on_pause_action(GSimpleAction *a, GVariant *p, gpointer u) {
  (void)a; (void)p;
  AppWin *w = u;
  if (w->player.state == PL_PLAYING)
    player_pause(w);
  update_now_playing(w); /* refresh the play/pause icon */
}
static void on_next_action(GSimpleAction *a, GVariant *p, gpointer u) {
  (void)a; (void)p;
  advance(u, 1);
}
static void on_prev_action(GSimpleAction *a, GVariant *p, gpointer u) {
  (void)a; (void)p;
  advance(u, -1);
}

static void on_startup(GApplication *app, gpointer user_data) {
  AppWin *w = user_data;
  GSimpleAction *a;

  g_application_hold(app);

  a = g_simple_action_new("play", NULL);
  g_signal_connect(a, "activate", G_CALLBACK(on_play_action), w);
  g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(a));
  g_object_unref(a);

  a = g_simple_action_new("pause", NULL);
  g_signal_connect(a, "activate", G_CALLBACK(on_pause_action), w);
  g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(a));
  g_object_unref(a);

  a = g_simple_action_new("next", NULL);
  g_signal_connect(a, "activate", G_CALLBACK(on_next_action), w);
  g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(a));
  g_object_unref(a);

  a = g_simple_action_new("previous", NULL);
  g_signal_connect(a, "activate", G_CALLBACK(on_prev_action), w);
  g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(a));
  g_object_unref(a);

  gtk_application_set_accels_for_action(GTK_APPLICATION(app), "app.play",
                                        (const char *[]){"AudioPlay", NULL});
  gtk_application_set_accels_for_action(GTK_APPLICATION(app), "app.pause",
                                        (const char *[]){"AudioPause", NULL});
  gtk_application_set_accels_for_action(GTK_APPLICATION(app), "app.next",
                                        (const char *[]){"AudioNext", NULL});
  gtk_application_set_accels_for_action(GTK_APPLICATION(app), "app.previous",
                                        (const char *[]){"AudioPrev", NULL});
}

int main(int argc, char **argv) {
#ifdef ENABLE_NLS
  /* i18n groundwork (RELEASE_GOALS 0.2.0 §7): bind the "cascara" catalog
   * before any UI string is built. With no installed catalog dgettext
   * returns the msgid — English even in a translation build. Without
   * ENABLE_NLS (the default) _() is the identity and none of this exists. */
  setlocale(LC_MESSAGES, "");
  bindtextdomain("cascara", CASCARA_LOCALEDIR);
  textdomain("cascara");
#endif
  gst_init(&argc, &argv);

  AppWin *w = g_new0(AppWin, 1);
  w->current = G_MAXUINT;
  w->player.state = PL_STOPPED;
  w->repeat_mode = REPEAT_OFF;
  w->shuffle = FALSE;
  w->volume = 0.7; /* built-in default; settings_load may override */
  w->notify_tracks = TRUE; /* built-in default (0.2.0 §3); settings_load may override */
  w->queue_dirty = TRUE;
  w->resume_pos = -1.0; /* no session resume until restore_session sets one */

  settings_load(w); /* repeat/shuffle modes + volume persist across launches */

  /* Library store (RELEASE_GOALS 0.4.0 §1 "Folder registration"): the
   * persistent track index and the registered-folders list, created on
   * first run. A refused store (corrupt file, unwritable disk) disables
   * the library features but never the player: every library call site
   * tolerates w->lib == NULL. */
  {
    GError *liberr = NULL;
    w->lib = library_open(library_default_path(), &liberr);
    if (!w->lib) {
      /* §4 "Corrupt-store resilience": a refused store (truncated file,
       * garbage bytes, a foreign database) must not take the library with
       * it. Quarantine the refused file under a timestamped name, build a
       * fresh store, and let on_activate replay the registered-folders
       * mirror once the window exists. A refusal that is not the file's
       * fault (unwritable directory) cannot be quarantined and still
       * degrades to the library-less mode below. */
      char *bad = library_default_path();
      char *quar = g_strdup_printf("%s.corrupt-%" G_GINT64_FORMAT, bad,
                                   g_get_real_time() / G_USEC_PER_SEC);
      if (g_rename(bad, quar) == 0) {
        g_printerr("[cascara] library store refused (%s) — quarantined as "
                   "%s, rebuilding\n",
                   liberr ? liberr->message : "unknown error", quar);
        g_clear_error(&liberr);
        w->lib = library_open(bad, &liberr);
        if (w->lib) {
          store_recovered = TRUE;
          store_mirror_folders = library_mirror_load();
        }
      }
      if (!w->lib) {
        g_warning("[cascara] library store unavailable (%s) — running "
                  "without the library",
                  liberr ? liberr->message : "unknown error");
        g_clear_error(&liberr);
      }
      g_free(quar);
      g_free(bad);
    } else {
      /* Favorites migration (RELEASE_GOALS 0.4.0 §3): favorites.kf is
       * read once, its stars moved into the store's star column, then
       * retired — renamed, so a later launch cannot re-migrate over
       * stars the user has since cleared. favorites_init() seeds the
       * live hash from the store from then on. With no store the kf
       * keeps its 0.3.0 role untouched (the degraded-mode fallback in
       * favorites_init). */
      char *kf = favorites_path();
      char *retired = g_strconcat(kf, ".migrated", NULL);
      GFile *src = g_file_new_for_path(kf);
      GFile *dst = g_file_new_for_path(retired);
      GError *merr = NULL;
      gint64 n = favorites_migrate(w->lib, kf, &merr);
      if (n < 0) {
        g_warning("[cascara] favorites migration failed (%s) — the "
                  "stars stay in favorites.kf for a later launch",
                  merr ? merr->message : "unknown error");
        g_clear_error(&merr);
      } else {
        if (n > 0)
          g_printerr("[favorites] migrated %" G_GINT64_FORMAT
                     " star(s) from favorites.kf\n",
                     n);
        if (g_file_test(kf, G_FILE_TEST_EXISTS) &&
            !g_file_move(src, dst, G_FILE_COPY_NONE, NULL, NULL, NULL,
                         &merr)) {
          g_warning("[cascara] could not retire favorites.kf (%s); the "
                    "next launch will re-run the (idempotent) migration",
                    merr ? merr->message : "unknown error");
          g_clear_error(&merr);
        }
      }
      g_object_unref(src);
      g_object_unref(dst);
      g_free(kf);
      g_free(retired);
    }
  }

  rgvolume_available = gst_element_factory_find("rgvolume") != NULL;
  if (!rgvolume_available) {
    if (w->loudnorm)
      g_printerr("[cascara] rgvolume element not found: loudness normalization disabled\n");
    w->loudnorm = FALSE;
  }

  w->app = gtk_application_new("org.cascara.Player",
                               G_APPLICATION_DEFAULT_FLAGS | G_APPLICATION_HANDLES_OPEN);
  g_signal_connect(w->app, "startup", G_CALLBACK(on_startup), w);
  g_signal_connect(w->app, "activate", G_CALLBACK(on_activate), w);
  g_signal_connect(w->app, "open", G_CALLBACK(on_open), w);

  int status = g_application_run(G_APPLICATION(w->app), argc, argv);

  if (w->window)
    save_session(w);

  library_monitor_shutdown(); /* drop inotify watches before the scans */
  library_scan_shutdown(); /* cancel/flush background folder scans first */
  library_close(w->lib); /* NULL-safe; checkpoints the WAL */

  mpris_unref(w->mpris); /* drop the bus name before the window dies */
  w->mpris = NULL;
  player_destroy(&w->player);
  if (w->tick_id) g_source_remove(w->tick_id);
  g_free(w->queue);
  g_list_free_full(w->tracks, free_track);
  w->tracks = NULL;

  /* Library browser (0.4.0 §2): the tree and the bound node's header
   * label are AppWin-owned state — free them so shutdown leaves nothing
   * for the leak checker. browser_bound borrows from the tree, so it
   * goes first. */
  w->browser_bound = NULL;
  browser_tree_free(w->browser_tree);
  w->browser_tree = NULL;
  g_ptr_array_free(store_mirror_folders, TRUE); /* §4 recovery replay */
  store_mirror_folders = NULL;
  g_clear_pointer(&w->browser_desc, g_free);
  g_clear_object(&w->cover_pixbuf);
  g_free(w->cover_for_path);
  g_free(w->filter);
  g_free(w->playlist_name);
  if (w->favorites)
    g_hash_table_destroy(w->favorites);
  g_clear_object(&w->app);
  g_free(w);
  return status;
}
