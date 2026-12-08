// Cascara — a feature-rich GTK4 music player for Linux.
//
// UI:      GTK 4 (C)
// Audio:   GStreamer pipeline "filesrc ! decodebin ! audioconvert ! [rgvolume !] volume ! autoaudiosink"
//          (rgvolume = optional per-track loudness normalization, RELEASE_GOALS §1)
// Tags:    built-in ID3v2 / Vorbis-comment readers + FLAC/WAV duration (metadata.cpp, C++)

#include <gtk/gtk.h>
#include <glib.h>
#include <gio/gio.h>
#include <gst/gst.h>

/* X11 window geometry (RELEASE_GOALS §2 "Window remembers size/position");
 * inert on Wayland-only builds, where client-set positions are impossible. */
#if defined(GDK_WINDOWING_X11)
#include <gdk/x11/gdkx.h>
#endif

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <limits.h>
#include <stdatomic.h>
#include <math.h>

/* The metadata reader lives in C++ (metadata.cpp); meta_c.h is the shared C
 * ABI between the two, so main.c and metadata.cpp cannot drift apart. */
#include "meta_c.h"
#include "mpris.h"

#ifndef G_FUNC
#define G_FUNC(f) ((void (*)(void))(f))
#endif

/* ------------------------------------------------------------------ */
/* Playback engine (GStreamer)                                         */
/* ------------------------------------------------------------------ */

typedef enum { PL_STOPPED, PL_PLAYING, PL_PAUSED } PlayerState;

/* Repeat mode. Enum order matches MPRIS LoopStatus (None/Track/Playlist)
 * so the D-Bus layer later maps with a one-line switch: off -> None,
 * all -> Playlist, one -> Track. */
typedef enum { REPEAT_OFF = 0, REPEAT_ALL = 1, REPEAT_ONE = 2 } RepeatMode;

/* Opt-in inter-track gap logging for the RELEASE_GOALS §1 validation plan:
 * CASCARA_GAP_DEBUG=1 prints, for every auto-advance, when EOS was handled and
 * when the first buffer of the next track passed the volume element, plus how
 * long the prewarm (if any) took. Wall-clock deltas only — they include the
 * audio-server stream restart, which is the honest user-perceived number. */
static int gap_debug_on = -1; /* -1 = not yet read */

static gboolean gap_debug(void) {
  if (gap_debug_on < 0)
    gap_debug_on = (g_getenv("CASCARA_GAP_DEBUG") && g_getenv("CASCARA_GAP_DEBUG")[0] &&
                    g_strcmp0(g_getenv("CASCARA_GAP_DEBUG"), "0") != 0) ? 1 : 0;
  return gap_debug_on;
}

/* Time the audio: when the first buffer of a track passes `vol` and when the
 * last one leaves it. The last sample's wall time is the reference point for
 * the gap to the next track. */
typedef struct {
  _Atomic gint64 first_us; /* wall µs of first buffer, -1 until seen */
  _Atomic gint64 last_end_us; /* wall µs the current track's audio ends */
} AudioTrace;

static AudioTrace trace_cur; /* buffers of the currently attached pipeline */

static void trace_reset(AudioTrace *t) {
  atomic_store(&t->first_us, -1);
  atomic_store(&t->last_end_us, -1);
}

static gboolean on_buf_trace(GstPad *pad, GstPadProbeInfo *info, gpointer u) {
  (void)pad;
  AudioTrace *t = u;
  GstBuffer *b = GST_PAD_PROBE_INFO_BUFFER(info);
  if (!b || GST_BUFFER_PTS(b) == GST_CLOCK_TIME_NONE) return GST_PAD_PROBE_OK;
  gint64 now = g_get_monotonic_time();
  if (atomic_load(&t->first_us) < 0)
    atomic_store(&t->first_us, now);
  gint64 d = GST_BUFFER_DURATION(b);
  if (d < 0) d = 0;
  atomic_store(&t->last_end_us, now + d / 1000);
  return GST_PAD_PROBE_OK;
}

typedef struct {
  GstElement *pipeline;   /* owned */
  GstElement *src;        /* borrowed from pipeline */
  GstElement *volume;     /* borrowed from pipeline */
  GstBus *bus;            /* owned, NULL when stopped */
  PlayerState state;
  guint watch_id;         /* GSource id of the bus watch (0 = none) */

  /* Gapless prewarm (RELEASE_GOALS §1): while a track plays, the next track's
   * pipeline is built and pre-rolled to PAUSED in a worker thread. At EOS the
   * main loop claims it and flips it to PLAYING, instead of tearing everything
   * down and cold-rebuilding (~400 ms: 250 ms tick wait + probe + decoder +
   * fresh audio-server stream; measured 2026-12 on this machine).
   *
   * Ownership: the worker holds one ref on its pipeline for its whole life and
   * publishes that single ref into prewarm_pipe when preroll succeeded (the
   * main loop takes it over with atomic_exchange, and may unref it to cancel).
   * A generation counter cancels stale work: the worker re-checks it before
   * publishing and frees its own pipeline if a newer request replaced it.
   * player_destroy() bumps the generation and waits (bounded) for the worker. */
  _Atomic int prewarm_gen;
  _Atomic int prewarm_active;          /* worker running right now */
  _Atomic(GstElement *) prewarm_pipe;  /* one ref, NULL when none ready */
  guint prewarm_index;                 /* track index of the ready pipeline */
  _Atomic gint64 prewarm_start_us;     /* worker start, for gap_debug timing */
} Player;

/* Start pre-rolling the next track when this much time (s) remains. */
#define PREWARM_MARGIN 5.0

/* Loudness normalization (RELEASE_GOALS §1): the per-track `rgvolume` element
 * (gst-plugins-good, tag-driven ReplayGain / EBU R128) is checked once at
 * startup; when the plugin is missing the toggle is disabled instead of
 * failing pipeline builds (plugin presence varies with distro packaging). */
static gboolean rgvolume_available = FALSE;

/* The single playback-pipeline shape (RELEASE_GOALS §1). With loudness
 * normalization on, `rgvolume` goes between `audioconvert` and the user
 * `volume` element: upstream so the slider/mute stay the final multiplier
 * (downstream would re-boost muted audio and defeat mute). `album-mode=FALSE`
 * forces per-track gain — the property defaults to TRUE and prefers album
 * gain, which contradicts the per-track requirement. Tracks without
 * ReplayGain/R128 tags get `fallback-gain` (0 dB: no change), so the element
 * is inert on untagged libraries by design.
 * Returns a pipeline with one ref taken (the floating ref is sunk) or NULL on
 * failure; the caller owns the ref. The source location is already set. */
static GstElement *build_playback_pipeline(const char *path, gboolean loudnorm) {
  GError *err = NULL;
  GstElement *pipe = gst_parse_launch(
      loudnorm
          ? "filesrc name=src ! decodebin ! audioconvert ! rgvolume name=lnorm"
            " ! volume name=vol ! autoaudiosink"
          : "filesrc name=src ! decodebin ! audioconvert ! volume name=vol"
            " ! autoaudiosink",
      &err);
  if (!pipe) {
    if (err)
      g_error_free(err);
    return NULL;
  }
  g_object_ref_sink(pipe); /* take the floating ref: the caller owns it */
  GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
  g_object_set(src, "location", path, NULL);
  g_object_unref(src);
  if (loudnorm) {
    GstElement *ln = gst_bin_get_by_name(GST_BIN(pipe), "lnorm");
    g_object_set(ln, "album-mode", FALSE, NULL); /* per-track gain, not album-preferring */
    g_object_unref(ln);
    if (gap_debug())
      g_printerr("[gap] pipeline built with rgvolume (loudness normalization)\n");
  }
  return pipe;
}

/* Build a playback pipeline for `path` in PAUSED-ready state, WITHOUT starting
 * playback (used by the prewarm worker). Returns a pipeline with one ref taken
 * (the floating ref is sunk) or NULL on failure. The caller owns the ref and
 * the bus watch is NOT attached (the main loop attaches it after claiming).
 * `loudnorm` snapshots the toggle at request time so a mid-flight toggle
 * cannot mix pipeline shapes inside one prewarm generation. */
static GstElement *build_paused_pipeline(const char *path, AudioTrace *trace,
                                         gboolean loudnorm) {
  GstElement *pipe = build_playback_pipeline(path, loudnorm);
  if (!pipe)
    return NULL;

  /* Preroll: to PAUSED and wait. This does the probe, decoder init and audio
   * stream setup off the main thread, so the switch at EOS is just a state
   * flip. GST_STATE_CHANGE_NO_PREROLL (live sources) is not a failure. */
  if (trace) trace_reset(trace);
  GstStateChangeReturn r = gst_element_set_state(pipe, GST_STATE_PAUSED);
  if (r == GST_STATE_CHANGE_FAILURE) {
    gst_element_set_state(pipe, GST_STATE_NULL);
    g_object_unref(pipe);
    return NULL;
  }
  return pipe;
}

static void player_detach_bus(Player *p) {
  if (p->bus) {
    if (p->watch_id) {
      g_source_remove(p->watch_id);
      p->watch_id = 0;
    }
    while (gst_bus_pop_filtered(p->bus,
                                GST_MESSAGE_ERROR | GST_MESSAGE_EOS)) {}
    g_object_unref(p->bus);
    p->bus = NULL;
  }
}

/* Watch the pipeline's bus on the main loop: the bus "message" signal fires
 * on a GStreamer worker thread, and touching GTK from there is unsafe. */

/* Stop everything and drop the prewarm slot. Bounded wait for an in-flight
 * worker: it holds its own pipeline ref, so destroying the player underneath
 * it would race the publish (the worker re-checks the generation before
 * publishing, so the only hazard left is a worker outliving this struct —
 * the worker only touches atomics in Player and its own pipeline). */
static void player_destroy(Player *p) {
  atomic_fetch_add(&p->prewarm_gen, 1); /* cancel in-flight work */
  for (int i = 0; i < 100 && atomic_load(&p->prewarm_active); i++)
    g_usleep(10 * 1000);
  player_detach_bus(p);
  if (p->pipeline) {
    gst_element_set_state(p->pipeline, GST_STATE_NULL);
    g_object_unref(p->pipeline);
    p->pipeline = NULL;
    p->src = p->volume = NULL;
    p->state = PL_STOPPED;
  }
  GstElement *left = atomic_exchange(&p->prewarm_pipe, NULL);
  if (left) {
    gst_element_set_state(left, GST_STATE_NULL);
    g_object_unref(left);
  }
}

/* ------------------------------------------------------------------ */
/* Window / app state                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
  char *path;     /* owned */
  char *title;    /* owned, may be empty */
  char *artist;   /* owned, may be empty */
  char *album;        /* owned, may be empty (RELEASE_GOALS §2) */
  char *album_artist; /* owned, may be empty */
  char *date;         /* owned, may be empty */
  int track;      /* track number, 0 when unknown */
  int disc;       /* disc number, 0 when unknown */
  double duration;/* seconds, -1 if unknown */
} Track;

/* Sortable playlist columns (RELEASE_GOALS §2 "Column headers + sortable
 * playlist"). SORT_NONE is the natural order: insertion order in the flat
 * view, disc/track order inside album groups when the view is grouped. */
typedef enum { SORT_NONE = 0, SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_LENGTH } SortColumn;

typedef struct {
  GtkApplication *app;
  Player player;

  GList *tracks;              /* list of Track* (owned) */
  guint current;              /* index into tracks, or G_MAXUINT */

  GtkWidget *window;
  int saved_w, saved_h;    /* restored window size (RELEASE_GOALS §2), 0 = unset */
  int saved_x, saved_y;    /* restored window position (X11), 0,0 = unset */
  gboolean saved_set;      /* a position was actually loaded from settings */
  int rest_x, rest_y;      /* where the window sat ~1.2s after map */
  gboolean rest_set;       /* rest_x/rest_y captured (drift guard below) */
  GtkWidget *toast_revealer; /* bottom-overlay error toast (RELEASE_GOALS section 5) */
  GtkWidget *toast_label;
  guint toast_hide_timer;    /* pending auto-dismiss; 0 = none */
  GtkWidget *cover_area;      /* album-art tile next to the now-playing labels */
  GdkPixbuf *cover_pixbuf;    /* owned; NULL -> initial-letter fallback tile */
  char *cover_for_path;       /* path cover_pixbuf was loaded for (change cache) */
  gunichar cover_letter;      /* first char of the track for the fallback tile */
  GtkWidget *title_label;
  GtkWidget *artist_label;
  GtkWidget *time_label;
  GtkWidget *total_label;
  GtkWidget *seekbar;
  GtkAdjustment *pos_adj;
  GtkWidget *volume_scale;
  GtkWidget *mute_button;
  GtkWidget *mute_icon;      /* image inside mute_button */
  GtkWidget *loudnorm_button; /* loudness normalization toggle (RELEASE_GOALS §1) */
  GtkWidget *group_button;    /* "group by album" view toggle (RELEASE_GOALS §2) */
  GtkWidget *play_button;
  GtkWidget *play_icon;       /* image inside play_button */
  GtkWidget *repeat_button;
  GtkWidget *repeat_icon;
  GtkWidget *shuffle_button;
  GtkWidget *shuffle_icon;
  GtkWidget *playlist_box;    /* GtkListBox */
  GtkWidget *playlist_header_label; /* "Playlist" / "Playlist — grouped by album" */
  GtkWidget *search_entry;    /* live playlist filter (RELEASE_GOALS §2) */
  GtkWidget *search_count_label; /* "N of M" / "no matches" while filtering */
  char *filter;               /* lowercased query; NULL/empty = no filtering */

  /* Named playlists (RELEASE_GOALS §3 "Named playlists"): the playlist this
   * session is bound to, or NULL when the live list is scratch (session
   * only). While bound, every save_session() also refreshes that playlist's
   * group in playlists.ini, so adds, removes, reorders and the play position
   * all persist into the named playlist itself. */
  char *playlist_name;
  GtkWidget *playlist_menu_button; /* "Playlists" picker on the header row */
  GtkWidget *playlist_popover;     /* dialog window, rebuilt by refresh_playlist_menu() */

  /* Drag-to-reorder (RELEASE_GOALS §3 "Move tracks"): the row currently
   * showing the insertion line, and which side the dragged track would
   * land on. Cleared on drag leave, drop, drag-end and drag-cancel. */
  GtkWidget *reorder_line_row; /* not owned; NULL when no line is shown */
  gboolean reorder_line_after; /* TRUE = line below the row, FALSE = above */

  RepeatMode repeat_mode;     /* off / all / one */
  gboolean shuffle;           /* separate axis from repeat (MPRIS ShuffleStatus) */
  gboolean muted;             /* mute toggle (RELEASE_GOALS §1): the volume
                               * element carries the real level, so unmuting
                               * restores it with no extra bookkeeping */
  gboolean loudnorm;          /* loudness normalization (RELEASE_GOALS §1):
                               * optional per-track rgvolume in the pipeline;
                               * persisted, off by default */
  double volume;              /* user's volume level, persisted in settings */
  guint *queue;               /* play-order permutation of track indices (owned) */
  guint queue_len, queue_pos; /* valid only when !queue_dirty && shuffle */
  gboolean queue_dirty;       /* set on add/remove/clear or shuffle toggle */

  /* Album grouping view (RELEASE_GOALS §2). Presentation-only: `tracks` stays
   * the canonical order and playback keeps working over it, so toggling the
   * view never changes what plays next. `groups` is the view model, rebuilt
   * whenever the playlist or the toggle changes (see rebuild_playlist_rows). */
  gboolean group_by_album;
  GArray *groups;             /* owned; album groups of the current view */

  /* Column sort (RELEASE_GOALS §2 "Column headers + sortable playlist").
   * Presentation-only like grouping and filtering: `tracks` stays the
   * canonical order and playback keeps working over it, so sorting can
   * never change what plays next; clearing the sort restores the add order
   * exactly. The header bar widgets are indexed by SortColumn and created
   * in build_window(). */
  SortColumn sort_col;
  gboolean sort_desc;         /* only meaningful while sort_col != SORT_NONE */
  GtkWidget *sort_header_button[SORT_LENGTH + 1];
  GtkWidget *sort_header_label[SORT_LENGTH + 1];

  guint tick_id;

  /* Seek accuracy feedback (RELEASE_GOALS §1): optimistic slider gated by
   * `seeking` + poll-to-confirm. While a user seek is in flight the tick
   * suppresses its slider/label overwrite and shows a "seeking…" state;
   * confirmation polls player_position() until it settles near the target
   * (bus messages don't arrive per-seek — measured — so they are not used),
   * then the slider snaps to the real queried position. `seek_gen` is bumped
   * on track change/stop so a late confirmation is discarded. */
  struct {
    gboolean active;
    double target;  /* where the user wants to land (drag moves it) */
    double issued;  /* last target actually sent to the pipeline */
    int stable;     /* consecutive polls within tolerance of target */
    gint64 deadline;/* monotonic ms; after this accept the query result */
    guint gen;      /* seek_gen when the seek started */
  } seeking;
  guint seek_gen;

  /* Session resume (RELEASE_GOALS §3 playlist persistence): position to
   * resume at once the restored playlist's current track is loaded. Set by
   * restore_session(); the first tick whose position query succeeds (the
   * preroll finished) issues the seek and clears it. < 0 = no resume. */
  double resume_pos;

  /* MPRIS 2 export handle (RELEASE_GOALS §4). NULL when there is no session
   * bus or the bus name is taken; every export call tolerates NULL, so the
   * UI code never checks it. */
  Mpris *mpris;
} AppWin;

static const char *TRACK_CSS_CURRENT = "current";

static void seek_cancel(AppWin *w); /* defined with the seek logic below */

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void fmt_time(double seconds, char *out, size_t n) {
  if (seconds < 0) { snprintf(out, n, "--:--"); return; }
  int s = (int)seconds;
  if (s >= 3600)
    snprintf(out, n, "%d:%02d:%02d", s / 3600, (s % 3600) / 60, s % 60);
  else
    snprintf(out, n, "%d:%02d", s / 60, s % 60);
}

static char *file_stem(const char *path) {
  /* "dir/My Song.mp3" -> "My Song" */
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  const char *dot = strrchr(base, '.');
  size_t len = dot && dot > base ? (size_t)(dot - base) : strlen(base);
  if (len == 0) return g_strdup("?");
  return g_strndup(base, len);
}

/* Alert response: nothing to branch on for an OK-only alert — just drop
 * the reference taken from gtk_alert_dialog_new() (the task's own ref
 * keeps the object alive through this callback). */
static void on_alert_response(GObject *dlg, GAsyncResult *res,
                              gpointer user_data) {
  (void)user_data;
  gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dlg), res, NULL);
  g_object_unref(dlg);
}

/* OK-only alert, parented to `parent` (not always the main window: the
 * name-prompt dialogs raise their own errors while modal).
 *
 * Presented through gtk_alert_dialog_choose()/finish(), which exists on
 * every GTK 4.10+. The previous window calls (set_title/transient_for/
 * present) broke on GTK 4.25+, where GtkAlertDialog stopped being a
 * GtkWindow and became a plain GObject spawning an internal message
 * dialog: those calls all tripped GTK_IS_WINDOW assertions and the alert
 * was never shown — silently. choose() delegates to the platform's
 * message dialog on both generations. */
static void show_alert_on(GtkWidget *parent, const char *message,
                          char *detail /* may be NULL */) {
  GtkAlertDialog *dlg = gtk_alert_dialog_new(message);
  if (detail)
    gtk_alert_dialog_set_detail(dlg, detail);
  g_free(detail);
  const char *buttons[] = { "OK", NULL };
  gtk_alert_dialog_set_buttons(dlg, buttons);
  gtk_alert_dialog_choose(dlg, GTK_WINDOW(parent), NULL,
                          on_alert_response, NULL);
}

static void show_alert(AppWin *w, const char *message, char *detail /* may be NULL */) {
  show_alert_on(w->window, message, detail);
}

/* Error toast (RELEASE_GOALS section 5, "Error surfacing"): a non-modal banner
 * pinned above the playlist. A modal alert on the playback-error path both
 * interrupted the music and, on this GTK build, tripped GTK_IS_WINDOW
 * assertions inside GtkAlertDialog -- the toast sidesteps both. */
static gboolean toast_hide(gpointer user_data) {
  AppWin *w = user_data;
  if (w->toast_revealer)
    gtk_revealer_set_reveal_child(GTK_REVEALER(w->toast_revealer), FALSE);
  w->toast_hide_timer = 0;
  return G_SOURCE_REMOVE;
}

static void show_toast(AppWin *w, const char *message) {
  if (!w->toast_label)
    return;
  gtk_label_set_text(GTK_LABEL(w->toast_label), message);
  if (w->toast_hide_timer) {
    g_source_remove(w->toast_hide_timer);
    w->toast_hide_timer = 0;
  }
  gtk_revealer_set_reveal_child(GTK_REVEALER(w->toast_revealer), TRUE);
  w->toast_hide_timer = g_timeout_add_seconds(6, toast_hide, w);
}

/* ------------------------------------------------------------------ */
/* Player glue                                                         */
/* ------------------------------------------------------------------ */

static void auto_advance(AppWin *w); /* defined with the repeat/shuffle code */
static void silent_reflip_schedule(AppWin *w); /* defined above auto_advance */
static void save_session(AppWin *w);    /* defined with the session persistence code */
static void restore_session(AppWin *w); /* defined with the session persistence code */
static void free_track(gpointer p);             /* defined with the playlist actions */
static void clear_live_playlist(AppWin *w);     /* defined with the playlist actions */
static void update_playlist_header(AppWin *w);  /* defined with the named-playlist code */
static void refresh_playlist_menu(AppWin *w);   /* defined with the named-playlist code */
static GKeyFile *playlists_load(void);          /* defined with the named-playlist code */
static void playlists_store(GKeyFile *kf);      /* defined with the named-playlist code */

/* Watch the pipeline's bus on the main loop: the bus "message" signal fires
 * on a GStreamer worker thread, and touching GTK from there is unsafe. */
static void player_watch_bus(gpointer w, Player *p); /* defined below */

/* Delivered on the main loop thread (gst_bus_add_watch), so it is safe to
 * touch GTK widgets here. */
static gboolean on_bus_message(GstBus *bus, GstMessage *msg, gpointer user_data) {
  AppWin *w = user_data;
  (void)bus;
  switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
      GError *err = NULL; gchar *dbg = NULL;
      gst_message_parse_error(msg, &err, &dbg);
      /* Surface, don't block: the toast carries the underlying GError
       * while the pipeline tears itself down around it. */
      char *toast_msg = g_strdup_printf("Playback error: %s",
                                        err ? err->message : "unknown error");
      show_toast(w, toast_msg);
      g_free(toast_msg);
      if (err) g_error_free(err);
      g_free(dbg);
      break;
    }
    case GST_MESSAGE_EOS:
      /* The track finished on its own. Advance RIGHT HERE, from the bus
       * watch on the main loop, instead of setting a flag and waiting for
       * the next 250 ms UI tick: that wait alone was most of the audible
       * inter-track silence (measured: of a ~400 ms total gap, ~250 ms).
       * Only while PLAYING — a PAUSED pipeline does not emit EOS. */
      if (w->player.state == PL_PLAYING)
        auto_advance(w);
      break;
    default:
      break;
  }
  return TRUE; /* keep watching */
}

/* Watch the pipeline's bus on the main loop: the bus "message" signal fires
 * on a GStreamer worker thread, and touching GTK from there is unsafe. */
static void player_watch_bus(gpointer w, Player *p) {
  p->bus = gst_element_get_bus(p->pipeline);
  p->watch_id = gst_bus_add_watch(p->bus, on_bus_message, w);
}

/* Take over an already-built pipeline (consumes one ref): handles, trace
 * probe and bus watch. Used for both the cold path and the gapless switch-in
 * of a prewarmed pipeline. */
static void player_attach(AppWin *w, GstElement *pipe, AudioTrace *trace) {
  Player *p = &w->player;
  p->pipeline = pipe;
  p->src = gst_bin_get_by_name(GST_BIN(pipe), "src");
  p->volume = gst_bin_get_by_name(GST_BIN(pipe), "vol");
  if (trace) {
    /* Timestamp the first and last sample of this track (RELEASE_GOALS §1
     * validation plan: measure the gap at the sink, not by bus-message timing). */
    GstPad *vp = gst_element_get_static_pad(p->volume, "sink");
    gst_pad_add_probe(vp, GST_PAD_PROBE_TYPE_BUFFER,
                      (GstPadProbeCallback)on_buf_trace, trace, NULL);
    g_object_unref(vp);
  }
  player_watch_bus(w, p);
  /* keep the user's volume + mute setting */
  double v = gtk_range_get_value(GTK_RANGE(w->volume_scale));
  g_object_set(p->volume, "volume", v, "mute", w->muted, NULL);
}

/* ------------------------------------------------------------------ */
/* Gapless prewarm (RELEASE_GOALS §1)                                 */
/* ------------------------------------------------------------------ */

static int pick_next(AppWin *w); /* defined with the repeat/shuffle code */

/* Build + pre-roll the NEXT track in a worker thread while the current one
 * plays. The worker holds the pipeline's only ref; on success it publishes it
 * into prewarm_pipe (generation-checked), otherwise it frees its own copy. */
typedef struct {
  AppWin *w;
  char *path;
  int gen;
  gboolean loudnorm; /* snapshot of the toggle at request time */
} PrewarmJob;

static gpointer prewarm_worker(gpointer data) {
  PrewarmJob *job = data;
  AppWin *w = job->w;
  Player *p = &w->player;

  GstElement *pipe = build_paused_pipeline(job->path, NULL, job->loudnorm);
  if (pipe && atomic_load(&p->prewarm_gen) != job->gen) {
    /* Cancelled by a newer request or a player destroy while prerolling. */
    gst_element_set_state(pipe, GST_STATE_NULL);
    g_object_unref(pipe);
    pipe = NULL;
  }
  if (pipe && atomic_load(&p->prewarm_active)) {
    atomic_store(&p->prewarm_pipe, pipe); /* publish our one ref */
    if (gap_debug())
      g_printerr("[gap] prewarm ready: %s (%.1f ms after request)\n", job->path,
                 (double)(g_get_monotonic_time() - atomic_load(&p->prewarm_start_us)) / 1000.0);
  } else if (pipe) {
    gst_element_set_state(pipe, GST_STATE_NULL);
    g_object_unref(pipe);
  }

  atomic_store(&p->prewarm_active, 0);
  g_free(job->path);
  g_free(job);
  return NULL;
}

static void prewarm_start(AppWin *w) {
  Player *p = &w->player;
  int next = pick_next(w);
  if (next < 0) return; /* end of list, repeat off: nothing to prewarm */
  if (next == -2) return; /* repeat-one: replayed via seek, no new pipeline */

  Track *t = g_list_nth_data(w->tracks, (guint)next);
  if (!t) return;

  PrewarmJob *job = g_new0(PrewarmJob, 1);
  job->w = w;
  job->path = g_strdup(t->path);
  job->gen = atomic_load(&p->prewarm_gen);
  job->loudnorm = w->loudnorm;
  p->prewarm_index = (guint)next;
  atomic_store(&p->prewarm_start_us, g_get_monotonic_time());
  atomic_store(&p->prewarm_active, 1);
  g_thread_new("cascara-prewarm", prewarm_worker, job);
}

/* Claim the ready pipeline if it matches `index`; NULL otherwise (and frees a
 * stale one, which can only be left over from a cancelled request). */
static GstElement *gap_claim_prewarm(AppWin *w, guint index) {
  Player *p = &w->player;
  GstElement *pipe = atomic_exchange(&p->prewarm_pipe, NULL);
  if (!pipe) return NULL;
  if (p->prewarm_index != index) {
    /* Wrong track (playlist changed since the request): drop it. */
    gst_element_set_state(pipe, GST_STATE_NULL);
    g_object_unref(pipe);
    return NULL;
  }
  return pipe; /* caller owns the one ref */
}

static gboolean gap_prewarm_ready(AppWin *w) {
  return atomic_load(&w->player.prewarm_pipe) != NULL;
}

static void player_load(AppWin *w, const char *path) {
  player_destroy(&w->player);

  // Local files: filesrc -> decodebin. (uridecodebin is used by some players,
  // but on certain GStreamer builds it does not answer position queries; the
  // explicit pipeline below works uniformly for local audio.) The optional
  // per-track rgvolume element rides along when loudness normalization is on
  // (RELEASE_GOALS §1) — same builder as the prewarm path, so every pipeline
  // has one shape.
  GstElement *pipe = build_playback_pipeline(path, w->loudnorm);
  if (!pipe) {
    show_alert(w, "Could not create playback pipeline", g_strdup(path));
    return;
  }

  player_attach(w, pipe, &trace_cur);
}

static void player_play(AppWin *w) {
  if (!w->player.pipeline) return;
  gst_element_set_state(w->player.pipeline, GST_STATE_PLAYING);
  w->player.state = PL_PLAYING;
}

static void player_pause(AppWin *w) {
  if (w->player.state != PL_PLAYING) return;
  gst_element_set_state(w->player.pipeline, GST_STATE_PAUSED);
  w->player.state = PL_PAUSED;
}

static void player_seek(AppWin *w, double seconds) {
  if (!w->player.pipeline || seconds < 0) return;
  if (gap_debug()) g_printerr("[seek] -> %.2fs\n", seconds); /* seek-count instrumentation (validation plan) */
  gst_element_seek_simple(w->player.pipeline, GST_FORMAT_TIME,
                          GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT,
                          (gint64)(seconds * 1e9));
}

static double player_position(AppWin *w) {
  if (!w->player.pipeline) return -1;
  gint64 pos = 0;
  if (gst_element_query_position(w->player.pipeline, GST_FORMAT_TIME, &pos) && pos >= 0)
    return (double)pos / 1e9;
  return -1;
}

static double player_duration(AppWin *w) {
  if (!w->player.pipeline) return -1;
  gint64 dur = 0;
  if (gst_element_query_duration(w->player.pipeline, GST_FORMAT_TIME, &dur) && dur > 0)
    return (double)dur / 1e9;
  return -1;
}

/* ------------------------------------------------------------------ */
/* Seek accuracy feedback (RELEASE_GOALS §1)                           */
/* ------------------------------------------------------------------ */
/* Measured 2026-12 on this system: gst_element_seek_simple is
 * non-blocking and query_position can transiently return -1 while the
 * flush repositions (~20 ms for local files); no ASYNC_DONE or
 * STREAM_START bus message arrives per user seek with playbin, so the
 * bus watch cannot be the completion trigger. Completion is therefore
 * confirmed by polling: once the position query succeeds, lands within
 * SEEK_TOLERANCE_S of the target and holds there for SEEK_STABLE_POLLS
 * consecutive 250 ms ticks, the "seeking…" state ends and the slider
 * snaps to the real queried position (the "snap to the real position"
 * the goal asks for). If the deadline expires first, the state ends by
 * accepting whatever the query returns — graceful degradation if a seek
 * never confirms. Everything runs on the existing tick; no new threads. */

#define SEEK_DEADBAND_S   1.5  /* slider moves <= this are not user seeks */
#define SEEK_TOLERANCE_S  1.0  /* "at target": query this close to target */
#define SEEK_STABLE_POLLS 2    /* consecutive matching polls to confirm */
#define SEEK_DEADLINE_MS  2000 /* accept the query result after this long */

static void seek_ui_clear(AppWin *w) {
  w->seeking.active = FALSE;
  gtk_widget_remove_css_class(w->seekbar, "seeking");
  gtk_widget_remove_css_class(w->time_label, "seeking");
}

/* Abandon an in-flight seek without snapping (track change or stop — the
 * old pipeline's position is meaningless now). Also bumps seek_gen so a
 * confirmation racing this call is still discarded. */
static void seek_cancel(AppWin *w) {
  if (!w->seeking.active) return;
  w->seek_gen++;
  seek_ui_clear(w);
}

/* End the seeking state; with pos >= 0, snap the slider and time label
 * to the real (queried) position. */
static void seek_end(AppWin *w, double pos) {
  seek_ui_clear(w);
  if (pos >= 0) {
    gtk_adjustment_set_value(w->pos_adj, pos);
    char buf[32];
    fmt_time(pos, buf, sizeof buf);
    gtk_label_set_text(GTK_LABEL(w->time_label), buf);
  }
}

static void seek_begin(AppWin *w, double target) {
  w->seeking.active = TRUE;
  w->seeking.target = w->seeking.issued = target;
  w->seeking.stable = 0;
  w->seeking.deadline = g_get_monotonic_time() / 1000 + SEEK_DEADLINE_MS;
  w->seeking.gen = w->seek_gen;
  gtk_widget_add_css_class(w->seekbar, "seeking");
  gtk_widget_add_css_class(w->time_label, "seeking");
  gtk_label_set_text(GTK_LABEL(w->time_label), "seeking\xe2\x80\xa6"); /* seeking… */
}

/* Called from on_tick while seeking.active: re-seek (throttled to one per
 * tick, so a drag cannot cause a seek storm) if the gesture moved the
 * target, else poll the position for confirmation. */
static void seek_poll(AppWin *w) {
  if (w->seeking.gen != w->seek_gen || w->player.state == PL_STOPPED ||
      !w->player.pipeline) {
    seek_cancel(w);
    return;
  }
  if (fabs(w->seeking.target - w->seeking.issued) > SEEK_DEADBAND_S) {
    player_seek(w, w->seeking.target);
    w->seeking.issued = w->seeking.target;
    w->seeking.stable = 0;
    return;
  }
  double pos = player_position(w);
  if (pos >= 0 && fabs(pos - w->seeking.target) <= SEEK_TOLERANCE_S) {
    if (++w->seeking.stable >= SEEK_STABLE_POLLS) {
      seek_end(w, pos); /* confirmed: snap to the real position */
      return;
    }
  } else {
    w->seeking.stable = 0; /* -1 (flush window) or off target: keep polling */
  }
  if (g_get_monotonic_time() / 1000 >= w->seeking.deadline)
    seek_end(w, pos); /* never confirmed: accept whatever the query returns */
}

/* ------------------------------------------------------------------ */
/* Playlist UI                                                         */
/* ------------------------------------------------------------------ */
/* Rows are hand-built GtkListBoxRows, and every handler used to assume
 * "row i is track i". Album grouping breaks that on purpose: album headers
 * are rows too, and tracks move inside their album, so the mapping now lives
 * on the rows themselves (a RowRef stored on each widget) instead of in a
 * position. Selection, activation and marking all read that one mapping.
 *
 * Grouping is presentation-only. `tracks` stays the canonical order and
 * playback keeps working over it — pick_next(), the shuffle queue and
 * prev/next are untouched — so toggling the view can never change what plays
 * next, and toggling it off restores the original row order exactly. */

static void update_now_playing(AppWin *w); /* defined with the now-playing code */

/* Column widths in characters: fixed so the rows stay aligned column-for-
 * column (and line up with the header bar above the list), with
 * end-ellipsizing so long values cannot push the other columns out. */
#define ALBUM_COLUMN_CHARS 22
#define ARTIST_COLUMN_CHARS 20
#define DURATION_COLUMN_CHARS 8 /* fits "12:34:56"; tabular numerals keep it steady */

/* What a listbox row *is*. Stored as GObject data on the row widget and freed
 * with it, so a row can never be mistaken for a different track. */
typedef struct {
  gboolean header;  /* album header row instead of a track row */
  guint track;      /* index into w->tracks (unused when header) */
  guint group;      /* index into w->groups */
  GtkWidget *artist; /* the row's artist label; hidden while the view is grouped */
  GtkWidget *album; /* the row's album label; hidden while the view is grouped */
} RowRef;

/* One album of the grouped view. */
typedef struct {
  char *key;   /* normalized grouping key (album artist + album title) */
  char *album; /* album title; NULL for the synthetic "(no album)" group */
  char *artist;/* album artist when tagged, else the first track artist */
  gboolean artist_is_album_artist; /* upgrade rule, see compute_view() */
  char *date;  /* first non-empty date in the group; NULL when there is none */
  GArray *entries; /* GroupEntry, sorted into display order */
} AlbumGroup;

/* A track's place inside its album: its index in w->tracks (the stable
 * tie-breaker), the two numbers the album sort uses, and — while a column
 * sort is active — its display rank in the global sorted order, so the
 * grouped view can order each album's tracks by that column too. */
typedef struct {
  guint index;
  int disc;
  int track;
  int pos; /* -1 while no column sort is active */
} GroupEntry;

static const char ROW_REF_KEY[] = "cascara-row";

static RowRef *row_ref(GtkWidget *row) {
  return row ? g_object_get_data(G_OBJECT(row), ROW_REF_KEY) : NULL;
}

static void attach_row_ref(GtkWidget *row, gboolean header, guint track,
                           guint group, GtkWidget *artist, GtkWidget *album) {
  RowRef *r = g_new(RowRef, 1);
  r->header = header;
  r->track = track;
  r->group = group;
  r->artist = artist;
  r->album = album;
  g_object_set_data_full(G_OBJECT(row), ROW_REF_KEY, r, g_free);
}

/* The listbox row showing `track`, or NULL. Linear on purpose: the answer has
 * to agree with the widget tree, and playlists here are small. */
static GtkWidget *row_for_track(GtkWidget *box, guint track) {
  for (GtkWidget *c = gtk_widget_get_first_child(box); c;
       c = gtk_widget_get_next_sibling(c)) {
    RowRef *r = row_ref(c);
    if (r && !r->header && r->track == track) return c;
  }
  return NULL;
}

/* Keep the listbox selection on the current track (used after a rebuild,
 * where the old row widgets — and with them the selection — are gone). */
static void select_current_row(AppWin *w) {
  if (w->current == G_MAXUINT) return;
  GtkWidget *row = row_for_track(w->playlist_box, w->current);
  if (row)
    gtk_list_box_select_row(GTK_LIST_BOX(w->playlist_box), GTK_LIST_BOX_ROW(row));
}

/* ------------------------------------------------------------------ */
/* Search / filter (RELEASE_GOALS §2)                                  */
/* ------------------------------------------------------------------ */
/* The filter box above the playlist narrows the *visible* rows only:
 * `tracks`, the playback order and the shuffle queue are untouched (the
 * same presentation-only rule album grouping follows), and clearing the
 * query restores exactly the same list. A track matches when the query is
 * a case-insensitive substring of anything the row shows: its title (or
 * file name when untagged), artist, album artist or album.
 *
 * In the grouped view an album header is shown only while at least one of
 * its tracks is visible — the §2 interaction note: a filter must never
 * hide a header that still has tracks under it — and the header counts
 * matches out of the album's total. */

static gboolean text_contains_ci(const char *haystack, const char *needle_lc) {
  if (!needle_lc || !*needle_lc) return TRUE;
  if (!haystack || !*haystack) return FALSE;
  char *h = g_utf8_strdown(haystack, -1);
  gboolean hit = g_strstr_len(h, -1, needle_lc) != NULL;
  g_free(h);
  return hit;
}

static gboolean track_matches_filter(const Track *t, const char *needle_lc) {
  if (!needle_lc || !*needle_lc) return TRUE;
  /* The file stem: what an untagged track's row shows as its title. */
  char *stem = file_stem(t->path);
  gboolean hit = text_contains_ci(stem, needle_lc)
              || text_contains_ci(t->title, needle_lc)
              || text_contains_ci(t->artist, needle_lc)
              || text_contains_ci(t->album_artist, needle_lc)
              || text_contains_ci(t->album, needle_lc);
  g_free(stem);
  return hit;
}

/* Store the query (trimmed, lowercased) for rebuild_playlist_rows(). */
static void set_filter(AppWin *w, const char *text) {
  g_free(w->filter);
  w->filter = NULL;
  char *raw = g_strdup(text ? text : "");
  char *trimmed = g_strstrip(raw);
  if (*trimmed)
    w->filter = g_utf8_strdown(trimmed, -1);
  g_free(raw);
}

/* The "N of M" label beside the entry; hidden while no filter is active.
 * Called from rebuild_playlist_rows so the count can never drift from the
 * rows on screen. */
static void update_search_count(AppWin *w) {
  if (!w->search_count_label) return; /* defensive: pre-window callers */
  const char *q = w->filter;
  if (!q || !*q) {
    gtk_widget_set_visible(w->search_count_label, FALSE);
    return;
  }
  guint total = 0, shown = 0;
  for (GList *l = w->tracks; l; l = l->next) {
    total++;
    if (track_matches_filter(l->data, q)) shown++;
  }
  char buf[48];
  if (shown == 0) {
    g_snprintf(buf, sizeof buf, "no matches");
    gtk_widget_add_css_class(w->search_count_label, "search-none");
  } else {
    g_snprintf(buf, sizeof buf, "%u of %u", shown, total);
    gtk_widget_remove_css_class(w->search_count_label, "search-none");
  }
  gtk_label_set_text(GTK_LABEL(w->search_count_label), buf);
  gtk_widget_set_visible(w->search_count_label, TRUE);
}

/* ------------------------------------------------------------------ */
/* Column sort (RELEASE_GOALS §2 "Column headers + sortable playlist")  */
/* ------------------------------------------------------------------ */
/* Clicking a header sorts the visible rows by that column; clicking the same
 * header again reverses it; a third click clears back to the natural order.
 * Presentation-only like grouping and filtering: `tracks`, the playback
 * order and the shuffle queue are untouched, and clearing the sort restores
 * the add order exactly. In the grouped view the column orders the tracks
 * *within* each album (the §2 interaction note); the albums themselves stay
 * alphabetical and disc/track order returns when the sort is cleared.
 *
 * String columns compare the text the row shows — the title falls back to
 * the file stem, the artist falls back to the album artist — case-
 * insensitively, the way the grouping key does; the length column compares
 * durations numerically (unknown durations, -1, sort first ascending).
 * Ties always fall back to the insertion index, in both directions, so the
 * order is total and does not depend on the sort being stable. */

static const char *sort_column_name(SortColumn c) {
  static const char *names[] = {"", "Title", "Artist", "Album", "Length"};
  return names[c];
}

/* settings.ini spelling of the same columns. */
static const char *sort_column_ini(SortColumn c) {
  static const char *names[] = {"none", "title", "artist", "album", "length"};
  return names[c];
}

static SortColumn parse_sort_column(const char *name) {
  for (int i = SORT_NONE; i <= SORT_LENGTH; i++)
    if (g_strcmp0(name, sort_column_ini((SortColumn)i)) == 0)
      return (SortColumn)i;
  return SORT_NONE; /* unknown or missing: the natural order */
}

/* What the artist column shows (and sorts by): the track artist, falling
 * back to the album artist for files tagged only with TPE2. Empty string
 * when neither is present — the row then shows a dash, like the album one. */
static const char *track_artist_text(const Track *t) {
  if (t->artist && t->artist[0]) return t->artist;
  if (t->album_artist && t->album_artist[0]) return t->album_artist;
  return "";
}

/* One track's sort key: the lowercased display text (string columns, owned)
 * or the duration (length column), plus the insertion index tie-breaker. */
typedef struct {
  guint index;
  char *key; /* owned; NULL for the length column */
  double num;
} SortKey;

static char *sort_key_text(SortColumn col, const Track *t) {
  const char *s = NULL;
  if (col == SORT_TITLE)
    s = t->title[0] ? t->title : NULL; /* untagged: the row shows the stem */
  else if (col == SORT_ARTIST)
    s = track_artist_text(t);
  else if (col == SORT_ALBUM)
    s = t->album;
  char *lower;
  if (s && *s) {
    lower = g_utf8_strdown(s, -1);
  } else {
    char *stem = file_stem(t->path);
    lower = g_utf8_strdown(stem, -1);
    g_free(stem);
  }
  return lower;
}

/* Direction rides in a file-scope flag because GArray comparators take no
 * user data; single-threaded UI, set and cleared around the one sort call. */
static gboolean sort_cmp_desc;

static int cmp_sort_key(gconstpointer pa, gconstpointer pb) {
  const SortKey *a = pa, *b = pb;
  int c;
  if (a->key && b->key)
    c = g_utf8_collate(a->key, b->key);
  else
    c = a->num < b->num ? -1 : (a->num > b->num ? 1 : 0);
  if (c == 0)
    return a->index < b->index ? -1 : (a->index > b->index ? 1 : 0);
  return sort_cmp_desc ? -c : c;
}

/* Orders one album's entries by the global display rank (see build_sort_order). */
static int cmp_group_entry_pos(gconstpointer pa, gconstpointer pb) {
  const GroupEntry *a = pa, *b = pb;
  return a->pos < b->pos ? -1 : (a->pos > b->pos ? 1 : 0);
}

/* The display order for the current sort. `order` is a fresh GArray of track
 * indices in display order (the identity order when no column sort is
 * active); `pos_out` — when a sort is active — receives a malloc'd
 * index -> display-rank map so the grouped view can order each album's
 * entries the same way. The caller frees both (pos_out may be NULL). */
static void build_sort_order(AppWin *w, GArray *all, GArray **order_out,
                             guint **pos_out) {
  guint n = all->len;
  *order_out = g_array_new(FALSE, FALSE, sizeof(guint));
  *pos_out = NULL;
  for (guint i = 0; i < n; i++)
    g_array_append_val(*order_out, i);
  if (w->sort_col == SORT_NONE || n < 2)
    return; /* identity order: nothing to sort */

  GArray *keys = g_array_new(FALSE, FALSE, sizeof(SortKey));
  for (guint i = 0; i < n; i++) {
    Track *t = g_array_index(all, Track *, i);
    SortKey k;
    k.index = i;
    k.key = NULL;
    k.num = -1.0;
    if (w->sort_col == SORT_LENGTH)
      k.num = t->duration;
    else
      k.key = sort_key_text(w->sort_col, t);
    g_array_append_val(keys, k);
  }
  sort_cmp_desc = w->sort_desc;
  g_array_sort(keys, cmp_sort_key);
  sort_cmp_desc = FALSE;

  g_array_set_size(*order_out, 0);
  *pos_out = g_new(guint, n);
  for (guint i = 0; i < keys->len; i++) {
    SortKey *k = &g_array_index(keys, SortKey, i);
    g_array_append_val(*order_out, k->index);
    (*pos_out)[k->index] = i;
    g_free(k->key);
  }
  g_array_free(keys, TRUE);
}

/* Sync the header bar with the sort state: the active column shows an arrow
 * (▲ ascending, ▼ descending) and picks up the accent colour; the others
 * show their plain name. Called after build_window creates the bar and on
 * every sort change. */
static void update_sort_headers(AppWin *w) {
  static const char *up = "\342\226\262";   /* ▲ */
  static const char *down = "\342\226\274"; /* ▼ */
  for (SortColumn c = SORT_TITLE; c <= SORT_LENGTH; c++) {
    if (!w->sort_header_button[c]) continue; /* defensive: pre-window callers */
    gboolean active = (w->sort_col == c);
    char *text = active ? g_strdup_printf("%s %s", sort_column_name(c),
                                          w->sort_desc ? down : up)
                        : g_strdup(sort_column_name(c));
    gtk_label_set_text(GTK_LABEL(w->sort_header_label[c]), text);
    g_free(text);
    if (active)
      gtk_widget_add_css_class(w->sort_header_button[c], "sorted");
    else
      gtk_widget_remove_css_class(w->sort_header_button[c], "sorted");
  }
}

/* ------------------------------------------------------------------ */
/* Album grouping (RELEASE_GOALS §2)                                   */
/* ------------------------------------------------------------------ */

/* Grouping key of a track: the album artist when the file has one, else the
 * track artist, combined with the album title, both compared
 * case-insensitively. The fallback to the track artist is what keeps a
 * consistently tagged album from splitting in two when only some of its
 * tracks carry TPE2. Tracks with no album tag at all share one synthetic
 * group rather than being dropped or scattered. */
static char *album_group_key(const Track *t) {
  if (!t->album[0])
    return g_strdup("(no album)");
  char *who = g_utf8_strdown(t->album_artist[0] ? t->album_artist : t->artist, -1);
  char *title = g_utf8_strdown(t->album, -1);
  char *key = g_strdup_printf("%s\x1f%s", who, title); /* \x1f: cannot occur in a title */
  g_free(who);
  g_free(title);
  return key;
}

/* The group with `key`, created on first use. Returns a pointer that stays
 * valid until the next compute_view() (appending can realloc the array). */
static AlbumGroup *find_group(AppWin *w, const char *key) {
  for (guint i = 0; i < w->groups->len; i++) {
    AlbumGroup *g = &g_array_index(w->groups, AlbumGroup, i);
    if (g_strcmp0(g->key, key) == 0) return g;
  }
  AlbumGroup fresh;
  memset(&fresh, 0, sizeof fresh);
  fresh.key = g_strdup(key);
  fresh.entries = g_array_new(FALSE, FALSE, sizeof(GroupEntry));
  g_array_append_val(w->groups, fresh);
  return &g_array_index(w->groups, AlbumGroup, w->groups->len - 1);
}

/* Within an album: disc number, then track number, both numerically (so 2
 * sorts before 10, not after 1), then insertion order when either number is
 * missing. Comparing the index as well makes the order total, so the result
 * does not depend on the sort being stable. */
static int cmp_group_entry(gconstpointer pa, gconstpointer pb) {
  const GroupEntry *a = pa, *b = pb;
  if (a->disc && b->disc && a->disc != b->disc) return a->disc < b->disc ? -1 : 1;
  if (a->track && b->track && a->track != b->track) return a->track < b->track ? -1 : 1;
  return a->index < b->index ? -1 : (a->index > b->index ? 1 : 0);
}

/* Albums alphabetically; the synthetic "(no album)" group always sorts last. */
static int cmp_album_group(gconstpointer pa, gconstpointer pb) {
  const AlbumGroup *a = pa, *b = pb;
  gboolean a_none = !a->album || !a->album[0];
  gboolean b_none = !b->album || !b->album[0];
  if (a_none || b_none) return a_none ? (b_none ? 0 : 1) : -1;
  return g_utf8_collate(a->album, b->album);
}

static void clear_groups(AppWin *w) {
  if (!w->groups) return;
  for (guint i = 0; i < w->groups->len; i++) {
    AlbumGroup *g = &g_array_index(w->groups, AlbumGroup, i);
    g_free(g->key);
    g_free(g->album);
    g_free(g->artist);
    g_free(g->date);
    g_array_free(g->entries, TRUE);
  }
  g_array_free(w->groups, TRUE);
  w->groups = NULL;
}

/* (Re)build the album groups from w->tracks: one group per album artist +
 * album title, tracks sorted by disc/track number, groups sorted by album. */
static void compute_view(AppWin *w) {
  clear_groups(w);
  w->groups = g_array_new(FALSE, FALSE, sizeof(AlbumGroup));

  guint i = 0;
  for (GList *l = w->tracks; l; l = l->next, i++) {
    Track *t = l->data;
    char *key = album_group_key(t);
    AlbumGroup *g = find_group(w, key);
    g_free(key);

    GroupEntry e = { i, t->disc, t->track, -1 };
    g_array_append_val(g->entries, e);

    if (!g->album && t->album[0]) g->album = g_strdup(t->album);
    if (!g->date && t->date[0]) g->date = g_strdup(t->date);
    /* The album artist outranks the track artist even when the latter was
     * seen first, so a group whose tracks only sometimes carry TPE2 still
     * shows the album artist rather than whichever track came first. */
    if (t->album_artist[0] && (!g->artist || !g->artist_is_album_artist)) {
      g_free(g->artist);
      g->artist = g_strdup(t->album_artist);
      g->artist_is_album_artist = TRUE;
    } else if (!g->artist && t->artist[0]) {
      g->artist = g_strdup(t->artist);
      g->artist_is_album_artist = FALSE;
    }
  }

  for (guint k = 0; k < w->groups->len; k++) {
    AlbumGroup *g = &g_array_index(w->groups, AlbumGroup, k);
    g_array_sort(g->entries, cmp_group_entry);
  }
  g_array_sort(w->groups, cmp_album_group);
}

/* "The Testtones · 2019 · 12 tracks" — whichever parts exist, joined with a
 * middot. While a filter is active the count becomes "3 of 12 tracks": the
 * album's own total, so the header still tells the whole story. */
static char *album_header_meta(const AlbumGroup *g, guint n_shown,
                               guint n_total, gboolean filtering) {
  GString *s = g_string_new(NULL);
  if (g->artist && g->artist[0])
    g_string_append(s, g->artist);
  if (g->date && g->date[0]) {
    if (s->len) g_string_append(s, " \xc2\xb7 "); /* · */
    g_string_append(s, g->date);
  }
  if (s->len) g_string_append(s, " \xc2\xb7 ");
  if (filtering)
    g_string_append_printf(s, "%u of %u track%s", n_shown, n_total,
                           n_total == 1 ? "" : "s");
  else
    g_string_append_printf(s, "%u track%s", n_total, n_total == 1 ? "" : "s");
  return g_string_free(s, FALSE);
}

/* Drag-to-reorder helpers (defined in the section after refresh_playlist_
 * marks below; make_row attaches a drag source while the view allows it). */
static gboolean reorder_draggable(AppWin *w);
static void reorder_flag_trace(AppWin *w, const char *where);
static void attach_drag_source(GtkWidget *row, AppWin *w, const char *path);

/* One playlist row: title, artist column, album column, duration — the four
 * sortable columns of the header bar. `track` is the track's index in
 * w->tracks and `group` its album group (both recorded on the row so the
 * handlers can map rows back to tracks). */
static GtkWidget *make_row(AppWin *w, const Track *t, guint track, guint group) {
  GtkWidget *row = gtk_list_box_row_new();
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_set_hexpand(box, TRUE);
  gtk_widget_set_halign(box, GTK_ALIGN_FILL); // fill the row so content is left-aligned
  gtk_widget_set_margin_top(box, 4);
  gtk_widget_set_margin_bottom(box, 4);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);

  GtkWidget *name = gtk_label_new(t->title[0] ? t->title : file_stem(t->path));
  gtk_widget_set_hexpand(name, TRUE);
  gtk_widget_set_halign(name, GTK_ALIGN_START);
  gtk_label_set_xalign(GTK_LABEL(name), 0.0); // left-align text within the expanded label
  gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_add_css_class(name, "track-name");
  if (t->artist[0])
    gtk_widget_set_tooltip_text(name, t->artist);

  /* Album column (RELEASE_GOALS §2). A fixed-width, end-ellipsized column so
   * the rows stay aligned; an untagged track shows a dash rather than a hole.
   * Hidden while the view is grouped, where the header says it once. */
  /* Artist column (RELEASE_GOALS §2 "Column headers + sortable playlist").
   * Fixed width like the album column so the rows stay aligned column-for-
   * column; the track artist falls back to the album artist, and a track
   * with neither shows a dash. Hidden while the view is grouped, where the
   * album header names the artist once. */
  const char *artist_text = track_artist_text(t);
  GtkWidget *artist = gtk_label_new(artist_text[0] ? artist_text : "\342\200\224"); /* — */
  gtk_label_set_width_chars(GTK_LABEL(artist), ARTIST_COLUMN_CHARS);
  gtk_label_set_max_width_chars(GTK_LABEL(artist), ARTIST_COLUMN_CHARS);
  gtk_label_set_ellipsize(GTK_LABEL(artist), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign(GTK_LABEL(artist), 0.0);
  gtk_widget_add_css_class(artist, "track-artist");
  if (artist_text[0])
    gtk_widget_set_tooltip_text(artist, artist_text);

  GtkWidget *album = gtk_label_new(t->album[0] ? t->album : "\342\200\224"); /* — */
  gtk_label_set_width_chars(GTK_LABEL(album), ALBUM_COLUMN_CHARS);
  gtk_label_set_max_width_chars(GTK_LABEL(album), ALBUM_COLUMN_CHARS);
  gtk_label_set_ellipsize(GTK_LABEL(album), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign(GTK_LABEL(album), 0.0);
  gtk_widget_add_css_class(album, "track-album");
  if (t->album[0])
    gtk_widget_set_tooltip_text(album, t->album);

  /* Fixed-width, right-aligned numeric column: the width keeps the album
   * column from shifting when one row's duration is longer than another's
   * (or missing entirely), and the right edge reads as a number column. */
  GtkWidget *dur = gtk_label_new("");
  gtk_widget_add_css_class(dur, "track-duration");
  gtk_label_set_width_chars(GTK_LABEL(dur), DURATION_COLUMN_CHARS);
  gtk_label_set_xalign(GTK_LABEL(dur), 1.0);
  char buf[32];
  if (t->duration > 0) {
    fmt_time(t->duration, buf, sizeof buf);
    gtk_label_set_text(GTK_LABEL(dur), buf);
  }

  gtk_box_append(GTK_BOX(box), name);
  gtk_box_append(GTK_BOX(box), artist);
  gtk_box_append(GTK_BOX(box), album);
  gtk_box_append(GTK_BOX(box), dur);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
  attach_row_ref(row, FALSE, track, group, artist, album);
  /* Draggable only while the flat, unsorted view is showing (RELEASE_GOALS
   * §3 "Move tracks"): attach_drag_source() is the whole drag side — see
   * that section for what a drop does to the canonical order. */
  if (reorder_draggable(w))
    attach_drag_source(row, w, t->path);
  reorder_flag_trace(w, "make_row");
  return row;
}

/* An album header row of the grouped view: not selectable, not activatable,
 * so it is out of the selection, the keyboard navigation and Remove. */
static GtkWidget *make_header_row(const AlbumGroup *g, guint n_shown,
                                  guint n_total, gboolean filtering,
                                  guint group) {
  GtkWidget *row = gtk_list_box_row_new();
  gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
  gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
  gtk_widget_add_css_class(row, "album-header");

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_hexpand(box, TRUE);
  gtk_widget_set_halign(box, GTK_ALIGN_FILL);
  gtk_widget_set_margin_top(box, 10);
  gtk_widget_set_margin_bottom(box, 4);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);

  GtkWidget *title =
      gtk_label_new(g->album && g->album[0] ? g->album : "(no album)");
  gtk_widget_set_hexpand(title, TRUE);
  gtk_widget_set_halign(title, GTK_ALIGN_START);
  gtk_label_set_xalign(GTK_LABEL(title), 0.0);
  gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
  gtk_widget_add_css_class(title, "album-header-title");

  char *meta = album_header_meta(g, n_shown, n_total, filtering);
  GtkWidget *meta_label = gtk_label_new(meta);
  g_free(meta);
  gtk_widget_add_css_class(meta_label, "album-header-meta");

  gtk_box_append(GTK_BOX(box), title);
  gtk_box_append(GTK_BOX(box), meta_label);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
  attach_row_ref(row, TRUE, 0, group, NULL, NULL);
  return row;
}

/* Recreate the listbox children from the current view. Called whenever the
 * playlist or the grouping changes: rebuilding the (small) row set is far
 * easier to keep correct than patching rows in place, and it is what stops
 * w->current and the highlighted row from drifting apart. */
static void rebuild_playlist_rows(AppWin *w) {
  if (w->group_by_album)
    compute_view(w);
  else
    clear_groups(w);

  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c;) {
    GtkWidget *next = gtk_widget_get_next_sibling(c);
    gtk_list_box_remove(GTK_LIST_BOX(w->playlist_box), c);
    c = next;
  }

  /* Index -> Track*, so the grouped walk below stays O(n) rather than
   * O(n^2) through g_list_nth_data(). */
  GArray *all = g_array_new(FALSE, FALSE, sizeof(Track *));
  for (GList *l = w->tracks; l; l = l->next)
    g_array_append_val(all, l->data);

  /* The active query, or NULL when the filter is off (RELEASE_GOALS §2). */
  const char *q = (w->filter && w->filter[0]) ? w->filter : NULL;

  /* Display order for the current column sort (RELEASE_GOALS §2): the
   * identity order while no column is active. `pos` maps track index ->
   * display rank so the grouped view can order each album's tracks by the
   * same column; both are freed at the end of this function. */
  GArray *order = NULL;
  guint *pos = NULL;
  build_sort_order(w, all, &order, &pos);

  if (!w->group_by_album) {
    for (guint r = 0; r < order->len; r++) {
      guint i = g_array_index(order, guint, r);
      Track *t = g_array_index(all, Track *, i);
      if (q && !track_matches_filter(t, q)) continue; /* filtered out */
      GtkWidget *row = make_row(w, t, i, 0);
      gtk_widget_set_visible(row_ref(row)->artist, TRUE);
      gtk_widget_set_visible(row_ref(row)->album, TRUE);
      gtk_list_box_append(GTK_LIST_BOX(w->playlist_box), row);
    }
  } else {
    for (guint gi = 0; gi < w->groups->len; gi++) {
      AlbumGroup *g = &g_array_index(w->groups, AlbumGroup, gi);
      /* A filter never leaves a header without tracks under it: an album
       * whose tracks are all filtered out disappears together with them. */
      guint shown = g->entries->len;
      if (q) {
        shown = 0;
        for (guint k = 0; k < g->entries->len; k++) {
          GroupEntry *e = &g_array_index(g->entries, GroupEntry, k);
          if (e->index < all->len &&
              track_matches_filter(g_array_index(all, Track *, e->index), q))
            shown++;
        }
        if (shown == 0) continue; /* no visible tracks: hide the whole album */
      }
      GtkWidget *head = make_header_row(g, shown, g->entries->len, q != NULL, gi);
      gtk_list_box_append(GTK_LIST_BOX(w->playlist_box), head);
      if (pos) {
        /* A column sort is active: order this album's tracks by the global
         * display rank instead of disc/track (the §2 interaction note). */
        for (guint k = 0; k < g->entries->len; k++) {
          GroupEntry *e = &g_array_index(g->entries, GroupEntry, k);
          e->pos = (e->index < all->len) ? (gint)pos[e->index] : -1;
        }
        g_array_sort(g->entries, cmp_group_entry_pos);
      }
      for (guint k = 0; k < g->entries->len; k++) {
        GroupEntry *e = &g_array_index(g->entries, GroupEntry, k);
        if (e->index >= all->len) continue; /* cannot happen; keeps the walk safe */
        Track *t = g_array_index(all, Track *, e->index);
        if (q && !track_matches_filter(t, q)) continue; /* filtered out */
        GtkWidget *row = make_row(w, t, e->index, gi);
        gtk_widget_set_visible(row_ref(row)->artist, FALSE);
        gtk_widget_set_visible(row_ref(row)->album, FALSE);
        gtk_list_box_append(GTK_LIST_BOX(w->playlist_box), row);
      }
    }
  }
  g_free(pos);
  g_array_free(order, TRUE);
  g_array_free(all, TRUE);

  select_current_row(w);
  update_search_count(w); /* keep the N-of-M label in step with the rows */
  update_now_playing(w); /* re-mark the current track: the rows are new widgets */
}

static void refresh_playlist_marks(AppWin *w) {
  /* Highlight the current track's name label. The rows are no longer in track
   * order and headers are interleaved, so the track comes from the row's own
   * RowRef rather than from its position. */
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c;
       c = gtk_widget_get_next_sibling(c)) {
    RowRef *r = row_ref(c);
    if (!r || r->header) continue;
    GtkWidget *box = gtk_widget_get_first_child(c);
    GtkWidget *name = box ? gtk_widget_get_first_child(box) : NULL;
    if (!name) continue;
    if (r->track == w->current && w->player.state != PL_STOPPED)
      gtk_widget_add_css_class(name, TRACK_CSS_CURRENT);
    else
      gtk_widget_remove_css_class(name, TRACK_CSS_CURRENT);
  }
}

/* ------------------------------------------------------------------ */
/* Drag-to-reorder (RELEASE_GOALS §3 "Move tracks")                    */
/* ------------------------------------------------------------------ */
/* Track rows in the flat view are draggable: dropping one onto another
 * row reorders the canonical `tracks` list — the order session persistence
 * saves and playback follows — not just the visible rows. The two
 * presentation-only views opt out: grouping and an active column sort
 * derive the visible order from `tracks` itself, so a manual move
 * underneath them would be invisible or misleading (clicking the active
 * header until the arrow clears restores manual order). An active filter
 * is compatible: the move maps to canonical positions, so the dragged row
 * lands next to its drop target among the visible rows.
 *
 * Mechanics: each draggable row carries a GtkDragSource whose payload is
 * the track's path (stable across row rebuilds) and whose drag icon is a
 * snapshot of the row; the list box carries a G_TYPE_STRING GtkDropTarget
 * — a different content type from the window's file-drop target, so file
 * drags and track drags never meet on one drop. While the drag moves over
 * rows, the drop target's motion signal draws the insertion point as a 2px
 * accent line on the target row's top or bottom edge (.drop-before /
 * .drop-after in ui.css); the drop applies the move to `tracks`, remaps
 * `current`, invalidates the shuffle queue, rebuilds the rows and saves
 * the session. */

static void invalidate_queue(AppWin *w); /* defined with the shuffle queue */
static void mpris_sync(AppWin *w); /* defined with the MPRIS glue near on_activate */

/* Opt-in drag-to-reorder tracing, same spirit as CASCARA_GAP_DEBUG:
 * CASCARA_REORDER_DEBUG=1 prints what the drag sources and the drop target
 * actually see — useful when driving the app with synthetic input. */
static int reorder_debug_on = -1;

static gboolean reorder_debug(void) {
  if (reorder_debug_on < 0)
    reorder_debug_on = (g_getenv("CASCARA_REORDER_DEBUG") &&
                        g_strcmp0(g_getenv("CASCARA_REORDER_DEBUG"), "0") != 0) ? 1 : 0;
  return reorder_debug_on;
}

/* Dragging edits the canonical order, so it applies only to the flat,
 * unsorted view — see the section comment. */
static gboolean reorder_draggable(AppWin *w) {
  return !w->group_by_album && w->sort_col == SORT_NONE;
}

/* Trace every write to the two flags reorder_draggable() reads, so a debug
 * log can show exactly when (and from where) the view stopped being
 * draggable. CASCARA_REORDER_DEBUG=1 only. */
static void reorder_flag_trace(AppWin *w, const char *where) {
  if (reorder_debug())
    g_printerr("[reorder] flags @ %s: w=%p group=%d sort=%d\n", where, (void *)w,
               w->group_by_album, (int)w->sort_col);
}

static void clear_reorder_line(AppWin *w) {
  if (w->reorder_line_row) {
    gtk_widget_remove_css_class(w->reorder_line_row, "drop-before");
    gtk_widget_remove_css_class(w->reorder_line_row, "drop-after");
    w->reorder_line_row = NULL;
  }
  w->reorder_line_after = FALSE;
}

static void set_reorder_line(AppWin *w, GtkWidget *row, gboolean after) {
  if (w->reorder_line_row == row && w->reorder_line_after == after)
    return;
  clear_reorder_line(w);
  w->reorder_line_row = row;
  w->reorder_line_after = after;
  gtk_widget_add_css_class(row, after ? "drop-after" : "drop-before");
}

/* The track row a pointer at widget-y `y` would drop onto, or NULL.
 * `*after` reports which half of the row the pointer is in: the dragged
 * track lands below the row when TRUE, above when FALSE. Past the last
 * row the last row is returned with *after = TRUE — dropping below
 * everything appends. Album headers are never anchors (the grouped view
 * opts out of dragging anyway; this keeps a stray header inert). */
static GtkListBoxRow *reorder_target_row(AppWin *w, double y, gboolean *after) {
  GtkListBox *box = GTK_LIST_BOX(w->playlist_box);
  GtkListBoxRow *row = gtk_list_box_get_row_at_y(box, (int)llround(y));
  if (row) {
    RowRef *r = row_ref(GTK_WIDGET(row));
    if (!r || r->header)
      return NULL;
    graphene_rect_t rect;
    if (!gtk_widget_compute_bounds(GTK_WIDGET(row), GTK_WIDGET(box), &rect))
      return NULL; /* not mapped: no reliable geometry */
    *after = (y - rect.origin.y) > rect.size.height / 2.0;
    return row;
  }
  GtkWidget *last = NULL;
  for (GtkWidget *c = gtk_widget_get_first_child(GTK_WIDGET(box)); c;
       c = gtk_widget_get_next_sibling(c))
    last = c;
  if (!last)
    return NULL;
  graphene_rect_t rect;
  if (!gtk_widget_compute_bounds(last, GTK_WIDGET(box), &rect))
    return NULL;
  if (y >= rect.origin.y + rect.size.height) {
    *after = TRUE;
    return GTK_LIST_BOX_ROW(last);
  }
  return NULL; /* above the first row: nowhere to drop */
}

/* Row drag sources (attached in make_row while the view allows dragging).
 * The signals carry the AppWin, which outlives every row. */

static void on_row_drag_begin(GtkDragSource *source, GdkDrag *drag, gpointer u) {
  (void)drag; (void)u;
  /* The drag icon is a snapshot of the row itself, so it is always obvious
   * what is moving. */
  GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
  if (reorder_debug())
    g_printerr("[reorder] drag-begin on row %p\n", (void *)row);
  GdkPaintable *paintable = gtk_widget_paintable_new(row);
  gtk_drag_source_set_icon(source, paintable, 0, 0);
  g_object_unref(paintable);
}

static void on_row_drag_end(GtkDragSource *source, GdkDrag *drag,
                            gboolean delete_data, gpointer u) {
  (void)source; (void)drag; (void)delete_data;
  clear_reorder_line((AppWin *)u); /* no-op after a drop; removes a line
                                    * left behind by an unobserved end */
}

static gboolean on_row_drag_cancel(GtkDragSource *source, GdkDrag *drag,
                                   GdkDragCancelReason reason, gpointer u) {
  (void)source; (void)drag; (void)reason;
  clear_reorder_line((AppWin *)u);
  return FALSE; /* let GTK play its usual drag-cancelled animation */
}

static void attach_drag_source(GtkWidget *row, AppWin *w, const char *path) {
  GtkDragSource *ds = gtk_drag_source_new();
  /* The payload is the track's path: stable across row rebuilds, and the
   * drop side maps it back to the canonical index. (A duplicate path maps
   * to the first copy — the move result is the same either way.) */
  GdkContentProvider *cp = gdk_content_provider_new_typed(G_TYPE_STRING, path);
  gtk_drag_source_set_content(ds, cp); /* g_set_object() refs; drop our ref */
  g_object_unref(cp);
  gtk_drag_source_set_actions(ds, GDK_ACTION_MOVE);
  g_signal_connect(ds, "drag-begin", G_CALLBACK(on_row_drag_begin), NULL);
  g_signal_connect_data(ds, "drag-end", G_CALLBACK(on_row_drag_end), w, NULL, 0);
  g_signal_connect_data(ds, "drag-cancel", G_CALLBACK(on_row_drag_cancel), w, NULL, 0);
  gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(ds));
}

/* The list box's string drop target (installed in build_window).
 *
 * Signal shape (GTK 4.20+, confirmed by probing GtkDropTarget's class on
 * 4.25): "enter" and "motion" both carry just (drop_target, x, y) and
 * return the accepted GdkDragAction — no GdkDrag/suggested_action
 * parameters. An earlier revision of this handler declared a
 * GdkDragAction parameter after the target; every argument then landed
 * one slot off, user_data held register garbage instead of the AppWin and
 * the reorder was silently rejected on every motion. */
static GdkDragAction on_reorder_motion(GtkDropTarget *target,
                                       double x, double y, gpointer user_data) {
  (void)target; (void)x;
  AppWin *w = user_data;
  if (!reorder_draggable(w)) {
    if (reorder_debug())
      g_printerr("[reorder] motion: view not draggable (w=%p group=%d sort=%d y=%.0f)\n",
                 (void *)w, w->group_by_album, (int)w->sort_col, y);
    return GDK_ACTION_NONE; /* not our view: no line, no drop */
  }
  gboolean after = FALSE;
  GtkListBoxRow *row = reorder_target_row(w, y, &after);
  if (row)
    set_reorder_line(w, GTK_WIDGET(row), after);
  else
    clear_reorder_line(w);
  if (reorder_debug())
    g_printerr("[reorder] motion y=%.0f -> row %p after=%d\n", y,
               row ? (void *)row : NULL, after);
  return GDK_ACTION_MOVE;
}

static void on_reorder_leave(GtkDropTarget *target, gpointer user_data) {
  (void)target;
  clear_reorder_line((AppWin *)user_data);
}

static gboolean on_reorder_drop(GtkDropTarget *target, GValue *value,
                                double x, double y, gpointer user_data) {
  (void)target; (void)x;
  AppWin *w = user_data;
  clear_reorder_line(w);
  if (reorder_debug())
    g_printerr("[reorder] drop y=%.0f value=%s holds_string=%d\n", y,
               G_VALUE_HOLDS(value, G_TYPE_STRING)
                 ? g_value_get_string(value) : "(none)",
               G_VALUE_HOLDS(value, G_TYPE_STRING));
  if (!reorder_draggable(w) || !G_VALUE_HOLDS(value, G_TYPE_STRING))
    return FALSE;
  const char *path = g_value_get_string(value);

  /* The dragged track's canonical index, by path. */
  guint from = G_MAXUINT, i = 0;
  for (GList *l = w->tracks; l; l = l->next, i++)
    if (g_strcmp0(((Track *)l->data)->path, path) == 0) { from = i; break; }
  if (from == G_MAXUINT)
    return FALSE; /* a foreign string drag: not one of our tracks */

  gboolean after = FALSE;
  GtkListBoxRow *row = reorder_target_row(w, y, &after);
  RowRef *r = row ? row_ref(GTK_WIDGET(row)) : NULL;
  guint n = g_list_length(w->tracks);

  /* Final index of the dragged track once the move is applied. Without a
   * target row the drop is below everything: append. Otherwise the target
   * row's canonical index t decides, shifted by one when the dragged track
   * sat before the target (its removal closes the gap). */
  guint p;
  if (!row) {
    p = n - 1;
  } else {
    guint t = r->track;
    p = after ? ((from < t) ? t : t + 1)
              : ((from < t) ? t - 1 : t);
  }
  if (p >= n || p == from)
    return TRUE; /* dropped where it already is: nothing to do */

  /* Apply the move to the canonical list. */
  GList *link = g_list_nth(w->tracks, from);
  Track *tr = link->data;
  w->tracks = g_list_delete_link(w->tracks, link);
  if (p == n - 1)
    w->tracks = g_list_append(w->tracks, tr);
  else if (after)
    /* insert-after does not exist in this GLib: inserting before the node
     * after the anchor is the same move (a NULL sibling appends). */
    w->tracks = g_list_insert_before(w->tracks,
                                     g_list_next(g_list_nth(w->tracks, p - 1)),
                                     tr);
  else
    w->tracks = g_list_insert_before(w->tracks,
                                     g_list_nth(w->tracks, p), tr);

  /* Remap the current-track index across the move: the dragged track keeps
   * its identity at p; everyone else shifts by one when the gap it left
   * closes and again when the insertion pushes past them. */
  if (w->current == from)
    w->current = p;
  else if (w->current != G_MAXUINT) {
    guint c = w->current;
    guint cp = (from < c) ? c - 1 : c; /* index after the removal */
    w->current = cp + (p <= cp ? 1 : 0);
  }

  if (reorder_debug())
    g_printerr("[reorder] move: %s from=%u to=%u (n=%u, current=%u)\n",
               path, from, p, n, w->current);
  invalidate_queue(w);      /* the shuffle queue is index-based */
  rebuild_playlist_rows(w); /* new rows; the selection lands on the moved track */
  save_session(w);          /* the new order persists (RELEASE_GOALS §3) */
  return TRUE;
}

/* Keyboard half of "Move tracks": Ctrl+Shift+Up/Down swaps the selected
 * track (or the loaded one when nothing is selected) with the neighbouring
 * *visible* track — the two canonical positions exchange contents, so an
 * active filter still moves a row next to its visible neighbour and every
 * other track keeps its index. Selection follows the moved track (the
 * rebuild re-selects `current`), the shuffle queue is invalidated and the
 * new order is saved, exactly like a drop. Same view gate as dragging:
 * the flat, unsorted view only. Plain Up/Down stays with the list box's
 * own row navigation. */
static void move_selected_track(AppWin *w, gboolean down) {
  if (!reorder_draggable(w))
    return;

  /* The track to move: the selected row, else whatever is loaded. */
  guint from = G_MAXUINT;
  GtkListBoxRow *sel = gtk_list_box_get_selected_row(GTK_LIST_BOX(w->playlist_box));
  if (sel) {
    RowRef *r = row_ref(GTK_WIDGET(sel));
    if (r && !r->header)
      from = r->track;
  }
  if (from == G_MAXUINT)
    from = w->current;
  if (from == G_MAXUINT)
    return;

  /* Visible canonical indices in display order (flat view = canonical
   * order, narrowed by the active query). */
  const char *q = (w->filter && w->filter[0]) ? w->filter : NULL;
  GArray *vis = g_array_new(FALSE, FALSE, sizeof(guint));
  guint i = 0;
  for (GList *l = w->tracks; l; l = l->next, i++)
    if (!q || track_matches_filter((Track *)l->data, q))
      g_array_append_val(vis, i);

  guint vpos = G_MAXUINT;
  for (guint k = 0; k < vis->len; k++)
    if (g_array_index(vis, guint, k) == from) { vpos = k; break; }
  gint vtarget = (vpos == G_MAXUINT) ? G_MAXINT
                                     : (gint)vpos + (down ? 1 : -1);
  if (vpos == G_MAXUINT || vtarget < 0 || vtarget >= (gint)vis->len) {
    g_array_free(vis, TRUE);
    return; /* already at the top/bottom of the visible list */
  }
  guint to = g_array_index(vis, guint, (guint)vtarget);
  g_array_free(vis, TRUE);

  /* Swap the two canonical slots. */
  GList *la = g_list_nth(w->tracks, from);
  GList *lb = g_list_nth(w->tracks, to);
  Track *ta = la->data, *tb = lb->data;
  la->data = tb;
  lb->data = ta;

  /* A swap preserves every other index; only the two exchanged ones move. */
  if (w->current == from)
    w->current = to;
  else if (w->current == to)
    w->current = from;

  if (reorder_debug())
    g_printerr("[reorder] key move: %u <-> %u (current=%u)\n", from, to, w->current);
  invalidate_queue(w);
  rebuild_playlist_rows(w);
  save_session(w);
}

/* ------------------------------------------------------------------ */
/* Cover art (RELEASE_GOALS §2)                                        */
/* ------------------------------------------------------------------ */
/* Embedded artwork (ID3v2 APIC / Vorbis METADATA_BLOCK_PICTURE / FLAC
 * PICTURE, decoded in metadata.cpp) is drawn on a GtkDrawingArea beside the
 * now-playing labels. Tracks without artwork — or with an image gdk-pixbuf
 * cannot load — fall back to a generated initial-letter tile whose colour is
 * hashed from the track path, so each track keeps a stable, distinct tile. */

#define COVER_SIZE 96 /* tile edge in px */

/* Rounded-rectangle path used for both the clip and the tile border. */
static void cover_rounded_path(cairo_t *cr, int w, int h) {
  const double r = 10;
  cairo_new_sub_path(cr);
  cairo_arc(cr, w - r, r, r, -G_PI_2, 0);
  cairo_arc(cr, w - r, h - r, r, 0, G_PI_2);
  cairo_arc(cr, r, h - r, r, G_PI_2, G_PI);
  cairo_arc(cr, r, r, r, G_PI, 3 * G_PI_2);
  cairo_close_path(cr);
}

/* FNV-1a: stable per-track colour for the fallback tile. */
static guint32 cover_hash(const char *s) {
  guint32 h = 2166136261u;
  for (; *s; ++s) { h ^= (guchar)*s; h *= 16777619u; }
  return h;
}

static void on_cover_draw(GtkDrawingArea *area, cairo_t *cr, int width,
                          int height, gpointer user_data) {
  AppWin *w = user_data;
  (void)area;

  cairo_save(cr);
  cover_rounded_path(cr, width, height);
  cairo_clip(cr);

  if (w->cover_pixbuf) {
    /* object-fit: cover — scale the pixbuf through the cairo matrix so it
     * fills the tile at the widget's actual size and scale factor (the old
     * load-time 2x assumption cropped a hole out of the middle on 1x
     * displays); the rounded clip crops the overflow. */
    double pw = gdk_pixbuf_get_width(w->cover_pixbuf);
    double ph = gdk_pixbuf_get_height(w->cover_pixbuf);
    double sc = fmax(width / pw, height / ph);
    cairo_save(cr);
    cairo_translate(cr, (width - pw * sc) / 2.0, (height - ph * sc) / 2.0);
    cairo_scale(cr, sc, sc);
    /* Deprecated in GDK 4.20 as part of the GdkPixbuf phase-out; the
     * snapshot/texture replacements are not reachable from the cairo-based
     * GtkDrawingArea draw callback, and this app draws its own rounded tile. */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gdk_cairo_set_source_pixbuf(cr, w->cover_pixbuf, 0, 0);
    G_GNUC_END_IGNORE_DEPRECATIONS
    cairo_paint(cr);
    cairo_restore(cr);
  } else {
    /* Initial-letter tile: muted hue from the track hash, dark enough for
     * the dark theme, white letter on top. */
    double hue = (cover_hash(w->cover_for_path ? w->cover_for_path : "?") % 360) / 360.0;
    double s = 0.45, l = 0.38;
    double c = (1 - fabs(2 * l - 1)) * s;
    double hp = hue * 6;
    double x = c * (1 - fabs(fmod(hp, 2) - 1));
    double r = 0, g = 0, b = 0;
    if (hp < 1)      { r = c; g = x; }
    else if (hp < 2) { r = x; g = c; }
    else if (hp < 3) { g = c; b = x; }
    else if (hp < 4) { g = x; b = c; }
    else if (hp < 5) { r = x; b = c; }
    else             { r = c; b = x; }
    double m = l - c / 2;
    cairo_set_source_rgb(cr, r + m, g + m, b + m);
    cairo_paint(cr);

    char letter[8] = "?";
    if (w->cover_letter)
      g_unichar_to_utf8(w->cover_letter, letter);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, height * 0.45); /* device px: HiDPI-safe */
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_text_extents_t ext;
    cairo_text_extents(cr, letter, &ext);
    cairo_move_to(cr, (width - ext.width) / 2 - ext.x_bearing,
                  (height - ext.height) / 2 - ext.y_bearing);
    cairo_show_text(cr, letter);
  }
  cairo_restore(cr);

  /* Hairline border, matching the button styling in ui.css. */
  cover_rounded_path(cr, width, height);
  cairo_set_source_rgba(cr, 1, 1, 1, 0.15);
  cairo_set_line_width(cr, 1);
  cairo_stroke(cr);
}

/* Load (or clear) the cover shown for the current track. `cover_for_path`
 * caches what is on screen so the many update_now_playing() callers —
 * including per-row-selection refreshes — do not re-read the file; the real
 * IO happens only when the current track actually changes. */
static void update_cover(AppWin *w) {
  const char *path = NULL;
  const char *label = NULL; /* display text for the fallback tile's letter */
  if (w->current != G_MAXUINT && w->current < g_list_length(w->tracks)) {
    Track *t = g_list_nth_data(w->tracks, w->current);
    path = t->path;
    label = t->title[0] ? t->title : NULL;
  }
  if (g_strcmp0(path, w->cover_for_path) == 0) return; /* already showing */
  g_free(w->cover_for_path);
  w->cover_for_path = g_strdup(path); /* NULL when nothing is loaded */
  g_clear_object(&w->cover_pixbuf);
  w->cover_letter = 0;

  if (path) {
    char *mime = NULL, *b64 = NULL;
    meta_read_cover(path, &mime, &b64);
    if (b64) {
      gsize n = 0;
      guchar *raw = g_base64_decode(b64, &n);
      if (raw && n > 0) {
        /* Decode through a pixbuf loader: format-agnostic (the loader set
         * installed on the system decides what is supported — JPEG/PNG on
         * typical desktops) and reports failures via GError instead of
         * guessing. Unsupported formats simply fall through to the tile. */
        GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
        if (loader) {
          gdk_pixbuf_loader_write(loader, raw, n, NULL);
          gdk_pixbuf_loader_close(loader, NULL);
          GdkPixbuf *pb = gdk_pixbuf_loader_get_pixbuf(loader);
          if (pb) g_object_ref(pb); /* loader owns its pixbuf */
          w->cover_pixbuf = pb;
          g_object_unref(loader);
        }
        g_free(raw);
        if (w->cover_pixbuf) {
          /* Memory cap only: downscale huge scans (a 4000x4000 pixbuf is
           * 64 MB) so they do not stay resident. The draw callback does the
           * object-fit: cover scaling to the tile's real size, so nothing
           * here may assume a display scale factor. */
          int pw = gdk_pixbuf_get_width(w->cover_pixbuf);
          int ph = gdk_pixbuf_get_height(w->cover_pixbuf);
          const int cap = 512;
          if (pw > cap || ph > cap) {
            double s = fmin((double)cap / pw, (double)cap / ph);
            int tw = (int)(pw * s), th = (int)(ph * s);
            if (tw < 1) tw = 1;
            if (th < 1) th = 1;
            GdkPixbuf *scaled = gdk_pixbuf_scale_simple(
                w->cover_pixbuf, tw, th, GDK_INTERP_BILINEAR);
            g_object_unref(w->cover_pixbuf);
            w->cover_pixbuf = scaled;
          }
        }
      }
    }
    g_free(mime);
    g_free(b64);

    if (!w->cover_pixbuf) {
      /* Fallback tile: first character of the now-playing label (title, or
       * the file stem when the track is untagged). */
      if (!label) {
        char *stem = file_stem(path);
        w->cover_letter = g_utf8_get_char_validated(stem, -1);
        g_free(stem);
      } else {
        w->cover_letter = g_utf8_get_char_validated(label, -1);
      }
      if (w->cover_letter == (gunichar)-1 || w->cover_letter == (gunichar)-2)
        w->cover_letter = '?';
      else
        w->cover_letter = g_unichar_tolower(w->cover_letter);
    }
  }
  gtk_widget_queue_draw(w->cover_area);
}

static void update_now_playing(AppWin *w) {
  if (w->current != G_MAXUINT && w->current < g_list_length(w->tracks)) {
    Track *t = g_list_nth_data(w->tracks, w->current);
    gtk_label_set_text(GTK_LABEL(w->title_label),
                       t->title[0] ? t->title : file_stem(t->path));
    gtk_label_set_text(GTK_LABEL(w->artist_label), t->artist);
  } else {
    gtk_label_set_text(GTK_LABEL(w->title_label), "No track loaded");
    gtk_label_set_text(GTK_LABEL(w->artist_label), "");
  }
  update_cover(w); /* no-op unless the current track changed */
  mpris_sync(w); /* status/metadata push to MPRIS clients (RELEASE_GOALS §4) */
  /* play/pause icon */
  if (w->player.state == PL_PLAYING)
    gtk_image_set_from_icon_name(GTK_IMAGE(w->play_icon), "media-playback-pause-symbolic");
  else
    gtk_image_set_from_icon_name(GTK_IMAGE(w->play_icon), "media-playback-start-symbolic");
  refresh_playlist_marks(w);
}

static void invalidate_queue(AppWin *w); /* defined with the repeat/shuffle code below */
static int pick_next(AppWin *w);

/* Duplicate handling (RELEASE_GOALS §3): the same file reached under two
 * spellings (relative path, symlink, a `..` hop) is still one track, so
 * every comparison goes through realpath() and falls back to the raw string
 * when the file is gone or unresolvable. Rows store the canonical key, which
 * also makes saved sessions and named playlists cwd-independent. */
static char *path_key(const char *p) {
  char *r = realpath(p, NULL);
  return r ? r : g_strdup(p);
}

static void add_tracks(AppWin *w, GList *paths /* list of char*, stolen */,
                       gboolean play_first,
                       gboolean announce_dupes /* silent while restoring */
                       ) {
  /* Paths already in the playlist; rows hold canonical keys, so a plain
   * string set is enough for the lookup side. */
  GHashTable *have = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  for (GList *l = w->tracks; l; l = l->next)
    g_hash_table_add(have, g_strdup(((Track *)l->data)->path));

  guint first_new = g_list_length(w->tracks);
  guint total = 0, dupes = 0;
  GList *fresh = NULL; /* canonical char* in incoming order */
  for (GList *l = paths; l; l = l->next) {
    char *raw = l->data;
    char *key = path_key(raw);
    g_free(raw);
    total++;
    if (g_hash_table_contains(have, key)) {
      dupes++; /* already in the playlist, or twice in this very batch */
      g_free(key);
      continue;
    }
    g_hash_table_add(have, key);
    fresh = g_list_append(fresh, key);
  }
  g_list_free(paths);
  guint added = g_list_length(fresh);

  if (announce_dupes && dupes)
    show_alert(w,
               added == 0 ? "Already in the playlist"
                          : "Duplicate tracks skipped",
               added == 0
                   ? g_strdup_printf("All %u track%s you added %s already "
                                     "in the playlist, so nothing was added.",
                                     dupes, dupes == 1 ? "" : "s",
                                     dupes == 1 ? "is" : "are")
                   : g_strdup_printf("Added %u track%s; skipped %u %s "
                                     "already in the playlist.",
                                     added, added == 1 ? "" : "s",
                                     dupes, dupes == 1 ? "track" : "tracks"));
  if (gap_debug() && dupes)
    g_printerr("[add] kept=%u dupes=%u (offered=%u)\n", added, dupes, total);

  for (GList *l = fresh; l; l = l->next) {
    const char *p = l->data;
    Track *t = g_new0(Track, 1);
    t->path = g_strdup(p);
    /* Any field may come back NULL: the tag is simply not in the file. */
    MetaTags tags;
    meta_read_tags(p, &tags);
    t->title = g_strdup(tags.title ? tags.title : "");
    t->artist = g_strdup(tags.artist ? tags.artist : "");
    t->album = g_strdup(tags.album ? tags.album : "");
    t->album_artist = g_strdup(tags.album_artist ? tags.album_artist : "");
    t->date = g_strdup(tags.date ? tags.date : "");
    t->track = tags.track;
    t->disc = tags.disc;
    meta_tags_free(&tags);
    t->duration = meta_duration_seconds(p);
    w->tracks = g_list_append(w->tracks, t);
  }
  g_list_free(fresh);
  g_hash_table_destroy(have);
  /* The rows are rebuilt as a whole (album groups may have moved) rather than
   * appended one by one, so a new track lands in the right album. */
  rebuild_playlist_rows(w);
  if (play_first && first_new < g_list_length(w->tracks)) {
    w->current = first_new;
    Track *t = g_list_nth_data(w->tracks, w->current);
    player_load(w, t->path);
    player_play(w);
    update_now_playing(w);
  }
  invalidate_queue(w); /* the permutation no longer matches the list */
  /* The playlist changed: persist it (RELEASE_GOALS §3). During a session
   * restore this write is suppressed — the restored state must not reach
   * the file until something actually changes (see session_saving_paused). */
  save_session(w);
}

/* A prewarmed pipeline for `index` exists. */
static gboolean gap_prewarm_ready(AppWin *w);

/* Drop any in-flight/ready prewarm work (playback was interrupted: manual
 * next/prev, row activation, pause-state changes, remove/clear...). The next
 * tick re-requests whatever the new track needs. */
static void gap_cancel(AppWin *w) {
  atomic_fetch_add(&w->player.prewarm_gen, 1);
  GstElement *stale = atomic_exchange(&w->player.prewarm_pipe, NULL);
  if (stale) {
    gst_element_set_state(stale, GST_STATE_NULL);
    g_object_unref(stale);
  }
}

static void select_and_play(AppWin *w, guint index) {
  if (index >= g_list_length(w->tracks)) return;
  seek_cancel(w); /* the new track invalidates any in-flight user seek */

  /* Gapless fast path: if this track's pipeline was pre-rolled to PAUSED in
   * the worker thread, claim it and flip it to PLAYING — no teardown, no
   * probe, no cold decoder init, no new audio-server stream (RELEASE_GOALS §1).
   * Claim BEFORE cancelling anything else; a prewarm for a DIFFERENT track is
   * stale and gets dropped inside gap_claim_prewarm / gap_cancel below. */
  GstElement *warm = gap_claim_prewarm(w, index);
  if (!warm)
    gap_cancel(w); /* anything pre-rolled for the old plan is stale now */
  if (warm) {
    w->current = index;
    /* keep the UI selection in sync (by track, not by row position: the view
     * may be grouped, where rows and tracks do not line up) */
    GtkWidget *row = row_for_track(w->playlist_box, index);
    if (row)
      gtk_list_box_select_row(GTK_LIST_BOX(w->playlist_box), GTK_LIST_BOX_ROW(row));
    /* Tear the old pipeline down first (it is no longer wanted; the claim
     * already took our warm pipeline out of the slot, and player_destroy
     * bumps the generation, which only cancels OTHER stale work). */
    player_destroy(&w->player);
    trace_reset(&trace_cur);
    player_attach(w, warm, &trace_cur);
    /* PAUSED -> PLAYING: the preroll finished, audio starts immediately */
    gst_element_set_state(w->player.pipeline, GST_STATE_PLAYING);
    w->player.state = PL_PLAYING;
    silent_reflip_schedule(w); /* silent-start resume quirk, see auto_advance */
    update_now_playing(w);
    save_session(w); /* track changed: keep the session's current fresh */
    return;
  }

  w->current = index;
  /* move the listbox selection */
  GtkWidget *row = row_for_track(w->playlist_box, index);
  if (row)
    gtk_list_box_select_row(GTK_LIST_BOX(w->playlist_box), GTK_LIST_BOX_ROW(row));

  Track *t = g_list_nth_data(w->tracks, index);
  player_load(w, t->path);
  player_play(w);
  update_now_playing(w);
  save_session(w); /* track changed: keep the session's current fresh */
}

static void advance(AppWin *w, int delta) {
  guint n = g_list_length(w->tracks);
  if (n == 0) return;
  if (delta > 0) {
    /* Forward: the same rules as auto-advance, so manual Next and
     * end-of-stream always agree (shuffle queue, repeat modes). */
    int next = pick_next(w);
    if (next >= 0)
      select_and_play(w, (guint)next);
    else if (next == -2) /* repeat-one: re-play the current track */
      select_and_play(w, w->current);
    /* -1: end of list, repeat off — stay put */
  } else {
    /* Backward stays linear; shuffle queues are forward-only. */
    if (w->current == G_MAXUINT) w->current = n - 1;
    w->current = (w->current + (guint)(delta < 0 ? n - (-delta) : delta)) % n;
    invalidate_queue(w);
    select_and_play(w, w->current);
  }
}

/* Deferred repeat-one replay: seek the EOS'd pipeline back to 0 and resume.
 * Runs on the next main-loop iteration (see auto_advance for why the seek
 * cannot happen synchronously inside the EOS bus callback). */
static gboolean replay_current_cb(gpointer user_data) {
  AppWin *w = user_data;
  Player *p = &w->player;
  if (!p->pipeline || p->state == PL_STOPPED)
    return G_SOURCE_REMOVE; /* player went away meanwhile */
  if (gap_debug()) g_printerr("[gap] repeat-one: replaying current track from 0\n");
  player_detach_bus(p);
  gst_element_seek_simple(p->pipeline, GST_FORMAT_TIME,
                          GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE, 0);
  gst_element_set_state(p->pipeline, GST_STATE_PLAYING);
  p->state = PL_PLAYING;
  trace_reset(&trace_cur);
  player_watch_bus(w, p);
  return G_SOURCE_REMOVE;
}

/* End-of-track advance, called from the EOS bus message while the player is
 * PLAYING (so no tick wait). Uses the same rules as manual Next via
 * pick_next(), so shuffle/repeat behaviour stays identical. Repeat-one
 * re-plays the SAME live pipeline by seeking to 0 — no teardown, and the
 * decoder stays warm. */

/* A pipeline that starts in total silence (mute on, or volume 0) and is
 * resumed PAUSED->PLAYING from a pre-rolled state can stay stuck on this
 * system's audio stack (pipewire-pulse over a virtualized PCI device):
 * measured, its sink stream stays corked and the sink suspended, and the
 * position never advances past 0 — while an audible start, a cold start at
 * volume 0 and a mute toggle mid-play all work. A second PAUSED->PLAYING
 * flip a beat after the switch recovers it (measured). The re-flip is only
 * scheduled for silent starts, where a hiccup is inaudible; audible starts
 * are never touched. */
static gboolean silent_reflip_cb(gpointer u) {
  AppWin *w = u;
  if (w->player.state == PL_PLAYING && w->player.pipeline) {
    gst_element_set_state(w->player.pipeline, GST_STATE_PAUSED);
    gst_element_set_state(w->player.pipeline, GST_STATE_PLAYING);
  }
  return G_SOURCE_REMOVE;
}

static void silent_reflip_schedule(AppWin *w) {
  double v = w->volume_scale
             ? gtk_range_get_value(GTK_RANGE(w->volume_scale)) : 1.0;
  if (!w->muted && v > 0.0) return; /* audible start: leave it alone */
  g_timeout_add(150, silent_reflip_cb, w);
}

static void auto_advance(AppWin *w) {
  Player *p = &w->player;
  seek_cancel(w); /* EOS/advance replaces the pipeline: drop any user seek */

  gint64 eos_wall_us = 0, prev_last_end_us = 0;
  if (gap_debug()) {
    eos_wall_us = g_get_monotonic_time();
    prev_last_end_us = atomic_load(&trace_cur.last_end_us); /* trace is reset on attach */
    g_printerr("[gap] EOS handled %ld us after the last buffer was pushed "
               "(includes sink buffering); prewarm: %s\n",
               prev_last_end_us > 0 ? (long)(eos_wall_us - prev_last_end_us) : -1L,
               atomic_load(&p->prewarm_pipe) ? "ready" : "none");
  }

  /* The old pipeline is done: detach it. player_destroy() below also bumps
   * the prewarm generation, so claim the warm pipeline BEFORE destroying. */
  GstElement *warm = NULL;
  int next = pick_next(w);
  if (next == -2) {
    /* repeat-one: replay the current track in place. The seek must be
     * deferred to the next main-loop iteration: doing it synchronously
     * inside the EOS bus callback swallows the pipeline's EOS reset and the
     * track never plays a second time (verified against GStreamer 1.28:
     * sync seek -> no second EOS; g_idle_add -> replays indefinitely). */
    g_idle_add(replay_current_cb, w);
  } else if (next >= 0) {
    warm = gap_claim_prewarm(w, (guint)next); /* must claim before destroy cancels it */
    p->state = PL_STOPPED;
    player_destroy(p); /* bumps generation, cancels nothing we just claimed */
    w->current = (guint)next;
    if (warm) {
      /* swap in the pre-rolled pipeline: state flip, not a cold start */
      trace_reset(&trace_cur); /* first_us now tracks the NEW track */
      player_attach(w, warm, &trace_cur);
      gst_element_set_state(p->pipeline, GST_STATE_PLAYING);
      p->state = PL_PLAYING;
      silent_reflip_schedule(w); /* silent-start resume quirk, see above */
    } else {
      Track *t = g_list_nth_data(w->tracks, (guint)next);
      player_load(w, t ? t->path : NULL);
      player_play(w);
    }
    /* UI selection + labels follow the new track */
    GtkWidget *row = row_for_track(w->playlist_box, w->current);
    if (row)
      gtk_list_box_select_row(GTK_LIST_BOX(w->playlist_box), GTK_LIST_BOX_ROW(row));
  } else {
    /* end of list, repeat off: stop, stay put */
    p->state = PL_STOPPED;
    player_destroy(p);
    gtk_adjustment_set_value(w->pos_adj, 0);
  }
  if (gap_debug() && warm) {
    /* The inter-track gap: from the last buffer of the old track (still held
     * by the audio server's buffer) to the first buffer pushed through the
     * new track's volume element. Both timestamps are wall-clock, so this is
     * the honest user-perceived number. */
    for (int i = 0; i < 500 && atomic_load(&trace_cur.first_us) < 0; i++)
      g_usleep(1000);
    gint64 fb = atomic_load(&trace_cur.first_us);
    if (fb > 0)
      g_printerr("[gap] prewarmed switch: first buffer of the new track %.1f ms "
                 "after EOS handling\n", (double)(fb - eos_wall_us) / 1000.0);
  }
  update_now_playing(w);
  /* Track changed (or the list ended and playback stopped): persist the new
   * session state (RELEASE_GOALS §3). A position at/after the track end is
   * dropped by save_session, so an EOS moment can never be restored as an
   * immediate re-EOS. */
  save_session(w);
}

static void toggle_play_pause(AppWin *w) {
  if (w->player.state == PL_PLAYING)
    player_pause(w);
  else if (w->player.state == PL_PAUSED)
    player_play(w);
  else if (g_list_length(w->tracks) > 0)
    select_and_play(w, w->current == G_MAXUINT ? 0 : w->current);
  update_now_playing(w);
  /* Pausing freezes the position a crash would otherwise lose: checkpoint
   * it here (the play-from-stopped branch already saved via select_and_play;
   * the second write is cheap and keeps this handler unconditional). */
  save_session(w);
}

/* ------------------------------------------------------------------ */
/* Repeat / shuffle modes                                              */
/* ------------------------------------------------------------------ */

/* Settings live in a plain GKeyFile at $XDG_CONFIG_HOME/cascara/settings.ini.
 * Not GSettings: that needs a compiled schema install, and a plain file stays
 * human-editable. The path is independent of the GApplication ID (now the
 * real org.cascara.Player, RELEASE_GOALS §4), so replacing the placeholder
 * ID never required a settings migration. */
static char *settings_path(void) {
  const char *xdg = g_getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "settings.ini", NULL);
  return g_build_filename(g_get_user_config_dir(), "cascara", "settings.ini", NULL);
}

/* ------------------------------------------------------------------ */
/* Window geometry (RELEASE_GOALS §2 "Window remembers size/position")  */
/* ------------------------------------------------------------------ */
/* Size survives as a plain widget allocation; position needs X11 directly,
 * because GTK4 removed gtk_window_move() and Wayland compositors refuse
 * client-set positions altogether. On a Wayland session the position keys
 * are simply never written and nothing moves on restore. */
#if defined(GDK_WINDOWING_X11)
static gboolean x11_available(void) {
  const char *name = gdk_display_get_name(gdk_display_get_default());
  return name != NULL && name[0] == ':';
}

static GdkSurface *x11_surface_of(GtkWidget *win) {
  /* GtkWindow implements GtkNative; the header ships no cast macro. */
  return x11_available() ? gtk_native_get_surface((GtkNative *)win) : NULL;
}

/* Position in root (screen) coordinates: a reparenting WM keeps the client
 * inside a frame, so raw XGetWindowAttributes() coords would drift whenever
 * the WM places the frame differently on the next launch. */
static gboolean x11_window_position(GtkWidget *win, int *x, int *y) {
  GdkSurface *s = x11_surface_of(win);
  if (!s) return FALSE;
  Display *dpy = gdk_x11_display_get_xdisplay(gdk_display_get_default());
  Window child;
  XTranslateCoordinates(dpy, gdk_x11_surface_get_xid(s),
                        DefaultRootWindow(dpy), 0, 0, x, y, &child);
  return TRUE;
}

static void x11_window_move_to(GtkWidget *win, int x, int y) {
  GdkSurface *s = x11_surface_of(win);
  if (!s) return;
  Display *dpy = gdk_x11_display_get_xdisplay(gdk_display_get_default());
  Window xid = gdk_x11_surface_get_xid(s);
  Window root = DefaultRootWindow(dpy), parent = root, *children = NULL;
  unsigned int nchildren = 0;
  XQueryTree(dpy, xid, &root, &parent, &children, &nchildren);
  XFree(children);
  /* XMoveWindow() addresses the client inside its (possibly reparented)
   * frame, so translate the root-space target into parent space first. */
  Window child;
  int cx = x, cy = y;
  XTranslateCoordinates(dpy, root, parent, x, y, &cx, &cy, &child);
  XMoveWindow(dpy, xid, cx, cy);
  XFlush(dpy);
}
#else
static gboolean x11_window_position(GtkWidget *win, int *x, int *y) {
  (void)win; (void)x; (void)y;
  return FALSE;
}
static void x11_window_move_to(GtkWidget *win, int x, int y) {
  (void)win; (void)x; (void)y;
}
#endif

static void settings_load(AppWin *w) {
  char *path = settings_path();
  GKeyFile *kf = g_key_file_new();
  if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
    int rm = g_key_file_get_integer(kf, "playback", "repeat-mode", NULL);
    if (rm >= REPEAT_OFF && rm <= REPEAT_ONE)
      w->repeat_mode = rm;
    w->shuffle = g_key_file_get_boolean(kf, "playback", "shuffle-enabled", NULL);
    GError *e = NULL;
    double vol = g_key_file_get_double(kf, "playback", "volume", &e);
    if (!e && vol >= 0.0 && vol <= 1.0)
      w->volume = vol;
    g_clear_error(&e);
    /* Off when the key is missing (get_boolean returns FALSE on error). */
    w->loudnorm = g_key_file_get_boolean(kf, "playback", "loudness-normalization", NULL);
    /* View settings live in their own group: they change what is shown, not
     * how it plays (RELEASE_GOALS §2 album grouping). */
    w->group_by_album = g_key_file_get_boolean(kf, "view", "group-by-album", NULL);
    /* Column sort (RELEASE_GOALS §2): name + direction; a missing or
     * unknown name means the natural order. */
    char *sc = g_key_file_get_string(kf, "view", "sort-column", NULL);
    if (sc) {
      w->sort_col = parse_sort_column(sc);
      g_free(sc);
    }
    w->sort_desc = g_key_file_get_boolean(kf, "view", "sort-descending", NULL);
    /* Named playlists (RELEASE_GOALS §3): the playlist this session is
     * bound to; missing or empty means scratch (session only). Checked
     * against playlists.ini at startup (init_named_playlists). */
    char *act = g_key_file_get_string(kf, "playlists", "active", NULL);
    if (act && act[0])
      w->playlist_name = act;
    else
      g_free(act);
    /* Window geometry (RELEASE_GOALS §2): size always, position on X11 only.
     * Missing keys read back as 0, which the callers treat as unset. */
    w->saved_w = g_key_file_get_integer(kf, "window", "width", NULL);
    w->saved_h = g_key_file_get_integer(kf, "window", "height", NULL);
    w->saved_x = g_key_file_get_integer(kf, "window", "x", NULL);
    w->saved_y = g_key_file_get_integer(kf, "window", "y", NULL);
    w->saved_set = g_key_file_has_key(kf, "window", "x", NULL) ||
                   g_key_file_has_key(kf, "window", "y", NULL);
    reorder_flag_trace(w, "settings_load");
  }
  /* missing or corrupt file: keep the defaults */
  g_key_file_free(kf);
  g_free(path);
}

static void settings_save(AppWin *w) {
  char *path = settings_path();
  char *dir = g_path_get_dirname(path);
  gboolean ok = (g_mkdir_with_parents(dir, 0755) >= 0)
               || g_file_test(path, G_FILE_TEST_EXISTS);
  g_free(dir);
  if (!ok) { /* not fatal: the mode just won't persist */
    g_free(path);
    return;
  }
  GKeyFile *kf = g_key_file_new();
  g_key_file_set_integer(kf, "playback", "repeat-mode", w->repeat_mode);
  g_key_file_set_boolean(kf, "playback", "shuffle-enabled", w->shuffle);
  g_key_file_set_boolean(kf, "playback", "loudness-normalization", w->loudnorm);
  g_key_file_set_boolean(kf, "view", "group-by-album", w->group_by_album);
  g_key_file_set_string(kf, "view", "sort-column", sort_column_ini(w->sort_col));
  g_key_file_set_boolean(kf, "view", "sort-descending", w->sort_desc);
  /* Named playlists (RELEASE_GOALS §3): the bound playlist, "" = scratch. */
  g_key_file_set_string(kf, "playlists", "active",
                        w->playlist_name ? w->playlist_name : "");
  if (w->volume_scale)
    g_key_file_set_double(kf, "playback", "volume",
                          gtk_range_get_value(GTK_RANGE(w->volume_scale)));
  /* Window geometry (RELEASE_GOALS §2): the current allocation, captured
   * whenever the rest of the settings are saved (toggles, close-request). */
  if (w->window) {
    int ww = gtk_widget_get_width(w->window);
    int wh = gtk_widget_get_height(w->window);
    if (ww > 0 && wh > 0) {
      g_key_file_set_integer(kf, "window", "width", ww);
      g_key_file_set_integer(kf, "window", "height", wh);
    }
    int wx, wy;
    if (x11_window_position(w->window, &wx, &wy)) {
      /* Drift guard: reparenting WMs shift client-side moves a little
       * (xfwm4 by a few pixels), so the restored window can sit off the
       * saved spot without anyone touching it. Keep the saved intent
       * unless the user actually moved the window this session (rest_*
       * is captured ~1.2s after map, before any manual move is likely).
       * First-ever save has no intent yet: capture whatever is there. */
      gboolean user_moved = w->rest_set &&
                            (abs(wx - w->rest_x) > 4 || abs(wy - w->rest_y) > 4);
      if (!w->saved_set || user_moved) {
        g_key_file_set_integer(kf, "window", "x", wx);
        g_key_file_set_integer(kf, "window", "y", wy);
      } else {
        g_key_file_set_integer(kf, "window", "x", w->saved_x);
        g_key_file_set_integer(kf, "window", "y", w->saved_y);
      }
    }
  }
  char *data = g_key_file_to_data(kf, NULL, NULL);
  if (data) {
    g_file_set_contents(path, data, -1, NULL); /* best effort */
    g_free(data);
  }
  g_key_file_free(kf);
  g_free(path);
}

/* ------------------------------------------------------------------ */
/* Session persistence (RELEASE_GOALS §3 "Playlist persistence")       */
/* ------------------------------------------------------------------ */
/* The playlist, the current track and the playback position survive
 * restarts. They live in their own file, $XDG_CONFIG_HOME/cascara/
 * session.ini — deliberately NOT in settings.ini, which holds the small
 * UI/playback prefs and is rewritten on every toggle, while the session
 * can carry hundreds of paths. Numbered `pathN` keys keep the order
 * explicit, and a truncated file degrades to its prefix instead of
 * garbage (the read stops at the first missing key).
 *
 * Save triggers: the window's close-request (the goal's trigger), every
 * playlist structure change (add/remove/clear), every track change,
 * pause/resume, a SESSION_SAVE_MS-throttled checkpoint from the tick
 * while playing (bounds what a crash can lose), and one final save in
 * main() for signal-driven exits. Saving is best effort: an unwritable
 * config dir just means the session won't survive this launch.
 *
 * Restore happens on activate, and only when no files were given on the
 * command line (explicit files win). Paths that no longer exist are
 * skipped and the saved current index is remapped over the survivors, so
 * a file deleted since the last session can never select the wrong
 * track. The restored track is loaded PAUSED at its saved position —
 * restoring never auto-plays; the user resumes with Play. */

/* Tick checkpoint cadence while playing (see on_tick). */
#define SESSION_SAVE_MS 10000

/* Last checkpoint timestamp (monotonic µs) of the tick-driven saves. */
static gint64 session_last_save_us = 0;

/* Set while restore_session() rebuilds the playlist: the saves those
 * changes would trigger describe a half-restored state and must not
 * overwrite the saved session (which still restores fine if the app dies
 * mid-restore — the pre-restore file is the better snapshot). */
static gboolean session_saving_paused = FALSE;

static char *session_path(void) {
  const char *xdg = g_getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "session.ini", NULL);
  return g_build_filename(g_get_user_config_dir(), "cascara", "session.ini", NULL);
}

/* The stored form of a track path: always absolute. Paths reach the app
 * both from the file dialog (absolute) and from the command line (often
 * relative), and a session restored from a different cwd would otherwise
 * look its relative paths up against the new directory and skip them all.
 * realpath also resolves symlinks; when the file is already gone (deleted
 * mid-session) the cwd-joined form is stored instead, which restore's
 * existence check then skips gracefully. */
static char *session_store_path(const char *path) {
  if (g_path_is_absolute(path))
    return g_strdup(path);
  char *real = realpath(path, NULL);
  if (real)
    return real;
  char *cwd = g_get_current_dir();
  char *joined = g_build_filename(cwd, path, NULL);
  g_free(cwd);
  return joined;
}

/* The ordered pathN keys of the live playlist into `group`; returns the
 * track count. Shared by session.ini and every named-playlist group. */
static guint write_path_keys(GKeyFile *kf, const char *group, AppWin *w) {
  guint i = 0;
  for (GList *l = w->tracks; l; l = l->next, i++) {
    Track *t = l->data;
    char *key = g_strdup_printf("path%u", i);
    g_key_file_set_string(kf, group, key, session_store_path(t->path));
    g_free(key);
  }
  return i;
}

/* The current/position state keys into `group` (the same key names the
 * session and every playlist group use). */
static void write_state_keys(GKeyFile *kf, const char *group, AppWin *w) {
  if (w->current != G_MAXUINT && w->current < g_list_length(w->tracks))
    g_key_file_set_integer(kf, group, "current", (gint)w->current);
  /* Skip the position when the track sits at (or past) its end: an EOS'd
   * pipeline would otherwise record "position = duration", which restores
   * as an immediate re-EOS instead of a fresh start. */
  double pos = player_position(w);
  double dur = player_duration(w);
  if (pos > 0.0 && !(dur > 0.0 && pos >= dur - 0.05))
    g_key_file_set_double(kf, group, "position", pos);
}

static void save_session(AppWin *w) {
  if (session_saving_paused)
    return;
  char *path = session_path();
  char *dir = g_path_get_dirname(path);
  gboolean ok = (g_mkdir_with_parents(dir, 0755) >= 0)
               || g_file_test(path, G_FILE_TEST_EXISTS);
  g_free(dir);
  if (!ok) { /* not fatal: the session just won't survive this launch */
    g_free(path);
    return;
  }
  GKeyFile *kf = g_key_file_new();
  guint i = write_path_keys(kf, "playlist", w);
  write_state_keys(kf, "session", w);
  double pos = player_position(w); /* for the trace line only */
  char *data = g_key_file_to_data(kf, NULL, NULL);
  if (data) {
    g_file_set_contents(path, data, -1, NULL); /* best effort */
    g_free(data);
  }
  if (gap_debug())
    g_printerr("[session] save: n=%u current=%u pos=%.2f -> %s\n",
               i, w->current, pos, path);
  g_key_file_free(kf);
  g_free(path);

  /* Named playlists dual-write (RELEASE_GOALS §3 "Named playlists"): while
   * the session is bound to a playlist, the very same state also refreshes
   * that playlist's group in playlists.ini — adds, removes, reorders, track
   * changes and the throttled play-position checkpoint all land there, so a
   * bound playlist is always exactly the live list. session.ini stays the
   * restore-on-launch source either way; saving stays paused during a
   * restore/playlist switch (above), so a half-built state never reaches
   * disk. */
  if (w->playlist_name && w->playlist_name[0]) {
    GKeyFile *pkf = playlists_load();
    if (!pkf)
      pkf = g_key_file_new();
    g_key_file_remove_group(pkf, w->playlist_name, NULL);
    write_path_keys(pkf, w->playlist_name, w);
    write_state_keys(pkf, w->playlist_name, w);
    g_key_file_set_integer(pkf, w->playlist_name, "saved",
                           (gint)(g_get_real_time() / G_TIME_SPAN_SECOND));
    playlists_store(pkf);
    if (gap_debug())
      g_printerr("[playlist] dual-write: '%s'\n", w->playlist_name);
    g_key_file_free(pkf);
  }
}

/* Make a saved playlist the live one: skip files that no longer exist,
 * remap the saved current index over the survivors, and load that track
 * PAUSED at the saved position — restoring/switching never auto-plays; the
 * user resumes with Play. The live list is torn down first, so a group
 * whose tracks are all gone leaves an empty playlist rather than the
 * previous one. Saving stays paused for the whole rebuild so the pre-switch
 * state survives on disk until something real changes.
 *
 * `paths_group` holds the pathN keys, `state_group` the current/position:
 * they are the same group for a named playlist (playlists.ini keeps one
 * group per playlist), but session.ini splits them — [playlist] for the
 * paths, [session] for the state. */
static void activate_saved_group(AppWin *w, GKeyFile *kf,
                                 const char *paths_group,
                                 const char *state_group) {
  GError *e = NULL;
  gint64 cur = g_key_file_get_integer(kf, state_group, "current", &e);
  if (e) { cur = -1; g_clear_error(&e); }
  e = NULL;
  double pos = g_key_file_get_double(kf, state_group, "position", &e);
  if (e) { pos = -1.0; g_clear_error(&e); }

  /* Collect path0..pathN, dropping files that no longer exist. new_current
   * is the index the saved current track lands at among the survivors
   * (G_MAXUINT when it did not survive or was never saved). */
  GList *paths = NULL;
  guint kept = 0, new_current = G_MAXUINT;
  for (guint i = 0;; i++) {
    char *key = g_strdup_printf("path%u", i);
    char *val = g_key_file_get_string(kf, paths_group, key, NULL);
    g_free(key);
    if (!val)
      break; /* first gap: truncated or foreign layout — treat the rest as absent */
    if (g_file_test(val, G_FILE_TEST_IS_REGULAR)) {
      if (cur >= 0 && (guint)cur == i)
        new_current = kept;
      paths = g_list_append(paths, val);
      kept++;
    } else {
      g_free(val); /* gone since it was saved: skip it */
    }
  }

  clear_live_playlist(w);

  session_saving_paused = TRUE;
  if (paths) {
    /* add_tracks re-reads tags and durations (fresh metadata beats stale
     * copies), rebuilds the rows under any active grouping/sort/filter and
     * invalidates the shuffle queue — the same path a manual add takes. */
    /* Restoring never announces duplicates: a session written by an older
     * build may contain the same path twice, and cleaning it up silently is
     * the "merge" half of the duplicate-handling bullet. */
    add_tracks(w, paths, FALSE, FALSE); /* steals `paths`, frees it */

    if (new_current != G_MAXUINT) {
      w->current = new_current;
      select_current_row(w);
      Track *t = g_list_nth_data(w->tracks, new_current);
      player_load(w, t->path);
      if (w->player.pipeline) {
        /* Load paused: the user resumes with Play. The position seek waits
         * for the first tick that can query one (on_tick's resume_pos gate). */
        gst_element_set_state(w->player.pipeline, GST_STATE_PAUSED);
        w->player.state = PL_PAUSED;
        if (pos > 0.0)
          w->resume_pos = pos;
      }
      update_now_playing(w);
    }
  }
  session_saving_paused = FALSE;
}

static void restore_session(AppWin *w) {
  char *path = session_path();
  GKeyFile *kf = g_key_file_new();
  gboolean loaded = g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
  g_free(path);
  if (!loaded) { /* missing, unreadable or corrupt: nothing to restore */
    g_key_file_free(kf);
    return;
  }
  activate_saved_group(w, kf, "playlist", "session");
  g_key_file_free(kf);
}

/* ------------------------------------------------------------------ */
/* Named playlists (RELEASE_GOALS §3 "Named playlists")                */
/* ------------------------------------------------------------------ */
/* Beyond the auto-saved session, the user can keep several named
 * playlists. They live in $XDG_CONFIG_HOME/cascara/playlists.ini: one
 * GKeyFile group per playlist — the group name IS the playlist name, so
 * names with '=', '[', ']' or control characters are rejected at creation
 * (GKeyFile writes group names raw) — each holding the same pathN /
 * current / position keys session.ini uses, plus a `saved` timestamp.
 * settings.ini remembers the bound playlist (`[playlists] active`), and
 * while bound every save_session() dual-writes the live state into that
 * group (see save_session), so adds, removes, reorders and the play
 * position all persist into the playlist itself.
 *
 * The picker is a "Playlists" menu button on the playlist header row:
 * one flat button per saved playlist (the bound one accented, tooltip
 * showing when it was saved) loads it, and below the list sit "Save
 * current list…" (prompt for a name, then bind), "Save changes" (re-write
 * the bound group now), "Rename…" / "Delete…" (bound only) and "New
 * playlist…" (prompt, then start bound to an empty list). Loading
 * replaces the live list: when the session is NOT bound and the list is
 * non-empty, a confirm dialog guards the scratch tracks; when it IS bound
 * there is nothing to lose — the list on disk already is the live one.
 * A launch with explicit command-line files detaches instead: those files
 * replace the session, and a binding would let them overwrite the bound
 * playlist with a partial list. */

static char *playlists_path(void) {
  const char *xdg = g_getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "playlists.ini", NULL);
  return g_build_filename(g_get_user_config_dir(), "cascara", "playlists.ini",
                          NULL);
}

/* The playlist store, or NULL when missing/unreadable (a fresh empty one
 * is the caller's to build). */
static GKeyFile *playlists_load(void) {
  char *path = playlists_path();
  GKeyFile *kf = g_key_file_new();
  if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
    g_key_file_free(kf);
    kf = NULL;
  }
  g_free(path);
  return kf;
}

/* Write the store back (best effort, like every other config write). */
static void playlists_store(GKeyFile *kf) {
  char *path = playlists_path();
  char *dir = g_path_get_dirname(path);
  gboolean ok = (g_mkdir_with_parents(dir, 0755) >= 0)
               || g_file_test(path, G_FILE_TEST_EXISTS);
  g_free(dir);
  if (ok) {
    char *data = g_key_file_to_data(kf, NULL, NULL);
    if (data) {
      g_file_set_contents(path, data, -1, NULL);
      g_free(data);
    }
  }
  g_free(path);
}

static gint cmp_playlist_name(gconstpointer a, gconstpointer b) {
  return g_utf8_collate((const char *)a, (const char *)b);
}

/* The saved playlist names (the file's groups), collation-sorted. */
static GSList *playlist_names(GKeyFile *kf) {
  GSList *names = NULL;
  if (!kf)
    return NULL;
  gsize n = 0;
  gchar **groups = g_key_file_get_groups(kf, &n);
  for (gsize i = 0; i < n; i++)
    names = g_slist_prepend(names, g_strdup(groups[i]));
  g_strfreev(groups);
  return g_slist_sort(names, cmp_playlist_name);
}

/* Trim and validate a playlist name. Returns a fresh normalized name, or
 * NULL with *error set to a user-facing reason. */
static char *playlist_name_normalize(const char *raw, char **error) {
  *error = NULL;
  if (!raw) {
    *error = g_strdup("The name is empty.");
    return NULL;
  }
  char *name = g_strstrip(g_strdup(raw));
  if (!name[0]) {
    *error = g_strdup("The name is empty.");
    g_free(name);
    return NULL;
  }
  for (const char *p = name; *p; p++) {
    guint8 c = (guint8)*p;
    /* Structural for GKeyFile (groups are written raw), corrupting for a
     * line-based file, or invisible. UTF-8 continuation bytes are >= 0x80
     * and pass, so accented/CJK names are fine. */
    if (c < 0x20 || c == 0x7f || c == '=' || c == '[' || c == ']') {
      *error = g_strdup("The name cannot contain '=', '[', ']' or "
                        "control characters.");
      g_free(name);
      return NULL;
    }
  }
  return name;
}

/* The header label names the view: "Playlist", plus the bound playlist's
 * name (RELEASE_GOALS §3) and/or the grouping state (RELEASE_GOALS §2). */
static void update_playlist_header(AppWin *w) {
  if (!w->playlist_header_label)
    return; /* not built yet */
  GString *s = g_string_new("Playlist");
  if (w->playlist_name && w->playlist_name[0])
    g_string_append_printf(s, " \342\200\224 %s", w->playlist_name); /* — */
  if (w->group_by_album)
    g_string_append(s, " \342\200\224 grouped by album");
  gtk_label_set_text(GTK_LABEL(w->playlist_header_label), s->str);
  g_string_free(s, TRUE);
}

/* Bind (or rebind) the session to a playlist: remember it in settings.ini
 * and sync the header and the picker. Passing NULL unbinds (scratch). */
static void bind_playlist(AppWin *w, const char *name /* may be NULL */) {
  g_free(w->playlist_name);
  w->playlist_name = (name && name[0]) ? g_strdup(name) : NULL;
  settings_save(w);
  update_playlist_header(w);
  refresh_playlist_menu(w);
}

/* Load a saved playlist into the live list (see the section comment for
 * what a load does and does not confirm). */
static void load_named_playlist(AppWin *w, const char *name) {
  GKeyFile *kf = playlists_load();
  if (!kf || !g_key_file_has_group(kf, name)) {
    if (kf)
      g_key_file_free(kf);
    /* Gone from disk (deleted outside the app): drop a stale binding too
     * rather than resurrect the group on the next save. */
    if (w->playlist_name && !g_strcmp0(w->playlist_name, name)) {
      g_free(w->playlist_name);
      w->playlist_name = NULL;
      settings_save(w);
      update_playlist_header(w);
    }
    refresh_playlist_menu(w);
    show_alert(w, "Playlist not found",
               g_strdup_printf("\342\200\234%s\342\200\235 is no longer saved "
                              "in playlists.ini.", name)); /* “ ” */
    return;
  }
  activate_saved_group(w, kf, name, name);
  g_key_file_free(kf);
  bind_playlist(w, name);
  save_session(w); /* the session now mirrors the loaded playlist */
}

/* Save the live list under a new name and bind to it. */
static void playlist_save_as(AppWin *w, const char *name) {
  GKeyFile *kf = playlists_load();
  if (!kf)
    kf = g_key_file_new();
  g_key_file_remove_group(kf, name, NULL);
  write_path_keys(kf, name, w);
  write_state_keys(kf, name, w);
  g_key_file_set_integer(kf, name, "saved",
                         (gint)(g_get_real_time() / G_TIME_SPAN_SECOND));
  playlists_store(kf);
  g_key_file_free(kf);
  bind_playlist(w, name);
  save_session(w); /* session and playlist now hold the same state */
}

/* Move a playlist's group to a new name (all keys carry over). */
static void playlist_rename(AppWin *w, const char *old_name, const char *new_name) {
  if (!old_name || !old_name[0])
    return;
  GKeyFile *kf = playlists_load();
  if (!kf)
    kf = g_key_file_new();
  if (g_key_file_has_group(kf, old_name)) {
    gsize n = 0;
    gchar **keys = g_key_file_get_keys(kf, old_name, &n, NULL);
    for (gsize i = 0; i < n; i++) {
      char *val = g_key_file_get_string(kf, old_name, keys[i], NULL);
      if (val) {
        g_key_file_set_string(kf, new_name, keys[i], val);
        g_free(val);
      }
    }
    g_strfreev(keys);
    g_key_file_remove_group(kf, old_name, NULL);
  }
  g_key_file_set_integer(kf, new_name, "saved",
                         (gint)(g_get_real_time() / G_TIME_SPAN_SECOND));
  playlists_store(kf);
  g_key_file_free(kf);
  bind_playlist(w, new_name);
}

/* Remove a playlist; the live list stays as it is, unbound. */
static void playlist_delete(AppWin *w, const char *name) {
  GKeyFile *kf = playlists_load();
  if (kf) {
    g_key_file_remove_group(kf, name, NULL);
    playlists_store(kf);
    g_key_file_free(kf);
  }
  bind_playlist(w, NULL); /* also unbinds + syncs header/picker */
}

/* Start a new, empty playlist: create its group, clear the live list and
 * bind to the fresh name. */
static void playlist_new(AppWin *w, const char *name) {
  GKeyFile *kf = playlists_load();
  if (!kf)
    kf = g_key_file_new();
  g_key_file_remove_group(kf, name, NULL);
  /* A single `saved` key keeps the (empty) group in the file, so the
   * picker lists it right away. */
  g_key_file_set_integer(kf, name, "saved",
                         (gint)(g_get_real_time() / G_TIME_SPAN_SECOND));
  playlists_store(kf);
  g_key_file_free(kf);
  clear_live_playlist(w);
  bind_playlist(w, name);
  save_session(w); /* the empty list is the session now */
}

/* Startup: verify the persisted binding still names a saved playlist
 * (deleted outside the app -> drop it), then sync header and picker. */
static void init_named_playlists(AppWin *w) {
  if (w->playlist_name && w->playlist_name[0]) {
    GKeyFile *kf = playlists_load();
    gboolean exists = kf && g_key_file_has_group(kf, w->playlist_name);
    if (kf)
      g_key_file_free(kf);
    if (!exists) {
      g_free(w->playlist_name);
      w->playlist_name = NULL;
      settings_save(w);
    }
  }
  update_playlist_header(w);
  refresh_playlist_menu(w);
}

/* ---- the name prompt (save as / rename / new) --------------------- */

typedef enum { PROMPT_SAVE_AS, PROMPT_RENAME, PROMPT_NEW } NamePromptMode;

typedef struct {
  AppWin *w;
  NamePromptMode mode;
  char *initial; /* pre-filled text (rename), or "" */
} NamePrompt;

static void name_prompt_free(gpointer p) {
  NamePrompt *np = p;
  g_free(np->initial);
  g_free(np);
}

static void on_name_prompt_ok(GtkButton *b, gpointer user_data) {
  (void)b;
  GtkWidget *dlg = user_data;
  NamePrompt *np = g_object_get_data(G_OBJECT(dlg), "cascara-prompt");
  GtkWidget *entry = g_object_get_data(G_OBJECT(dlg), "cascara-entry");
  AppWin *w = np->w;

  char *error = NULL;
  char *name = playlist_name_normalize(
      gtk_editable_get_text(GTK_EDITABLE(entry)), &error);
  if (!name) {
    show_alert_on(dlg, "Invalid playlist name", error);
    return; /* the prompt stays open to fix the name */
  }
  GKeyFile *kf = playlists_load();
  gboolean exists = kf && g_key_file_has_group(kf, name);
  if (kf)
    g_key_file_free(kf);
  /* Re-using the bound playlist's own name is not a clash: for rename it
   * is a no-op, for save-as/new it is exactly "overwrite it". */
  gboolean self = w->playlist_name && !g_strcmp0(name, w->playlist_name);
  if (exists && !self) {
    show_alert_on(dlg, "Playlist already exists",
                  g_strdup_printf("A playlist named \342\200\234%s\342\200\235 "
                                 "already exists.", name));
    g_free(name);
    return;
  }
  switch (np->mode) {
    case PROMPT_SAVE_AS:
      playlist_save_as(w, name);
      break;
    case PROMPT_RENAME:
      playlist_rename(w, w->playlist_name ? w->playlist_name : name, name);
      break;
    case PROMPT_NEW:
      playlist_new(w, name);
      break;
  }
  g_free(name);
  gtk_window_destroy(GTK_WINDOW(dlg));
}

/* The small modal name entry shared by the three prompt flows. */
static void prompt_playlist_name(AppWin *w, NamePromptMode mode,
                                 const char *initial) {
  GtkWidget *dlg = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dlg),
                       mode == PROMPT_RENAME  ? "Rename playlist"
                       : mode == PROMPT_SAVE_AS ? "Save playlist"
                                                : "New playlist");
  gtk_window_set_transient_for(GTK_WINDOW(dlg), GTK_WINDOW(w->window));
  gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
  gtk_window_set_default_size(GTK_WINDOW(dlg), 380, -1);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_top(box, 16);
  gtk_widget_set_margin_bottom(box, 16);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);

  GtkWidget *hint = gtk_label_new(mode == PROMPT_RENAME
                                      ? "New name for the bound playlist:"
                                  : mode == PROMPT_SAVE_AS
                                      ? "Name for the current list:"
                                      : "Name for the new playlist:");
  gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
  gtk_widget_set_halign(hint, GTK_ALIGN_START);

  GtkWidget *entry = gtk_entry_new();
  if (initial && initial[0])
    gtk_editable_set_text(GTK_EDITABLE(entry), initial);

  GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(btns, GTK_ALIGN_END);
  gtk_widget_set_margin_top(btns, 4);
  GtkWidget *cancel_btn = gtk_button_new_with_label("Cancel");
  g_signal_connect_swapped(cancel_btn, "clicked",
                           G_CALLBACK(gtk_window_destroy), dlg);
  GtkWidget *ok_btn = gtk_button_new_with_label(
      mode == PROMPT_RENAME ? "Rename" : mode == PROMPT_SAVE_AS ? "Save" : "Create");
  gtk_widget_add_css_class(ok_btn, "suggested-action");
  g_signal_connect(ok_btn, "clicked", G_CALLBACK(on_name_prompt_ok), dlg);
  /* Enter in the entry is the same as clicking the action button. */
  g_signal_connect(entry, "activate", G_CALLBACK(on_name_prompt_ok), dlg);

  gtk_box_append(GTK_BOX(btns), cancel_btn);
  gtk_box_append(GTK_BOX(btns), ok_btn);
  gtk_box_append(GTK_BOX(box), hint);
  gtk_box_append(GTK_BOX(box), entry);
  gtk_box_append(GTK_BOX(box), btns);
  gtk_window_set_child(GTK_WINDOW(dlg), box);

  NamePrompt *np = g_new0(NamePrompt, 1);
  np->w = w;
  np->mode = mode;
  np->initial = g_strdup(initial ? initial : "");
  g_object_set_data_full(G_OBJECT(dlg), "cascara-prompt", np,
                         name_prompt_free);
  g_object_set_data(G_OBJECT(dlg), "cascara-entry", entry);

  gtk_window_present(GTK_WINDOW(dlg));
}

/* ---- picker menu handlers ------------------------------------------ */

/* Loading runs from an idle so the refresh it triggers can rebuild (and
 * thereby destroy) the popover's buttons while the click handler is still
 * on the stack — the same deferral the save action uses. */
typedef struct {
  AppWin *w;
  char *name;
} PickJob;

static gboolean pick_job_run(gpointer data) {
  PickJob *job = data;
  load_named_playlist(job->w, job->name);
  g_free(job->name);
  g_free(job);
  return G_SOURCE_REMOVE;
}

/* gtk_alert_dialog_choose callback. The PickJob rides along as user_data:
 * by the time this runs the dialog may already be destroyed, so nothing is
 * read back off it except the chosen button index. */
static void on_playlist_load_chosen(GObject *dlg_obj, GAsyncResult *res,
                                    gpointer user_data) {
  PickJob *job = user_data;
  GError *err = NULL;
  int response =
      gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dlg_obj), res, &err);
  if (err) {
    g_warning("playlist dialog failed: %s", err->message);
    g_error_free(err);
    response = -1;
  }
  if (response == 1) { /* "Load" (second button) */
    g_idle_add(pick_job_run, job); /* pick_job_run frees the job */
  } else {
    g_free(job->name);
    g_free(job);
  }
}

static void on_playlist_pick_clicked(GtkButton *b, gpointer user_data) {
  AppWin *w = user_data;
  const char *name = g_object_get_data(G_OBJECT(b), "cascara-name");
  if (!name)
    return;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  if (w->playlist_name && !g_strcmp0(name, w->playlist_name))
    return; /* already bound to it: nothing to load */
  if (!w->playlist_name && w->tracks) {
    /* Scratch list would be replaced: confirm first. */
    GtkAlertDialog *dlg =
        gtk_alert_dialog_new("Load playlist \342\200\234%s\342\200\235?", name);
    gtk_alert_dialog_set_detail(
        dlg, "The current list is not saved to a playlist and will be "
             "replaced. Its files stay on disk.");
    const char *buttons[] = { "Cancel", "Load", NULL };
    gtk_alert_dialog_set_buttons(dlg, buttons);
    PickJob *job = g_new0(PickJob, 1);
    job->w = w;
    job->name = g_strdup(name);
    gtk_alert_dialog_choose(dlg, GTK_WINDOW(w->window), NULL,
                            (GAsyncReadyCallback)on_playlist_load_chosen, job);
    return;
  }
  PickJob *job = g_new0(PickJob, 1);
  job->w = w;
  job->name = g_strdup(name);
  g_idle_add(pick_job_run, job);
}

static void on_playlist_save_as_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  prompt_playlist_name(w, PROMPT_SAVE_AS, NULL);
}

static gboolean idle_save_job_run(gpointer u) {
  AppWin *w = u;
  save_session(w);          /* dual-writes the bound group */
  refresh_playlist_menu(w); /* fresh "saved" time in the tooltips */
  return G_SOURCE_REMOVE;
}

static void on_playlist_save_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  g_idle_add(idle_save_job_run, w);
}

static void on_playlist_rename_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  prompt_playlist_name(w, PROMPT_RENAME, w->playlist_name);
}

typedef struct {
  AppWin *w;
  char *name;
} DeleteJob;

/* gtk_alert_dialog_choose callback; response 1 = "Delete". The name rides
 * in the job, not on the dialog: the dialog may be gone by callback time. */
static void on_playlist_delete_chosen(GObject *dlg_obj, GAsyncResult *res,
                                      gpointer user_data) {
  DeleteJob *job = user_data;
  GError *err = NULL;
  int response =
      gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dlg_obj), res, &err);
  if (err) {
    g_warning("playlist dialog failed: %s", err->message);
    g_error_free(err);
    response = -1;
  }
  if (response == 1)
    playlist_delete(job->w, job->name);
  g_free(job->name);
  g_free(job);
}

static void on_playlist_delete_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  if (!w->playlist_name)
    return;
  DeleteJob *job = g_new0(DeleteJob, 1);
  job->w = w;
  job->name = g_strdup(w->playlist_name);
  GtkAlertDialog *dlg = gtk_alert_dialog_new("Delete playlist?");
  gtk_alert_dialog_set_detail(
      dlg, g_strdup_printf("\342\200\234%s\342\200\235 will be removed from "
                          "playlists.ini. The audio files on disk are not "
                          "touched.", job->name));
  const char *buttons[] = { "Cancel", "Delete", NULL };
  gtk_alert_dialog_set_buttons(dlg, buttons);
  gtk_alert_dialog_choose(dlg, GTK_WINDOW(w->window), NULL,
                          (GAsyncReadyCallback)on_playlist_delete_chosen, job);
}

/* gtk_alert_dialog_choose callback; response 1 = "New playlist". */
static void on_new_playlist_chosen(GObject *dlg_obj, GAsyncResult *res,
                                   gpointer user_data) {
  AppWin *w = user_data;
  GError *err = NULL;
  int response =
      gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dlg_obj), res, &err);
  if (err) {
    g_warning("playlist dialog failed: %s", err->message);
    g_error_free(err);
    response = -1;
  }
  if (response == 1) /* "New playlist" (second button) */
    prompt_playlist_name(w, PROMPT_NEW, NULL);
}

static void on_playlist_new_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  if (w->tracks) {
    GtkAlertDialog *dlg =
        gtk_alert_dialog_new("Start a new playlist?");
    char *detail = NULL;
    if (w->playlist_name)
      detail = g_strdup_printf(
          "The current list will be cleared (its files stay on disk). "
          "\342\200\234%s\342\200\235 keeps its saved copy on disk "
          "until you change it.",
          w->playlist_name);
    else
      detail = g_strdup(
          "The current list will be cleared (its files stay on disk). "
          "It is not bound to a playlist, so nothing saved is lost.");
    gtk_alert_dialog_set_detail(dlg, detail);
    g_free(detail);
    const char *buttons[] = { "Cancel", "New playlist", NULL };
    gtk_alert_dialog_set_buttons(dlg, buttons);
    gtk_alert_dialog_choose(dlg, GTK_WINDOW(w->window), NULL,
                            (GAsyncReadyCallback)on_new_playlist_chosen, w);
    return;
  }
  prompt_playlist_name(w, PROMPT_NEW, NULL);
}

/* Rebuild the picker's popover: one flat button per saved playlist (the
 * bound one accented), then the save/rename/delete/new actions. Called on
 * every state change and at startup; cheap enough for the list sizes
 * involved. */
static void refresh_playlist_menu(AppWin *w) {
  if (!w->playlist_popover)
    return; /* not built yet */

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_margin_top(box, 8);
  gtk_widget_set_margin_bottom(box, 8);
  gtk_widget_set_margin_start(box, 8);
  gtk_widget_set_margin_end(box, 8);
  /* Explicit height floor: the popover's space allocation can cap its height
   * (measured: ~220px for an anchor mid-window), which squeezed the scrolled
   * list to a sliver and clipped rows. A minimum height keeps the list and
   * the action buttons at natural sizes; an over-tall popover simply overflows
   * the window edge, which it is free to draw over. */

  GKeyFile *kf = playlists_load();
  GSList *names = playlist_names(kf);

  if (!names) {
    GtkWidget *hint = gtk_label_new("No saved playlists yet");
    gtk_widget_add_css_class(hint, "search-count");
    gtk_widget_set_halign(hint, GTK_ALIGN_START);
    gtk_widget_set_margin_top(hint, 4);
    gtk_widget_set_margin_bottom(hint, 4);
    gtk_box_append(GTK_BOX(box), hint);
  } else {
    /* Direct rows, no scrolled window: a shrinkable scrolled child kept
     * losing its allocation fight (one row's worth of space no matter the
     * container), clipping rows. The list is capped below instead. */
    const gint PICK_MAX = 12;
    gint n_rows = 0;
    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    for (GSList *l = names; l; l = l->next) {
      if (n_rows == PICK_MAX) {
        gint rest = g_slist_length(l) - 1;
        char *more = g_strdup_printf("\342\200\246and %d more", rest);
        GtkWidget *hint = gtk_label_new(more);
        gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
        gtk_widget_add_css_class(hint, "search-count");
        gtk_box_append(GTK_BOX(vbox), hint);
        g_free(more);
        break;
      }
      const char *name = l->data;
      GtkWidget *btn = gtk_button_new_with_label(name);
      gtk_widget_add_css_class(btn, "flat");
      gtk_widget_add_css_class(btn, "playlist-pick");
      GtkWidget *lbl = gtk_button_get_child(GTK_BUTTON(btn));
      if (GTK_IS_LABEL(lbl)) {
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
        gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
      }
      if (w->playlist_name && !g_strcmp0(name, w->playlist_name))
        gtk_widget_add_css_class(btn, "mode-active");
      char *tip = NULL;
      gint64 saved = g_key_file_get_integer(kf, name, "saved", NULL);
      if (saved > 0) {
        GDateTime *dt = g_date_time_new_from_unix_local((glong)saved);
        if (dt) {
          char *when = g_date_time_format(dt, "%Y-%m-%d %H:%M");
          if (when) {
            tip = g_strdup_printf("Load \342\200\234%s\342\200\235 "
                                 "\342\200\224 saved %s", name, when); /* — */
            g_free(when);
          }
          g_date_time_unref(dt);
        }
      }
      if (!tip)
        tip = g_strdup_printf("Load \342\200\234%s\342\200\235", name);
      gtk_widget_set_tooltip_text(btn, tip);
      g_free(tip);
      g_object_set_data_full(G_OBJECT(btn), "cascara-name", g_strdup(name),
                             g_free);
      g_signal_connect(btn, "clicked", G_CALLBACK(on_playlist_pick_clicked), w);
      gtk_box_append(GTK_BOX(vbox), btn);
      n_rows++;
    }
    gtk_box_append(GTK_BOX(box), vbox);
  }
  g_slist_free_full(names, g_free);
  if (kf) /* playlists_load() returns NULL when the store does not exist yet */
    g_key_file_free(kf);

  gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

  GtkWidget *save_as_btn =
      gtk_button_new_with_label("Save current list\342\200\246"); /* … */
  gtk_widget_set_halign(save_as_btn, GTK_ALIGN_FILL);
  gtk_widget_set_tooltip_text(save_as_btn,
                              "Save the current list under a name and bind "
                              "the session to it");
  g_signal_connect(save_as_btn, "clicked",
                   G_CALLBACK(on_playlist_save_as_clicked), w);
  gtk_box_append(GTK_BOX(box), save_as_btn);

  GtkWidget *save_btn = gtk_button_new_with_label("Save changes");
  gtk_widget_set_halign(save_btn, GTK_ALIGN_FILL);
  gtk_widget_set_sensitive(save_btn, w->playlist_name != NULL);
  char *save_tip = w->playlist_name
                       ? g_strdup_printf("Write the current list into "
                                         "\342\200\234%s\342\200\235 now",
                                         w->playlist_name)
                       : g_strdup("Load or create a playlist first");
  gtk_widget_set_tooltip_text(save_btn, save_tip);
  g_free(save_tip);
  g_signal_connect(save_btn, "clicked",
                   G_CALLBACK(on_playlist_save_clicked), w);
  gtk_box_append(GTK_BOX(box), save_btn);

  GtkWidget *mgmt = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *rename_btn = gtk_button_new_with_label("Rename\342\200\246");
  GtkWidget *delete_btn = gtk_button_new_with_label("Delete\342\200\246");
  gtk_widget_set_hexpand(rename_btn, TRUE);
  gtk_widget_set_hexpand(delete_btn, TRUE);
  gtk_widget_set_sensitive(rename_btn, w->playlist_name != NULL);
  gtk_widget_set_sensitive(delete_btn, w->playlist_name != NULL);
  gtk_widget_set_tooltip_text(rename_btn, "Rename the bound playlist");
  gtk_widget_set_tooltip_text(delete_btn,
                              "Remove the bound playlist from playlists.ini "
                              "(the files stay on disk)");
  g_signal_connect(rename_btn, "clicked",
                   G_CALLBACK(on_playlist_rename_clicked), w);
  g_signal_connect(delete_btn, "clicked",
                   G_CALLBACK(on_playlist_delete_clicked), w);
  gtk_box_append(GTK_BOX(mgmt), rename_btn);
  gtk_box_append(GTK_BOX(mgmt), delete_btn);
  gtk_box_append(GTK_BOX(box), mgmt);

  gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
  GtkWidget *new_btn = gtk_button_new_with_label("New playlist\342\200\246");
  gtk_widget_set_halign(new_btn, GTK_ALIGN_FILL);
  gtk_widget_set_tooltip_text(new_btn,
                              "Start bound to an empty, named playlist");
  g_signal_connect(new_btn, "clicked",
                   G_CALLBACK(on_playlist_new_clicked), w);
  gtk_box_append(GTK_BOX(box), new_btn);

  gtk_window_set_child(GTK_WINDOW(w->playlist_popover), box);
}

/* Closing the picker just hides it; the window is reused across opens. */
static gboolean on_playlist_dialog_close_request(GtkWidget *win, gpointer u) {
  (void)u;
  gtk_widget_set_visible(win, FALSE);
  return TRUE;
}

/* "Playlists" button: refresh then show the picker dialog. */
static void on_playlist_picker_clicked(GtkButton *btn, gpointer user_data) {
  (void)btn;
  AppWin *w = user_data;
  refresh_playlist_menu(w);
  gtk_window_present(GTK_WINDOW(w->playlist_popover));
}

static void invalidate_queue(AppWin *w) { w->queue_dirty = TRUE; }

/* Fisher–Yates permutation of the current playlist's indices, built with
 * g_random_int_range. The current track (if still in the list) is pinned to
 * the front so a rebuild never skips it. */
static void build_queue(AppWin *w) {
  guint n = g_list_length(w->tracks);
  g_free(w->queue);
  w->queue = NULL;
  w->queue_len = w->queue_pos = 0;
  w->queue_dirty = FALSE;
  if (n == 0) return;

  guint *q = g_new(guint, n);
  for (guint i = 0; i < n; i++) q[i] = i;
  for (guint i = n - 1; i > 0; i--) {
    guint j = (guint)g_random_int_range(0, (int)(i + 1));
    guint tmp = q[i]; q[i] = q[j]; q[j] = tmp;
  }
  if (w->current != G_MAXUINT && w->current < n) {
    for (guint i = 0; i < n; i++)
      if (q[i] == w->current) { q[i] = q[0]; q[0] = w->current; break; }
  }
  w->queue = q;
  w->queue_len = n;
  w->queue_pos = 0;
}

/* Pick the next track to play.
 * Returns: index >= 0  -> play it
 *          -1          -> stop (end of list, repeat off)
 *          -2          -> replay the current track (repeat-one on EOS) */
static int pick_next(AppWin *w) {
  guint n = g_list_length(w->tracks);
  if (n == 0) return -1;
  if (w->current == G_MAXUINT || w->current >= n)
    w->current = 0;

  if (w->repeat_mode == REPEAT_ONE)
    return -2; /* re-play the current track */

  if (w->shuffle) {
    gboolean exhausted = (w->queue_pos >= w->queue_len);
    if (w->queue_dirty || exhausted)
      build_queue(w); /* refillable: fresh permutation of the *current* list */
    guint next = w->queue[w->queue_pos++];
    /* Avoid immediate repetition when a redraw is possible. A rebuild
     * pins the current track to the front, so an exhaustion landing on
     * it would otherwise replay it at the cycle boundary: consume the
     * pinned head instead (it was just played). */
    if (next == w->current && n > 1) {
      if (exhausted)
        next = w->queue[w->queue_pos++];
      else {
        if (w->queue_dirty || w->queue_pos >= w->queue_len)
          build_queue(w);
        next = w->queue[w->queue_pos++];
      }
    }
    return (int)next;
  }

  if (w->repeat_mode == REPEAT_ALL)
    return (int)((w->current + 1) % n);
  if (w->current + 1 < n)
    return (int)(w->current + 1);
  return -1; /* end of list, repeat off: today's stop behavior */
}

static void update_mode_buttons(AppWin *w) {
  const char *icon;
  switch (w->repeat_mode) {
    case REPEAT_ALL: icon = "media-playlist-repeat-symbolic"; break;
    case REPEAT_ONE: icon = "media-playlist-repeat-song-symbolic"; break;
    default:         icon = NULL; break;
  }
  /* A NULL icon name leaves the image blank: an empty button means off. */
  gtk_image_set_from_icon_name(GTK_IMAGE(w->repeat_icon), icon);
  const char *tip = w->repeat_mode == REPEAT_ALL ? "Repeat: all (R)"
                  : w->repeat_mode == REPEAT_ONE ? "Repeat: one (R)"
                                                 : "Repeat: off (R)";
  gtk_widget_set_tooltip_text(w->repeat_button, tip);

  gtk_image_set_from_icon_name(GTK_IMAGE(w->shuffle_icon),
                               "media-playlist-shuffle-symbolic");
  if (w->shuffle)
    gtk_widget_add_css_class(w->shuffle_button, "mode-active");
  else
    gtk_widget_remove_css_class(w->shuffle_button, "mode-active");
  gtk_widget_set_tooltip_text(w->shuffle_button,
                              w->shuffle ? "Shuffle: on (S)" : "Shuffle: off (S)");
}

static void cycle_repeat(AppWin *w) {
  w->repeat_mode = (RepeatMode)((w->repeat_mode + 1) % 3);
  settings_save(w);
  update_mode_buttons(w);
  mpris_sync(w); /* LoopStatus push */
}

static void toggle_shuffle(AppWin *w) {
  w->shuffle = !w->shuffle;
  invalidate_queue(w); /* on: rebuild from the current track; off: discard */
  settings_save(w);
  update_mode_buttons(w);
  mpris_sync(w); /* Shuffle push */
}

/* Album grouping (RELEASE_GOALS §2): a view toggle, not a playback mode —
 * `tracks`, the shuffle queue and prev/next all keep working over the
 * canonical list, so this only re-lays out the rows. */
static void update_group_button(AppWin *w) {
  if (w->group_by_album)
    gtk_widget_add_css_class(w->group_button, "mode-active");
  else
    gtk_widget_remove_css_class(w->group_button, "mode-active");
  gtk_widget_set_tooltip_text(w->group_button,
                              w->group_by_album
                                  ? "Group by album: on (G)"
                                  : "Group by album: off (G)");
  update_playlist_header(w);
}

static void toggle_group_by_album(AppWin *w) {
  w->group_by_album = !w->group_by_album;
  reorder_flag_trace(w, "toggle_group_by_album");
  settings_save(w);
  update_group_button(w);
  rebuild_playlist_rows(w); /* also re-marks the current track */
}

/* Mute toggle (RELEASE_GOALS §1): the `volume` element's `mute` property
 * is the mute store AND the "remember last non-mute level" store — it
 * zeroes samples while muted but keeps `volume` untouched, so unmute
 * restores exactly the slider value with no app-side bookkeeping. */
static void update_mute_button(AppWin *w) {
  const char *icon;
  if (w->muted) {
    icon = "audio-volume-muted-symbolic";
  } else {
    double v = w->volume_scale
               ? gtk_range_get_value(GTK_RANGE(w->volume_scale)) : w->volume;
    icon = v > 2.0 / 3 ? "audio-volume-high-symbolic"
         : v > 1.0 / 3 ? "audio-volume-medium-symbolic"
                       : "audio-volume-low-symbolic";
  }
  gtk_image_set_from_icon_name(GTK_IMAGE(w->mute_icon), icon);
  gtk_widget_set_tooltip_text(w->mute_button,
                              w->muted ? "Unmute (M)" : "Mute (M)");
}

static void toggle_mute(AppWin *w) {
  w->muted = !w->muted;
  if (w->player.volume)
    g_object_set(w->player.volume, "mute", w->muted, NULL);
  update_mute_button(w);
  settings_save(w);
}

/* Loudness normalization toggle (RELEASE_GOALS §1): the rgvolume element is
 * built into the pipeline per track, so toggling only affects pipelines built
 * afterwards (cold loads, prewarm/gapless switch-ins) — the live pipeline is
 * never re-linked. The button is disabled outright when the rgvolume plugin
 * is missing (startup availability guard in main). */
static void update_loudnorm_button(AppWin *w) {
  if (w->loudnorm && rgvolume_available)
    gtk_widget_add_css_class(w->loudnorm_button, "mode-active");
  else
    gtk_widget_remove_css_class(w->loudnorm_button, "mode-active");
  const char *tip =
      !rgvolume_available
          ? "Loudness normalization: unavailable (rgvolume plugin missing)"
          : w->loudnorm
              ? "Loudness normalization: on (L) — ReplayGain tags applied to newly loaded tracks"
              : "Loudness normalization: off (L)";
  gtk_widget_set_tooltip_text(w->loudnorm_button, tip);
}

static void toggle_loudnorm(AppWin *w) {
  if (!rgvolume_available) return;
  w->loudnorm = !w->loudnorm;
  settings_save(w);
  update_loudnorm_button(w);
}

/* ------------------------------------------------------------------ */
/* Signals                                                             */
/* ------------------------------------------------------------------ */

static gboolean on_tick(gpointer user_data) {
  AppWin *w = user_data;

  /* Session resume (RELEASE_GOALS §3): the restored track was loaded
   * paused; issue its position seek once the pipeline answers position
   * queries (preroll done — local-file preroll measures in single-digit
   * ms and the first tick is 250 ms after the load, so this is effectively
   * always ready; the gate keeps a slow preroll from racing the seek). */
  if (w->resume_pos >= 0.0 && w->player.pipeline &&
      player_position(w) >= 0.0) {
    player_seek(w, w->resume_pos);
    w->resume_pos = -1.0;
  }

  /* Session checkpoint while playing (RELEASE_GOALS §3): every
   * SESSION_SAVE_MS, persist the live position so a crash loses at most
   * that much. Structural saves already happen on add/remove/clear, track
   * changes and pauses; this only refreshes the position. */
  if (w->player.state == PL_PLAYING) {
    gint64 now_us = g_get_monotonic_time();
    if (now_us - session_last_save_us >= (gint64)SESSION_SAVE_MS * 1000) {
      session_last_save_us = now_us;
      save_session(w);
    }
  }

  double dur = player_duration(w);
  if (dur > 0) {
    gtk_adjustment_set_upper(w->pos_adj, dur);
    char buf[32];
    fmt_time(dur, buf, sizeof buf);
    gtk_label_set_text(GTK_LABEL(w->total_label), buf);
  }

  /* A user seek is in flight: don't fight the slider or the drag, and don't
   * overwrite the "seeking…" label — poll for confirmation instead
   * (RELEASE_GOALS §1 seek accuracy feedback). */
  if (w->seeking.active) {
    seek_poll(w);
    return G_SOURCE_CONTINUE;
  }

  double pos = player_position(w);
  if (pos >= 0)
    gtk_adjustment_set_value(w->pos_adj, pos);
  char buf[32];
  fmt_time(pos, buf, sizeof buf);
  gtk_label_set_text(GTK_LABEL(w->time_label), buf);

  /* Gapless prewarm (RELEASE_GOALS §1): while playing, and within the
   * PREWARM_MARGIN of the end, start building + pre-rolling the next
   * track's pipeline in a worker thread. At EOS the main loop then swaps
   * the warm pipeline in instead of cold-rebuilding. The tick's 250 ms
   * granularity is far finer than the preroll takes (~10 ms measured), so
   * triggering from the tick rather than an about-to-finish signal costs
   * nothing and needs no urisourcebin restructure. */
  if (w->player.state == PL_PLAYING && dur > 0 && pos >= 0 &&
      dur - pos <= PREWARM_MARGIN && !atomic_load(&w->player.prewarm_active) &&
      !gap_prewarm_ready(w))
    prewarm_start(w);
  return G_SOURCE_CONTINUE;
}

static void on_repeat_clicked(GtkButton *b, gpointer u) { (void)b; cycle_repeat(u); }
static void on_shuffle_clicked(GtkButton *b, gpointer u) { (void)b; toggle_shuffle(u); }
static void on_mute_clicked(GtkButton *b, gpointer u) { (void)b; toggle_mute(u); }
static void on_loudnorm_clicked(GtkButton *b, gpointer u) { (void)b; toggle_loudnorm(u); }
static void on_group_clicked(GtkButton *b, gpointer u) { (void)b; toggle_group_by_album(u); }

/* A column header was clicked: another column sorts ascending, the active
 * column reverses, and reversing again clears back to the natural order
 * (RELEASE_GOALS §2 "Column headers + sortable playlist"). The column is
 * looked up from the button itself — the signal carries the window. */
static void on_sort_clicked(GtkButton *b, gpointer u) {
  AppWin *w = u;
  SortColumn col = SORT_NONE;
  for (SortColumn c = SORT_TITLE; c <= SORT_LENGTH; c++)
    if (w->sort_header_button[c] == GTK_WIDGET(b)) { col = c; break; }
  if (col == SORT_NONE) return; /* not one of ours; nothing to do */

  if (w->sort_col != col) {
    w->sort_col = col;
    w->sort_desc = FALSE;
  } else if (!w->sort_desc) {
    w->sort_desc = TRUE;
  } else {
    w->sort_col = SORT_NONE;
    w->sort_desc = FALSE;
  }
  reorder_flag_trace(w, "on_sort_clicked");
  settings_save(w); /* the sort is a view setting, like grouping */
  update_sort_headers(w);
  rebuild_playlist_rows(w);
}

/* Seek when the slider moves away from the real position (click/drag/release).
 * value-changed also fires for every tick-driven update: the 1.5 s deadband
 * (and the seeking flag, which swallows even snap writes) is what keeps our
 * own position updates from re-seeking. While a seek is in flight the handler
 * only records the new target — on_tick issues the actual (throttled)
 * re-seek and runs the confirmation poll. */
static void on_seek_changed(GtkAdjustment *adj, gpointer user_data) {
  AppWin *w = user_data;
  if (w->player.state == PL_STOPPED) return;
  double val = gtk_adjustment_get_value(adj);
  if (w->seeking.active) {
    if (fabs(val - w->seeking.target) > 0.25)
      w->seeking.target = val;
    return;
  }
  double pos = player_position(w);
  if (pos >= 0 && fabs(val - pos) <= SEEK_DEADBAND_S) return;
  seek_begin(w, val);
  player_seek(w, val);
}

/* Both handlers read the row's own RowRef: in the grouped view the row's
 * position is not its track index, and album headers are rows too (they are
 * not selectable, but stay defensive). */
static void on_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer user_data) {
  (void)box;
  AppWin *w = user_data;
  RowRef *r = row_ref(GTK_WIDGET(row));
  if (!r || r->header) return;
  w->current = r->track;
  update_now_playing(w); /* re-marks the list */
}

static void on_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer user_data) {
  (void)box;
  AppWin *w = user_data;
  RowRef *r = row_ref(GTK_WIDGET(row));
  if (!r || r->header) return;
  select_and_play(w, r->track);
}

/* Search / filter (RELEASE_GOALS §2): the entry refilters on every
 * keystroke. Rebuilding the (small) row set per keystroke is the same rule
 * rebuild_playlist_rows already follows — cheaper to keep correct than to
 * diff — and `tracks` is never touched. */
static void on_search_changed(GtkEntry *entry, gpointer user_data) {
  AppWin *w = user_data;
  /* The GtkEditable text API, not the entry-specific one: gtk_entry_get_text
   * is gone from current GTK 4 headers, gtk_editable_get_text is the
   * available-in-all spelling and works on every GTK 4 version. */
  set_filter(w, gtk_editable_get_text(GTK_EDITABLE(entry)));
  rebuild_playlist_rows(w); /* also refreshes the N-of-M count label */
}

static void on_search_icon_press(GtkEntry *entry, GtkEntryIconPosition pos,
                                 GdkEvent *event, gpointer user_data) {
  (void)event; (void)user_data;
  if (pos == GTK_ENTRY_ICON_SECONDARY)
    gtk_editable_set_text(GTK_EDITABLE(entry), ""); /* "changed" -> refilter */
}

/* Enter plays the first visible match, like activating its row. */
static void on_search_activate(GtkEntry *entry, gpointer user_data) {
  AppWin *w = user_data;
  (void)entry;
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c;
       c = gtk_widget_get_next_sibling(c)) {
    RowRef *r = row_ref(c);
    if (r && !r->header) {
      select_and_play(w, r->track);
      return;
    }
  }
}

/* Escape in the entry: clear the query, and with nothing left to clear hand
 * focus back to the playlist. A capture-phase controller on the entry
 * itself, so it runs before the entry's own key handling. */
static gboolean on_search_key_pressed(GtkEventControllerKey *ctl, guint keyval,
                                      guint keycode, GdkModifierType state,
                                      gpointer user_data) {
  (void)ctl; (void)keycode; (void)state;
  AppWin *w = user_data;
  if (keyval != GDK_KEY_Escape) return FALSE;
  if (gtk_entry_get_text_length(GTK_ENTRY(w->search_entry)) > 0)
    gtk_editable_set_text(GTK_EDITABLE(w->search_entry), "");
  else
    gtk_widget_grab_focus(w->playlist_box);
  return TRUE;
}

static void on_remove_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;

  /* The row the user sees highlighted is the *current* track (CSS class),
     which is not necessarily the GtkListBox selection. Remove that one; fall
     back to a real selection if there is no current track. */
  guint idx = G_MAXUINT;
  if (w->current != G_MAXUINT && w->current < g_list_length(w->tracks)) {
    idx = w->current;
  } else {
    GtkListBoxRow *sel = gtk_list_box_get_selected_row(GTK_LIST_BOX(w->playlist_box));
    RowRef *r = sel ? row_ref(GTK_WIDGET(sel)) : NULL;
    if (r && !r->header)
      idx = r->track;
  }

  if (idx == G_MAXUINT || idx >= g_list_length(w->tracks))
    return; /* nothing to remove */

  /* Remove the track from the model. */
  Track *t = g_list_nth_data(w->tracks, idx);
  if (t) {
    /* Unlink first, then release the whole Track: free_track frees the six
     * strings AND the struct. The old inline block freed the strings only
     * and leaked every removed Track (memory-audit item, RELEASE_GOALS 5).
     * Unlinking before the free keeps g_list_remove's pointer comparison
     * off freed memory. */
    w->tracks = g_list_remove(w->tracks, t);
    free_track(t);
  }

  /* Keep the current index consistent. */
  gboolean was_current = (idx == w->current);
  if (was_current) {
    seek_cancel(w);
    player_destroy(&w->player);
    if (w->current >= g_list_length(w->tracks))
      w->current = g_list_length(w->tracks) ? w->current - 1 : G_MAXUINT;
  } else if (idx < w->current) {
    w->current--;
  }

  invalidate_queue(w);
  /* Rebuild instead of removing one row: the album may have lost its last
   * track, and the rows below have shifted (this also refreshes the marks). */
  rebuild_playlist_rows(w);
  save_session(w); /* the playlist changed (RELEASE_GOALS §3) */
}

static void free_track(gpointer p) {
  Track *t = p;
  if (!t) return;
  g_free(t->path); g_free(t->title); g_free(t->artist);
  g_free(t->album); g_free(t->album_artist); g_free(t->date);
  g_free(t);
}

/* Tear the live list down: stop playback, drop the tracks and rows, reset
 * the position UI. Shared by Clear and the named-playlist flows (loading a
 * playlist or starting a new one replaces the live list the same way). */
static void clear_live_playlist(AppWin *w) {
  seek_cancel(w);
  player_destroy(&w->player);
  g_list_free_full(w->tracks, free_track);
  w->tracks = NULL;
  w->current = G_MAXUINT;
  invalidate_queue(w);
  rebuild_playlist_rows(w); /* empties the listbox, drops the album groups */
  gtk_adjustment_set_value(w->pos_adj, 0);
  gtk_label_set_text(GTK_LABEL(w->time_label), "0:00");
  gtk_label_set_text(GTK_LABEL(w->total_label), "--:--");
  update_now_playing(w);
}

static void on_clear_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  clear_live_playlist(w);
  /* An empty playlist is a session state too: saving it here means the next
   * launch restores nothing instead of the pre-clear list (RELEASE_GOALS §3).
   * While bound to a named playlist the dual-write empties that group too —
   * the playlist stays bound; adding tracks again refills it. */
  save_session(w);
}

/* ------------------------------------------------------------------ */
/* Add folder (RELEASE_GOALS §3): recursive scan of a chosen directory. */
/* ------------------------------------------------------------------ */

/* The one audio-extension list shared by the "Add files…" dialog filter and
 * the folder scan below, so both entry points agree on what counts as
 * audio. The scan matches case-insensitively; the dialog filter gets an
 * explicit lower- and upper-case pattern per extension (GtkFileFilter
 * patterns are case-sensitive). */
static const char *AUDIO_EXTS[] = {"mp3",  "ogg",  "oga",  "flac", "wav",
                                   "m4a",  "m4b",  "mka",  "opus", "aac",
                                   "aif",  "aiff", "wma",  "webm", NULL};

/* TRUE when `name` ends in one of AUDIO_EXTS (case-insensitive). */
static gboolean has_audio_extension(const char *name) {
  const char *dot = strrchr(name, '.');
  if (!dot || !dot[1]) return FALSE; /* no extension at all */
  dot++;
  for (int i = 0; AUDIO_EXTS[i]; i++)
    if (g_ascii_strcasecmp(dot, AUDIO_EXTS[i]) == 0) return TRUE;
  return FALSE;
}

/* ".mp3, .ogg, …" — the filter list as text, for the nothing-found alert. */
static char *audio_ext_list(void) {
  GString *s = g_string_new(NULL);
  for (int i = 0; AUDIO_EXTS[i]; i++) {
    if (i) g_string_append(s, ", ");
    g_string_append_printf(s, ".%s", AUDIO_EXTS[i]);
  }
  return g_string_free(s, FALSE);
}

/* Natural, digit-aware path comparison: runs of digits compare as numbers,
 * so "02 - Song.flac" precedes "10 - Song.flac" the way a file manager
 * orders them, and directory components sort before their contents. Used to
 * add a folder's tracks in filename order (RELEASE_GOALS §3 "Add folder"). */
static int natural_path_cmp(gconstpointer va, gconstpointer vb) {
  const char *a = va, *b = vb;
  while (*a && *b) {
    if (g_ascii_isdigit((unsigned char)*a) &&
        g_ascii_isdigit((unsigned char)*b)) {
      const char *a_end = a, *b_end = b;
      while (g_ascii_isdigit((unsigned char)*a_end)) a_end++;
      while (g_ascii_isdigit((unsigned char)*b_end)) b_end++;
      while (*a == '0') a++; /* leading zeros do not change the value */
      while (*b == '0') b++;
      gsize la = (gsize)(a_end - a), lb = (gsize)(b_end - b);
      if (la != lb) return la < lb ? -1 : 1; /* fewer digits = smaller */
      int c = strncmp(a, b, la);
      if (c != 0) return c;
      a = a_end;
      b = b_end;
    } else {
      gunichar ca = g_utf8_get_char(a), cb = g_utf8_get_char(b);
      if (ca != cb) {
        gunichar la = g_unichar_tolower(ca), lb = g_unichar_tolower(cb);
        if (la != lb) return la < lb ? -1 : 1;
      }
      a = g_utf8_next_char(a);
      b = g_utf8_next_char(b);
    }
  }
  if (*a) return 1;
  if (*b) return -1;
  return 0;
}

/* Recursively collect the audio files under `dir` into *paths (freshly
 * allocated strings). Sensible-filter rules (RELEASE_GOALS §3 "Add
 * folder"): hidden files and folders (dot-names) are skipped, symlinks are
 * skipped and never followed — a symlink loop cannot hang the scan — and
 * only regular files whose extension is in AUDIO_EXTS are collected.
 * Unreadable subfolders are skipped silently; the return value reports
 * whether the top-level folder itself could be read. */
static gboolean collect_audio_files(GFile *dir, GList **paths) {
  GError *err = NULL;
  GFileEnumerator *ent = g_file_enumerate_children(
      dir,
      G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, &err);
  if (!ent) {
    if (err) g_clear_error(&err);
    return FALSE;
  }
  /* iterate() returns TRUE with NULL info when exhausted, FALSE on error;
   * the info/child it hands out stay owned by the enumerator. */
  GFileInfo *info = NULL;
  GFile *child = NULL;
  while (g_file_enumerator_iterate(ent, &info, &child, NULL, &err)) {
    if (!info) break; /* exhausted */
    const char *name = g_file_info_get_name(info);
    if (!name || name[0] == '.') continue; /* hidden file or folder */
    GFileType type = g_file_info_get_file_type(info);
    if (type == G_FILE_TYPE_DIRECTORY) {
      collect_audio_files(child, paths);
    } else if (type == G_FILE_TYPE_REGULAR && has_audio_extension(name)) {
      char *p = g_file_get_path(child);
      if (p) *paths = g_list_append(*paths, p);
    }
  }
  if (err) g_clear_error(&err);
  g_object_unref(ent);
  return TRUE;
}

/* Modern GtkFileDialog (GTK 4.10+); the deprecated GtkFileChooserDialog
 * is unreliable on current GTK 4 builds. */
static void on_add_opened(GObject *obj, GAsyncResult *res, gpointer user_data) {
  AppWin *w = user_data;
  GListModel *lm = gtk_file_dialog_open_multiple_finish(
      GTK_FILE_DIALOG(obj), res, NULL);
  if (!lm) return;
  GList *paths = NULL;
  for (guint i = 0; i < g_list_model_get_n_items(lm); i++) {
    GFile *f = g_list_model_get_item(lm, i);
    if (f) {
      char *p = g_file_get_path(f);
      if (p) paths = g_list_prepend(paths, p);
    }
  }
  g_object_unref(lm);
  if (paths) add_tracks(w, g_list_reverse(paths), TRUE, TRUE);
}

static void on_add_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;

  GtkFileDialog *dlg = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dlg, "Open music files");
  gtk_file_dialog_set_accept_label(dlg, "Add");

  GtkFileFilter *filter = gtk_file_filter_new();
  gtk_file_filter_set_name(filter, "Audio files");
  /* One shared list with the folder scan (AUDIO_EXTS); patterns are
   * case-sensitive, so each extension gets a lower- and an upper-case
   * pattern. */
  for (int i = 0; AUDIO_EXTS[i]; i++) {
    gchar *pat = g_strdup_printf("*.%s", AUDIO_EXTS[i]);
    gtk_file_filter_add_pattern(filter, pat);
    g_free(pat);
    gchar *up = g_ascii_strup(AUDIO_EXTS[i], -1);
    pat = g_strdup_printf("*.%s", up);
    gtk_file_filter_add_pattern(filter, pat);
    g_free(pat);
    g_free(up);
  }
  gtk_file_dialog_set_default_filter(dlg, filter);

  gtk_file_dialog_open_multiple(dlg, GTK_WINDOW(w->window), NULL,
                                on_add_opened, w);
  g_object_unref(dlg);
}

/* Folder scan finished: enumerate, sort by filename, hand to add_tracks. */
static void on_add_folder_opened(GObject *obj, GAsyncResult *res,
                                 gpointer user_data) {
  AppWin *w = user_data;
  GError *err = NULL;
  GFile *dir = gtk_file_dialog_select_folder_finish(
      GTK_FILE_DIALOG(obj), res, &err);
  if (gap_debug())
    g_printerr("[addfolder] select-folder finish: dir=%p err=%s\n",
               (void *)dir, err ? err->message : "none");
  if (!dir) {
    if (err) {
      char *detail = g_strdup(err->message);
      g_clear_error(&err);
      show_alert_on(w->window, "Could not open folder", detail);
    }
    return; /* the user cancelled */
  }
  char *path = g_file_get_path(dir); /* for the alerts; may be NULL */
  GList *paths = NULL;
  gboolean readable = collect_audio_files(dir, &paths);
  g_object_unref(dir);
  if (gap_debug())
    g_printerr("[addfolder] path=%s readable=%d found=%u\n",
               path ? path : "(null)", readable,
               g_list_length(paths));
  if (!path) return;
  if (!readable) {
    char *detail = g_strdup_printf("Could not read the contents of\n%s", path);
    show_alert_on(w->window, "Could not scan folder", detail);
    g_free(path);
    return;
  }
  if (!paths) {
    char *list = audio_ext_list();
    char *detail = g_strdup_printf("No audio files (%s) were found under\n%s",
                                   list, path);
    g_free(list);
    show_alert_on(w->window, "Nothing to add", detail);
    g_free(path);
    return;
  }
  /* Filename order (natural, digit-aware) so a rip lands in track order. */
  paths = g_list_sort(paths, natural_path_cmp);
  add_tracks(w, paths, TRUE, TRUE); /* paths stolen by add_tracks */
  g_free(path);
}

static void on_add_folder_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  GtkFileDialog *dlg = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dlg, "Add folder");
  gtk_file_dialog_set_accept_label(dlg, "Add");
  gtk_file_dialog_select_folder(dlg, GTK_WINDOW(w->window), NULL,
                                on_add_folder_opened, w);
  g_object_unref(dlg);
}

/* Drag & drop: this GTK build delivers a GdkFileList. */
static gboolean on_drop(GtkDropTarget *target, GValue *value,
                        double x, double y, gpointer user_data) {
  (void)target; (void)x; (void)y;
  AppWin *w = user_data;

  GList *paths = NULL;
  if (G_VALUE_HOLDS_BOXED(value)) {
    GdkFileList *fl = g_value_get_boxed(value);
    GSList *files = gdk_file_list_get_files(fl);
    for (GSList *s = files; s; s = s->next) {
      GFile *f = s->data;
      char *p = g_file_get_path(f);
      if (p) paths = g_list_prepend(paths, p);
    }
    g_slist_free(files);
  } else if (G_VALUE_HOLDS(value, G_TYPE_VARIANT)) {
    /* Portable fallback: variant of array-of-file or single file.
     * A "file" variant is the tuple (oay): object-path + local-only bytes. */
    GVariant *v = g_value_get_variant(value);
    if (g_variant_is_of_type(v, G_VARIANT_TYPE("av"))) {
      for (guint i = 0; i < g_variant_n_children(v); i++) {
        GVariant *child = g_variant_get_child_value(v, i);
        if (g_variant_is_of_type(child, G_VARIANT_TYPE("(oay)"))) {
          const char *op = g_variant_get_string(child, NULL);
          if (op) {
            gchar *uri = g_strdup_printf("file%s", op);
            GFile *f = g_file_new_for_uri(uri);
            char *p = f ? g_file_get_path(f) : NULL;
            if (p) paths = g_list_prepend(paths, p);
            if (f) g_object_unref(f);
            g_free(uri);
          }
        }
      }
    } else if (g_variant_is_of_type(v, G_VARIANT_TYPE("(oay)"))) {
      const char *op = g_variant_get_string(v, NULL);
      if (op) {
        gchar *uri = g_strdup_printf("file%s", op);
        GFile *f = g_file_new_for_uri(uri);
        char *p = f ? g_file_get_path(f) : NULL;
        if (p) paths = g_list_prepend(paths, p);
        if (f) g_object_unref(f);
        g_free(uri);
      }
    }
  }

  if (paths)
    add_tracks(w, g_list_reverse(paths), TRUE, TRUE);
  return TRUE;
}

static gboolean on_key_pressed(GtkEventControllerKey *ctl, guint keyval,
                               guint keycode, GdkModifierType state, gpointer user_data) {
  (void)ctl; (void)keycode;
  AppWin *w = user_data;
  /* Keys typed into the search box belong to the entry: no single-key
   * shortcut may fire while it has focus. The entry consumes printable
   * keys before this bubble-phase controller sees them anyway; the guard
   * makes the invariant explicit and phase-independent. */
  if (w->search_entry && gtk_widget_has_focus(w->search_entry))
    return FALSE;
  switch (keyval) {
    case GDK_KEY_space: toggle_play_pause(w); return TRUE;
    case GDK_KEY_n:
    case GDK_KEY_N: advance(w, 1); return TRUE;
    case GDK_KEY_p:
    case GDK_KEY_P: advance(w, -1); return TRUE;
    case GDK_KEY_r:
    case GDK_KEY_R: cycle_repeat(w); return TRUE;
    case GDK_KEY_s:
    case GDK_KEY_S: toggle_shuffle(w); return TRUE;
    case GDK_KEY_m:
    case GDK_KEY_M: toggle_mute(w); return TRUE;
    case GDK_KEY_l:
    case GDK_KEY_L: toggle_loudnorm(w); return TRUE;
    case GDK_KEY_g:
    case GDK_KEY_G: toggle_group_by_album(w); return TRUE;
    /* Search / filter (RELEASE_GOALS §2): "/" or Ctrl+F focuses the box. */
    case GDK_KEY_slash:
      if (!(state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK))) {
        gtk_widget_grab_focus(w->search_entry);
        return TRUE;
      }
      return FALSE;
    case GDK_KEY_f:
      if (state & GDK_CONTROL_MASK) {
        gtk_widget_grab_focus(w->search_entry);
        return TRUE;
      }
      return FALSE;
    case GDK_KEY_Escape:
      /* Escape anywhere cancels an active filter. While the entry itself
       * has focus its capture-phase controller clears the query first and
       * never lets the key reach here. */
      if (w->filter && w->filter[0]) {
        gtk_editable_set_text(GTK_EDITABLE(w->search_entry), "");
        return TRUE;
      }
      return FALSE;
    /* Move tracks (RELEASE_GOALS §3): Ctrl+Shift+Up/Down moves the selected
     * track one visible slot up or down (see move_selected_track()). */
    case GDK_KEY_Up:
    case GDK_KEY_Down:
      if ((state & GDK_CONTROL_MASK) && (state & GDK_SHIFT_MASK) &&
          !(state & (GDK_ALT_MASK | GDK_SUPER_MASK))) {
        move_selected_track(w, keyval == GDK_KEY_Down);
        return TRUE;
      }
      return FALSE; /* plain arrows: the list box navigates rows */
    default: return FALSE;
  }
}

static void on_volume_changed(GtkRange *range, gpointer user_data) {
  AppWin *w = user_data;
  if (w->player.volume)
    g_object_set(w->player.volume, "volume", gtk_range_get_value(range), NULL);
  /* Moving the slider while muted unmutes, and the new slider value becomes
   * the remembered level (RELEASE_GOALS §1 slider-while-muted semantics):
   * what the slider shows is always what unmute restores. */
  if (w->muted) {
    w->muted = FALSE;
    if (w->player.volume)
      g_object_set(w->player.volume, "mute", FALSE, NULL);
  }
  update_mute_button(w);
  mpris_sync(w); /* Volume push */
}

/* ------------------------------------------------------------------ */
/* CSS                                                                 */
/* ------------------------------------------------------------------ */

static void apply_css(void) {
  GtkCssProvider *provider = gtk_css_provider_new();
  char exe[PATH_MAX] = {0};
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  GList *candidates = NULL;
  if (n > 0) {
    exe[n] = 0;
    char *slash = strrchr(exe, '/');
    if (slash) *slash = 0;
    candidates = g_list_prepend(candidates, g_strdup_printf("%s/ui.css", exe));
  }
  candidates = g_list_prepend(candidates, g_strdup("ui.css"));
  candidates = g_list_prepend(candidates, g_strdup("../ui.css"));

  for (GList *l = candidates; l; l = l->next) {
    if (g_file_test(l->data, G_FILE_TEST_EXISTS)) {
      gtk_css_provider_load_from_path(provider, l->data);
      break;
    }
  }
  g_list_free_full(candidates, g_free);

  gtk_style_context_add_provider_for_display(
      gdk_display_get_default(), GTK_STYLE_PROVIDER(provider),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(provider);
}

/* ------------------------------------------------------------------ */
/* Build the window                                                    */
/* ------------------------------------------------------------------ */

static gboolean on_window_close_request(GtkWidget *win, gpointer user_data);

static void on_prev_clicked(GtkButton *b, gpointer u) { (void)b; advance(u, -1); }
static void on_play_clicked(GtkButton *b, gpointer u) { (void)b; toggle_play_pause(u); }
static void on_next_clicked(GtkButton *b, gpointer u) { (void)b; advance(u, 1); }

/* Remembered position, applied once shortly after map (X11 only; see the
 * geometry helpers above). Reparenting WMs apply a one-shot gravity
 * adjustment to client-side moves (xfwm4 does, manual drags included), so
 * the restored window can sit a few pixels off the saved spot; the drift
 * guard in settings_save() keeps that offset from accumulating across
 * restarts by preserving the saved intent unless the user moves the window. */
static gboolean apply_saved_position(gpointer user_data) {
  AppWin *w = user_data;
  if (w->window && (w->saved_x || w->saved_y))
    x11_window_move_to(w->window, w->saved_x, w->saved_y);
  return G_SOURCE_REMOVE;
}

/* ~1.2s after map, note where the window actually sits: settings_save()
 * compares against this to tell "user moved it" from "WM gravity offset". */
static gboolean record_resting_position(gpointer user_data) {
  AppWin *w = user_data;
  if (!w->window) return G_SOURCE_REMOVE;
  int cx, cy;
  if (x11_window_position(w->window, &cx, &cy)) {
    w->rest_x = cx;
    w->rest_y = cy;
    w->rest_set = TRUE;
  }
  return G_SOURCE_REMOVE;
}

static void on_window_map(GtkWidget *win, gpointer user_data) {
  AppWin *w = user_data;
  if (w->saved_x || w->saved_y)
    g_timeout_add(200, apply_saved_position, w);
  g_timeout_add(1200, record_resting_position, w);
}

static void build_window(AppWin *w) {
  w->window = gtk_application_window_new(w->app);
  g_signal_connect(w->window, "close-request", G_CALLBACK(on_window_close_request), w);
  gtk_window_set_title(GTK_WINDOW(w->window), "Cascara");
  /* Window geometry (RELEASE_GOALS §2): the remembered size wins when sane,
   * otherwise the stock 820x560; the remembered position lands on map. */
  int dw = w->saved_w, dh = w->saved_h;
  if (dw < 400 || dh < 300) { dw = 820; dh = 560; }
  gtk_window_set_default_size(GTK_WINDOW(w->window), dw, dh);
  g_signal_connect(w->window, "map", G_CALLBACK(on_window_map), w);

  /* App icon (RELEASE_GOALS §2): the PNG set ships as a GResource; adding its
   * path to the default icon theme makes the name resolve from the binary. */
  gtk_icon_theme_add_resource_path(gtk_icon_theme_get_for_display(
      gtk_widget_get_display(w->window)), "/org/cascara/icons");
  gtk_window_set_icon_name(GTK_WINDOW(w->window), "cascara");

  /* Now playing: cover tile beside the title/artist labels (RELEASE_GOALS
   * §2). The tile shows the embedded artwork, or the initial-letter fallback. */
  w->cover_area = gtk_drawing_area_new();
  gtk_widget_set_size_request(w->cover_area, COVER_SIZE, COVER_SIZE);
  gtk_widget_set_valign(w->cover_area, GTK_ALIGN_CENTER);
  gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(w->cover_area),
                                 on_cover_draw, w, NULL);

  w->title_label = gtk_label_new("No track loaded");
  gtk_widget_add_css_class(w->title_label, "song-title");
  gtk_widget_set_halign(w->title_label, GTK_ALIGN_CENTER);

  w->artist_label = gtk_label_new("");
  gtk_widget_add_css_class(w->artist_label, "song-artist");
  gtk_widget_set_halign(w->artist_label, GTK_ALIGN_CENTER);

  GtkWidget *label_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_valign(label_col, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(label_col), w->title_label);
  gtk_box_append(GTK_BOX(label_col), w->artist_label);

  GtkWidget *now_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
  gtk_widget_set_halign(now_row, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(now_row), w->cover_area);
  gtk_box_append(GTK_BOX(now_row), label_col);

  /* Seek bar */
  w->pos_adj = GTK_ADJUSTMENT(gtk_adjustment_new(0, 0, 1, 0.5, 5, 0));
  w->seekbar = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 0.5);
  gtk_range_set_adjustment(GTK_RANGE(w->seekbar), w->pos_adj);
  gtk_scale_set_draw_value(GTK_SCALE(w->seekbar), FALSE);
  gtk_widget_set_hexpand(w->seekbar, TRUE);
  g_signal_connect(w->pos_adj, "value-changed", G_CALLBACK(on_seek_changed), w);

  w->time_label = gtk_label_new("0:00");
  gtk_widget_add_css_class(w->time_label, "time-label");
  w->total_label = gtk_label_new("--:--");
  gtk_widget_add_css_class(w->total_label, "time-label");

  GtkWidget *seek_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append(GTK_BOX(seek_box), w->time_label);
  gtk_box_append(GTK_BOX(seek_box), w->seekbar);
  gtk_box_append(GTK_BOX(seek_box), w->total_label);

  /* Volume (level persists in settings.ini; 0.7 is the built-in default) */
  w->volume_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 0.01);
  gtk_adjustment_set_value(gtk_range_get_adjustment(GTK_RANGE(w->volume_scale)), w->volume);
  gtk_widget_set_size_request(w->volume_scale, 140, -1);
  g_signal_connect(w->volume_scale, "value-changed", G_CALLBACK(on_volume_changed), w);

  /* Transport */
  GtkWidget *prev_btn = gtk_button_new();
  gtk_button_set_icon_name(GTK_BUTTON(prev_btn), "media-skip-backward-symbolic");
  gtk_widget_add_css_class(prev_btn, "transport");
  gtk_widget_set_tooltip_text(prev_btn, "Previous (P)");
  g_signal_connect(prev_btn, "clicked", G_CALLBACK(on_prev_clicked), w);

  w->play_icon = gtk_image_new_from_icon_name("media-playback-start-symbolic");
  w->play_button = gtk_button_new();
  gtk_button_set_child(GTK_BUTTON(w->play_button), w->play_icon);
  gtk_widget_add_css_class(w->play_button, "play-button");
  gtk_widget_set_tooltip_text(w->play_button, "Play / Pause (Space)");
  g_signal_connect(w->play_button, "clicked", G_CALLBACK(on_play_clicked), w);

  GtkWidget *next_btn = gtk_button_new();
  gtk_button_set_icon_name(GTK_BUTTON(next_btn), "media-skip-forward-symbolic");
  gtk_widget_add_css_class(next_btn, "transport");
  gtk_widget_set_tooltip_text(next_btn, "Next (N)");
  g_signal_connect(next_btn, "clicked", G_CALLBACK(on_next_clicked), w);

  /* Repeat cycles off -> all -> one; the image is blank while off. */
  w->repeat_icon = gtk_image_new_from_icon_name(NULL);
  w->repeat_button = gtk_button_new();
  gtk_button_set_child(GTK_BUTTON(w->repeat_button), w->repeat_icon);
  gtk_widget_add_css_class(w->repeat_button, "transport");
  g_signal_connect(w->repeat_button, "clicked", G_CALLBACK(on_repeat_clicked), w);

  /* Shuffle is a plain on/off toggle with an active state. */
  w->shuffle_icon = gtk_image_new_from_icon_name("media-playlist-shuffle-symbolic");
  w->shuffle_button = gtk_button_new();
  gtk_button_set_child(GTK_BUTTON(w->shuffle_button), w->shuffle_icon);
  gtk_widget_add_css_class(w->shuffle_button, "transport");
  g_signal_connect(w->shuffle_button, "clicked", G_CALLBACK(on_shuffle_clicked), w);

  /* Mute: plain button + icon swapped on state change (repeat/shuffle
   * pattern), directly next to the volume slider. */
  w->mute_icon = gtk_image_new_from_icon_name("audio-volume-high-symbolic");
  w->mute_button = gtk_button_new();
  gtk_button_set_child(GTK_BUTTON(w->mute_button), w->mute_icon);
  gtk_widget_add_css_class(w->mute_button, "transport");
  g_signal_connect(w->mute_button, "clicked", G_CALLBACK(on_mute_clicked), w);

  /* Loudness normalization (RELEASE_GOALS §1): on/off toggle with the
   * shuffle mode-active pattern; disabled when the rgvolume plugin is not
   * installed (startup guard). */
  w->loudnorm_button = gtk_button_new_with_label("Norm");
  gtk_widget_add_css_class(w->loudnorm_button, "transport");
  gtk_widget_set_sensitive(w->loudnorm_button, rgvolume_available);
  gtk_widget_set_tooltip_text(w->loudnorm_button, "Loudness normalization (L)");
  g_signal_connect(w->loudnorm_button, "clicked", G_CALLBACK(on_loudnorm_clicked), w);

  GtkWidget *transport = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_halign(transport, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(transport), prev_btn);
  gtk_box_append(GTK_BOX(transport), w->play_button);
  gtk_box_append(GTK_BOX(transport), next_btn);

  GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
  gtk_widget_set_halign(controls, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(controls), transport);
  gtk_box_append(GTK_BOX(controls), w->repeat_button);
  gtk_box_append(GTK_BOX(controls), w->shuffle_button);
  gtk_box_append(GTK_BOX(controls), w->loudnorm_button);
  gtk_box_append(GTK_BOX(controls), w->volume_scale);
  gtk_box_append(GTK_BOX(controls), w->mute_button);

  update_mode_buttons(w);
  update_mute_button(w);
  update_loudnorm_button(w);
  /* update_group_button() is *not* called here: the group button and the
   * playlist header label it writes to are created further down, and calling
   * it on the half-built window would assert on NULL widgets (and leave the
   * toolbar showing "off" while a persisted grouping is on). It is called
   * once the toolbar exists, below. */

  /* Playlist */
  w->playlist_box = gtk_list_box_new();
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(w->playlist_box), GTK_SELECTION_SINGLE);
  g_signal_connect(w->playlist_box, "row-selected", G_CALLBACK(on_row_selected), w);
  g_signal_connect(w->playlist_box, "row-activated", G_CALLBACK(on_row_activated), w);

  /* Drag-to-reorder (RELEASE_GOALS §3 "Move tracks"): the list box accepts
   * the string payloads from the row drag sources (see the drag-to-reorder
   * section). A different content type from the window's file-drop target
   * below, so file drags and track drags never collide on one drop. */
  GtkDropTarget *reorder_dt =
      gtk_drop_target_new(G_TYPE_STRING, GDK_ACTION_MOVE);
  g_signal_connect(reorder_dt, "enter", G_CALLBACK(on_reorder_motion), w);
  g_signal_connect(reorder_dt, "motion", G_CALLBACK(on_reorder_motion), w);
  g_signal_connect(reorder_dt, "leave", G_CALLBACK(on_reorder_leave), w);
  g_signal_connect(reorder_dt, "drop", G_CALLBACK(on_reorder_drop), w);
  gtk_widget_add_controller(w->playlist_box, GTK_EVENT_CONTROLLER(reorder_dt));

  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), w->playlist_box);

  w->playlist_header_label = gtk_label_new("Playlist");
  gtk_widget_set_halign(w->playlist_header_label, GTK_ALIGN_START);
  gtk_widget_set_hexpand(w->playlist_header_label, TRUE);
  gtk_label_set_ellipsize(GTK_LABEL(w->playlist_header_label),
                          PANGO_ELLIPSIZE_END);
  gtk_widget_add_css_class(w->playlist_header_label, "playlist-header");

  /* Named playlists (RELEASE_GOALS §3 "Named playlists"): the "Playlists"
   * picker on the header row. The popover's content is rebuilt by
   * refresh_playlist_menu() — one button per saved playlist plus the
   * save/rename/delete/new actions. */
  w->playlist_menu_button = gtk_button_new_with_label("Playlists");
  gtk_widget_set_tooltip_text(w->playlist_menu_button,
                              "Saved playlists: load, save, rename, delete");
  gtk_widget_set_valign(w->playlist_menu_button, GTK_ALIGN_CENTER);
  /* The picker is a small transient dialog window, not a popover: a popover
   * anchored mid-window is height-capped to the space below the anchor (measured
   * ~220px here), and the scrolled list — the only shrinkable child — collapses
   * to a sliver with its rows clipped. A dialog window sizes to its content
   * with no space cap. */
  w->playlist_popover = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(w->playlist_popover), "Playlists");
  gtk_window_set_resizable(GTK_WINDOW(w->playlist_popover), FALSE);
  gtk_window_set_transient_for(GTK_WINDOW(w->playlist_popover),
                               GTK_WINDOW(w->window));
  gtk_window_set_modal(GTK_WINDOW(w->playlist_popover), TRUE);
  g_signal_connect(w->playlist_popover, "close-request",
                   G_CALLBACK(on_playlist_dialog_close_request), NULL);
  g_signal_connect(w->playlist_menu_button, "clicked",
                   G_CALLBACK(on_playlist_picker_clicked), w);

  GtkWidget *header_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(header_row, GTK_ALIGN_FILL);
  gtk_box_append(GTK_BOX(header_row), w->playlist_header_label);
  gtk_box_append(GTK_BOX(header_row), w->playlist_menu_button);

  /* Search / filter (RELEASE_GOALS §2): a live filter on its own row above
   * the playlist. The entry's secondary icon doubles as the clear button;
   * a capture-phase key controller on the entry lets Escape clear the
   * query (and then leave the box) before the entry sees the key. */
  w->search_entry = gtk_entry_new();
  gtk_widget_set_hexpand(w->search_entry, TRUE);
  gtk_entry_set_placeholder_text(GTK_ENTRY(w->search_entry),
                                 "Search title, artist, album\342\200\246"); /* … */
  gtk_entry_set_icon_from_icon_name(GTK_ENTRY(w->search_entry),
                                    GTK_ENTRY_ICON_PRIMARY, "edit-find-symbolic");
  gtk_entry_set_icon_from_icon_name(GTK_ENTRY(w->search_entry),
                                    GTK_ENTRY_ICON_SECONDARY, "edit-clear-symbolic");
  gtk_entry_set_icon_activatable(GTK_ENTRY(w->search_entry),
                                 GTK_ENTRY_ICON_SECONDARY, TRUE);
  gtk_entry_set_icon_tooltip_text(GTK_ENTRY(w->search_entry),
                                  GTK_ENTRY_ICON_SECONDARY, "Clear filter");
  gtk_widget_set_tooltip_text(w->search_entry,
                              "Filter the playlist (/ or Ctrl+F, Esc clears)");
  g_signal_connect(w->search_entry, "changed", G_CALLBACK(on_search_changed), w);
  g_signal_connect(w->search_entry, "icon-press",
                   G_CALLBACK(on_search_icon_press), w);
  g_signal_connect(w->search_entry, "activate", G_CALLBACK(on_search_activate), w);
  GtkEventController *search_keys = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(search_keys, GTK_PHASE_CAPTURE);
  g_signal_connect(search_keys, "key-pressed", G_CALLBACK(on_search_key_pressed), w);
  gtk_widget_add_controller(w->search_entry, search_keys);

  w->search_count_label = gtk_label_new("");
  gtk_widget_add_css_class(w->search_count_label, "search-count");
  gtk_widget_set_valign(w->search_count_label, GTK_ALIGN_CENTER);

  GtkWidget *search_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_box_append(GTK_BOX(search_row), w->search_entry);
  gtk_box_append(GTK_BOX(search_row), w->search_count_label);

  /* Column header bar (RELEASE_GOALS §2 "Column headers + sortable
   * playlist"): one flat, clickable button per sortable column, fixed above
   * the list — the overlay scrollbar floats over the rows instead of taking
   * layout space, so the header stays aligned with them. Same margins and
   * same fixed column widths as the rows (no horizontal button padding, see
   * ui.css) keep header and columns in line; the title column expands like
   * the row titles do. Click sorts ascending, again descending, a third
   * click clears; the active column shows an arrow and the accent colour. */
  GtkWidget *col_headers = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_set_halign(col_headers, GTK_ALIGN_FILL);
  gtk_widget_set_margin_start(col_headers, 12);
  gtk_widget_set_margin_end(col_headers, 12);
  gtk_widget_add_css_class(col_headers, "column-headers");
  static const SortColumn header_cols[] = {SORT_TITLE, SORT_ARTIST,
                                           SORT_ALBUM, SORT_LENGTH};
  for (int h = 0; h < 4; h++) {
    SortColumn col = header_cols[h];
    GtkWidget *btn = gtk_button_new();
    gtk_widget_add_css_class(btn, "column-header");
    gtk_widget_set_halign(btn, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(btn, col == SORT_TITLE);
    char *tip = g_strdup_printf("Sort by %s — click: ascending, "
                                "descending, off", sort_column_name(col));
    gtk_widget_set_tooltip_text(btn, tip);
    g_free(tip);
    GtkWidget *lbl = gtk_label_new(sort_column_name(col));
    gtk_label_set_xalign(GTK_LABEL(lbl), col == SORT_LENGTH ? 1.0 : 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
    if (col == SORT_TITLE) {
      gtk_widget_set_hexpand(lbl, TRUE);
    } else if (col == SORT_ARTIST) {
      gtk_label_set_width_chars(GTK_LABEL(lbl), ARTIST_COLUMN_CHARS);
      gtk_label_set_max_width_chars(GTK_LABEL(lbl), ARTIST_COLUMN_CHARS);
    } else if (col == SORT_ALBUM) {
      gtk_label_set_width_chars(GTK_LABEL(lbl), ALBUM_COLUMN_CHARS);
      gtk_label_set_max_width_chars(GTK_LABEL(lbl), ALBUM_COLUMN_CHARS);
    } else {
      gtk_label_set_width_chars(GTK_LABEL(lbl), DURATION_COLUMN_CHARS);
    }
    gtk_button_set_child(GTK_BUTTON(btn), lbl);
    g_signal_connect(btn, "clicked", G_CALLBACK(on_sort_clicked), w);
    w->sort_header_button[col] = btn;
    w->sort_header_label[col] = lbl;
    gtk_box_append(GTK_BOX(col_headers), btn);
  }
  update_sort_headers(w);

  GtkWidget *add_btn = gtk_button_new_with_label("Add files\342\200\246"); /* … */
  g_signal_connect(add_btn, "clicked", G_CALLBACK(on_add_clicked), w);
  /* Add folder (RELEASE_GOALS §3): recursive scan of a whole directory. */
  GtkWidget *add_folder_btn =
      gtk_button_new_with_label("Add folder\342\200\246"); /* … */
  gtk_widget_set_tooltip_text(add_folder_btn,
                              "Recursively add a folder's audio files, "
                              "sorted by filename");
  g_signal_connect(add_folder_btn, "clicked",
                   G_CALLBACK(on_add_folder_clicked), w);
  GtkWidget *remove_btn = gtk_button_new_with_label("Remove");
  g_signal_connect(remove_btn, "clicked", G_CALLBACK(on_remove_clicked), w);
  GtkWidget *clear_btn = gtk_button_new_with_label("Clear");
  g_signal_connect(clear_btn, "clicked", G_CALLBACK(on_clear_clicked), w);

  /* Album grouping is a view option rather than a list action, so a spacer
   * pushes it to the right edge of the toolbar. */
  w->group_button = gtk_button_new_with_label("Group by album");
  gtk_widget_add_css_class(w->group_button, "transport");
  g_signal_connect(w->group_button, "clicked", G_CALLBACK(on_group_clicked), w);

  GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand(spacer, TRUE);

  GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append(GTK_BOX(toolbar), add_btn);
  gtk_box_append(GTK_BOX(toolbar), add_folder_btn);
  gtk_box_append(GTK_BOX(toolbar), remove_btn);
  gtk_box_append(GTK_BOX(toolbar), clear_btn);
  gtk_box_append(GTK_BOX(toolbar), spacer);
  gtk_box_append(GTK_BOX(toolbar), w->group_button);

  /* Now that both widgets exist, sync the toggle to the persisted state. */
  update_group_button(w);

  /* Assemble */
  GtkWidget *main_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_margin_top(main_box, 16);
  gtk_widget_set_margin_bottom(main_box, 16);
  gtk_widget_set_margin_start(main_box, 20);
  gtk_widget_set_margin_end(main_box, 20);

  gtk_box_append(GTK_BOX(main_box), now_row);
  gtk_box_append(GTK_BOX(main_box), seek_box);
  gtk_box_append(GTK_BOX(main_box), controls);
  gtk_box_append(GTK_BOX(main_box), toolbar);
  gtk_box_append(GTK_BOX(main_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
  gtk_box_append(GTK_BOX(main_box), header_row);
  gtk_box_append(GTK_BOX(main_box), search_row);
  gtk_box_append(GTK_BOX(main_box), col_headers);
  gtk_box_append(GTK_BOX(main_box), scroll);

  /* Error toast (RELEASE_GOALS section 5, "Error surfacing"): the main box
   * lives inside an overlay so the revealer can pin itself to the bottom
   * without displacing anything. */
  GtkOverlay *overlay = GTK_OVERLAY(gtk_overlay_new());
  gtk_overlay_set_child(overlay, main_box);
  w->toast_revealer = gtk_revealer_new();
  gtk_revealer_set_transition_duration(GTK_REVEALER(w->toast_revealer), 180);
  w->toast_label = gtk_label_new(NULL);
  gtk_widget_add_css_class(w->toast_label, "toast");
  gtk_label_set_wrap(GTK_LABEL(w->toast_label), TRUE);
  gtk_widget_set_size_request(w->toast_label, 480, -1);
  gtk_revealer_set_child(GTK_REVEALER(w->toast_revealer), w->toast_label);
  gtk_widget_set_halign(w->toast_revealer, GTK_ALIGN_CENTER);
  gtk_widget_set_valign(w->toast_revealer, GTK_ALIGN_END);
  gtk_widget_set_margin_bottom(w->toast_revealer, 28);
  gtk_overlay_add_overlay(overlay, w->toast_revealer);
  gtk_window_set_child(GTK_WINDOW(w->window), GTK_WIDGET(overlay));

  /* Drag & drop */
  GType file_list_type = g_type_from_name("GdkFileList");
  if (file_list_type == G_TYPE_INVALID)
    file_list_type = GDK_TYPE_FILE_LIST;
  GtkDropTarget *dt = gtk_drop_target_new(file_list_type, GDK_ACTION_COPY);
  g_signal_connect(dt, "drop", G_CALLBACK(on_drop), w);
  gtk_widget_add_controller(main_box, GTK_EVENT_CONTROLLER(dt));

  /* Keyboard */
  GtkEventController *keys = gtk_event_controller_key_new();
  g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), w);
  gtk_widget_add_controller(w->window, keys);

  apply_css();

  w->tick_id = g_timeout_add(250, on_tick, w);
  update_now_playing(w);
}

/* ------------------------------------------------------------------ */
/* App                                                                 */
/* ------------------------------------------------------------------ */

static gboolean on_window_close_request(GtkWidget *win, gpointer user_data) {
  (void)win;
  AppWin *w = user_data;
  /* The session's primary save trigger (RELEASE_GOALS §3): paths, order,
   * current track and live position all survive the close. */
  if (gap_debug()) g_printerr("[session] close-request: saving session\n");
  /* Stop the UI tick BEFORE the window goes: a tick firing after destroy
   * touched freed row/label widgets (Gtk-CRITICAL gtk_label_set_text on a
   * dead label, and on WM-less displays a fatal BadDrawable during
   * teardown). Memory-audit item, RELEASE_GOALS 5. */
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

static void mpris_sync(AppWin *w) {
  if (w->mpris)
    mpris_notify(w->mpris);
}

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
}

static gboolean mpris_shuffle_get(void *u) { return ((AppWin *)u)->shuffle; }

static const char *mpris_loop_get(void *u) {
  switch (((AppWin *)u)->repeat_mode) {
    case REPEAT_ALL: return "Playlist";
    case REPEAT_ONE: return "Track";
    default: return "None";
  }
}

/* The slider is the live source of truth (w->volume is only the persisted
 * fallback), so Volume reads and writes the widget like every other path. */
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

static void on_activate(GtkApplication *app, gpointer user_data) {
  AppWin *w = user_data;
  if (w->window) {
    /* A second launch with no files (RELEASE_GOALS §4 single-instance):
     * the window already exists — raise it instead of building another. */
    gtk_window_present(GTK_WINDOW(w->window));
    return;
  }
  build_window(w);
  gtk_window_present(GTK_WINDOW(w->window));
  /* Auto-restore the saved session (RELEASE_GOALS §3). A launch that
   * carried file arguments never gets here: GApplication routes those
   * through the ::open signal instead of ::activate (see on_open). */
  restore_session(w);
  /* Named playlists: validate the persisted binding, sync header/picker. */
  init_named_playlists(w);

  /* MPRIS 2 export (RELEASE_GOALS §4): own the bus name now that the window
   * exists (Raise/Quit need it). A NULL handle just means MPRIS is off. */
  w->mpris = mpris_new(&mpris_hooks, w);
}

/* ------------------------------------------------------------------ */
/* Single-instance file opening (RELEASE_GOALS §4)                     */
/* ------------------------------------------------------------------ */
/* With the real org.cascara.Player ID and G_APPLICATION_HANDLES_OPEN,
 * `cascara song.mp3` — typed in a shell, or chosen as "Open with …" from a
 * file manager (cascara.desktop passes %F) — reaches an already-running
 * instance through the ::open signal instead of being dropped. GApplication
 * hands us one GFile per non-option argument: plain paths and file:// URIs
 * alike, resolved to absolute paths. It does not check that anything
 * exists, so anything that is not a regular local file is ignored here —
 * the same filter the old pre-run collector applied.
 *
 * A first launch with files lands here rather than in ::activate (which
 * only fires for file-less launches), so the window is built here with the
 * same "explicit files win over the session" semantics the old
 * pending_paths branch had — including detaching the bound named playlist,
 * so this partial list can never overwrite it when the session is saved on
 * close. A launch whose arguments are all unusable falls back to a plain
 * session restore, exactly as before. */

static char *open_file_path(GFile *file) {
  /* g_file_get_path() only hands back local filesystem paths: NULL for
   * anything non-local (http:, mms:, …), which we drop. */
  char *p = g_file_get_path(file);
  if (p && g_file_test(p, G_FILE_TEST_IS_REGULAR))
    return p;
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
    GList *paths = open_collect(files, n_files);
    if (paths) {
      /* Explicit files win over the session restore (RELEASE_GOALS §3):
       * `cascara song.mp3` opens that song, not the previous session — and
       * closing afterwards saves this playlist as the new session. Detach
       * from any bound named playlist first: the command-line list replaces
       * the session, and a binding would let it overwrite the bound playlist
       * with this partial list. */
      if (w->playlist_name) {
        g_free(w->playlist_name);
        w->playlist_name = NULL;
        settings_save(w);
      }
      add_tracks(w, paths, TRUE, TRUE); /* steals `paths` */
    } else {
      /* Nothing usable on the command line: behave like a plain launch. */
      restore_session(w);
    }
    init_named_playlists(w);
    w->mpris = mpris_new(&mpris_hooks, w);
    gtk_window_present(GTK_WINDOW(w->window));
    return;
  }

  /* Already running: the files join the current playlist and the window is
   * raised so the user sees the result. This is a plain add — no detach, no
   * session juggling; the bound playlist (if any) picks the tracks up on the
   * next save, exactly like the in-app Add buttons. */
  GList *paths = open_collect(files, n_files);
  if (paths)
    add_tracks(w, paths, TRUE, TRUE); /* steals `paths` */
  gtk_window_present(GTK_WINDOW(w->window));
}

/* ------------------------------------------------------------------ */
/* Media keys                                                          */
/* ------------------------------------------------------------------ */
/* Play/Pause/Next/Prev are exposed as GApplication actions on the app.
 * action group (the "app." prefix — media control is app-wide, not
 * per-window) and bound to the XF86 Audio* keyvals with
 * gtk_application_set_accels_for_action. The accelerators fire when a
 * Cascara window has keyboard focus (X11 delivers the keys straight to
 * the focused window). Out-of-window control on Wayland — where the shell
 * intercepts the media keys and routes them to the active MPRIS player —
 * is provided by the §4 D-Bus layer, which reuses these same actions.
 *
 * The media keys are deliberately NOT also handled in on_key_pressed: a
 * focused window would otherwise process one keypress twice (accelerator
 * + controller). Space/N/P/R/S stay in on_key_pressed; Audio* live here. */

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

/* Runs once when the app registers on the bus, before the first activate.
 * g_action_map_add_action takes ownership of each action, so we drop our
 * local reference right after adding it. */
static void on_startup(GApplication *app, gpointer user_data) {
  AppWin *w = user_data;
  GSimpleAction *a;

  /* Keep the app alive while the window is up (RELEASE_GOALS §4). The hold
   * belongs here, not in main(): ::startup fires on the primary instance
   * only, so a secondary instance reaches the end of g_application_run with
   * a zero use count and returns immediately after forwarding its command
   * line — `cascara song.mp3` gives the shell prompt back instead of
   * hanging. */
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

  /* Bare names are accepted by gtk_accelerator_parse (verified: AudioPlay ->
   * 0x1008ff14, etc.), so no numeric/modifier-prefixed spelling is needed. */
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
  gst_init(&argc, &argv);

  AppWin *w = g_new0(AppWin, 1);
  w->current = G_MAXUINT;
  w->player.state = PL_STOPPED;
  w->repeat_mode = REPEAT_OFF;
  w->shuffle = FALSE;
  w->volume = 0.7; /* built-in default; settings_load may override */
  w->queue_dirty = TRUE;
  w->resume_pos = -1.0; /* no session resume until restore_session sets one */

  settings_load(w); /* repeat/shuffle modes + volume persist across launches */

  /* Loudness normalization availability guard (RELEASE_GOALS §1): rgvolume
   * ships in gst-plugins-good, but plugin presence varies with distro
   * packaging — if it is missing, drop the persisted setting and disable the
   * toggle rather than failing every pipeline build. */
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

  /* Run with the real command line: GApplication parses it and routes file
   * arguments through the ::open signal — to this instance on a first
   * launch, or to an already-running primary instance. The primary-instance
   * hold lives in on_startup (a secondary must not hold, or run() would sit
   * in the main loop instead of returning after the handoff). */
  int status = g_application_run(G_APPLICATION(w->app), argc, argv);

  /* Final session save for exits that never reached the window's
   * close-request (SIGTERM/SIGINT via GApplication's default handlers).
   * Player and tracks are still alive here, so the position can still be
   * queried; the normal close path already saved, making this a cheap
   * idempotent second write. Skipped when this process never activated a
   * window — e.g. it ran as the remote half of a D-Bus single-instance
   * handoff, where an empty save would clobber the primary's session. */
  if (w->window)
    save_session(w);

  mpris_unref(w->mpris); /* drop the bus name before the window dies */
  w->mpris = NULL;
  player_destroy(&w->player);
  if (w->tick_id) g_source_remove(w->tick_id);
  g_free(w->queue);
  g_list_free_full(w->tracks, free_track);
  w->tracks = NULL;
  g_clear_object(&w->cover_pixbuf);
  g_free(w->cover_for_path);
  g_free(w->filter);
  g_free(w->playlist_name);
  g_clear_object(&w->app);
  g_free(w);
  return status;
}
