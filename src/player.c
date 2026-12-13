// Cascara — a feature-rich GTK4 music player for Linux.
//
// UI:      GTK 4 (C)
// Audio:   GStreamer pipeline "filesrc ! decodebin ! audioconvert ! [rgain !][rgvolume !] volume ! autoaudiosink"
//          (rgain = ReplayGain tag gain baked into a volume element, 0.2.0 §2;
//          rgvolume = optional per-track loudness normalization, §1)
// Tags:    built-in ID3v2 / Vorbis-comment readers + FLAC/WAV duration (metadata.cpp, C++)

#include <gtk/gtk.h>
#include <glib.h>
#include <gio/gio.h>
#include <gst/gst.h>
#include "i18n.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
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

#include "cascara.h"

static int gap_debug_on = -1; /* -1 = not yet read */

gboolean gap_debug(void) {
  if (gap_debug_on < 0)
    gap_debug_on = (g_getenv("CASCARA_GAP_DEBUG") && g_getenv("CASCARA_GAP_DEBUG")[0] &&
                    g_strcmp0(g_getenv("CASCARA_GAP_DEBUG"), "0") != 0) ? 1 : 0;
  return gap_debug_on;
}


/* Playback engine (GStreamer)                                         */
/* ------------------------------------------------------------------ */
 AudioTrace trace_cur; /* buffers of the currently attached pipeline */
/* Start pre-rolling the next track when this much time (s) remains. */
 gboolean rgvolume_available = FALSE;
/* ------------------------------------------------------------------ */
/* Player glue                                                         */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Gapless prewarm (RELEASE_GOALS §1)                                 */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Seek accuracy feedback (RELEASE_GOALS §1)                           */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Repeat / shuffle modes                                              */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */


void trace_reset(AudioTrace *t) {
  atomic_store(&t->first_us, -1);
  atomic_store(&t->last_end_us, -1);
  /* Drop any pending play-count note (RELEASE_GOALS 0.4.0 §3): it belongs
   * to the pipeline being detached. A track that never became audible is
   * never counted. */
  g_free(t->note_path);
  t->note_path = NULL;
}

gboolean on_buf_trace(GstPad *pad, GstPadProbeInfo *info, gpointer u) {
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

GstElement *build_playback_pipeline(const char *path, gboolean loudnorm,
                                    double rg_gain_db) {
  /* RELEASE_GOALS 0.2.0 §2: with a ReplayGain tag on the track the gain is
   * baked into a dedicated volume element here — exact, dependency-free, and
   * the peak-clipping guard already ran in the tag reader (metadata.cpp).
   * Without one, the optional per-track rgvolume element rides along when
   * loudness normalization is on (0.1.0 §1), so album-gain fallback keeps
   * working for files that carry no tags of their own. */
  gboolean tag_gain = loudnorm && rg_gain_db != 0.0;
  GError *err = NULL;
  GstElement *pipe = gst_parse_launch(
      tag_gain
          ? "filesrc name=src ! decodebin ! audioconvert ! volume name=rgain"
            " ! volume name=vol ! autoaudiosink"
          : loudnorm
              ? "filesrc name=src ! decodebin ! audioconvert !"
                " rgvolume name=lnorm ! volume name=vol ! autoaudiosink"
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
  if (tag_gain) {
    GstElement *rg = gst_bin_get_by_name(GST_BIN(pipe), "rgain");
    g_object_set(rg, "volume", pow(10.0, rg_gain_db / 20.0), NULL);
    g_object_unref(rg);
    if (gap_debug())
      g_printerr("[gap] pipeline built with ReplayGain tag gain %.2f dB\n",
                 rg_gain_db);
  } else if (loudnorm) {
    GstElement *ln = gst_bin_get_by_name(GST_BIN(pipe), "lnorm");
    g_object_set(ln, "album-mode", FALSE, NULL); /* per-track gain, not album-preferring */
    g_object_unref(ln);
    if (gap_debug())
      g_printerr("[gap] pipeline built with rgvolume (loudness normalization)\n");
  }
  return pipe;
}

GstElement *build_paused_pipeline(const char *path, AudioTrace *trace,
                                         gboolean loudnorm, double rg_gain_db) {
  GstElement *pipe = build_playback_pipeline(path, loudnorm, rg_gain_db);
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

void player_detach_bus(Player *p) {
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

void player_destroy(Player *p) {
  atomic_fetch_add(&p->prewarm_gen, 1); /* cancel in-flight work */
  for (int i = 0; i < 100 && atomic_load(&p->prewarm_active); i++)
    g_usleep(10 * 1000);
  /* Crossfade (RELEASE_GOALS 0.3.0 §4): a manual track change, stop or quit
   * mid-fade drops the incoming pipeline and its ramp timer. crossfade_finish
   * NULLs xfade_pipe before calling in here, so the hand-over path is
   * unaffected by this cleanup. */
  if (p->xfade_tick) {
    g_source_remove(p->xfade_tick);
    p->xfade_tick = 0;
  }
  if (p->xfade_pipe) {
    gst_element_set_state(p->xfade_pipe, GST_STATE_NULL);
    g_object_unref(p->xfade_pipe);
    p->xfade_pipe = NULL;
    p->xfade_vol = NULL;
  }
  p->xfade_active = FALSE;
  /* A pending play-count note dies with the player (0.4.0 §3): whatever
   * never started audibly is never counted, and the next attach parks a
   * fresh note for the pipeline it attaches. */
  g_free(trace_cur.note_path);
  trace_cur.note_path = NULL;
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

gboolean on_bus_message(GstBus *bus, GstMessage *msg, gpointer user_data) {
  AppWin *w = user_data;
  (void)bus;
  switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
      GError *err = NULL; gchar *dbg = NULL;
      gst_message_parse_error(msg, &err, &dbg);
      /* Surface, don't block: the toast carries the underlying GError
       * while the pipeline tears itself down around it. */
      char *toast_msg = g_strdup_printf(_("Playback error: %s"),
                                        err ? err->message : _("unknown error"));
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
       * Only while PLAYING — a PAUSED pipeline does not emit EOS.
       *
       * Crossfade (RELEASE_GOALS 0.3.0 §4): when a fade is running, this EOS
       * is the outgoing track finishing its overlap window — the incoming
       * track is already playing (at or near full volume), so hand the player
       * over to it (crossfade_finish) instead of advancing again. */
      if (w->player.xfade_active)
        crossfade_finish(w);
      else if (w->player.state == PL_PLAYING)
        auto_advance(w);
      break;
    default:
      break;
  }
  return TRUE; /* keep watching */
}

void player_watch_bus(gpointer w, Player *p) {
  p->bus = gst_element_get_bus(p->pipeline);
  p->watch_id = gst_bus_add_watch(p->bus, on_bus_message, w);
}

void player_attach(AppWin *w, GstElement *pipe, AudioTrace *trace) {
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
    /* Play-count note (RELEASE_GOALS 0.4.0 §3 "Play counts & last played"):
     * remember which file this pipeline plays. The main-loop tick consumes
     * the note when the first buffer passes `vol` and the player is PLAYING
     * — the audible start, counted exactly once per attach. A prewarm build
     * never gets here (the worker builds without a trace), so building one
     * counts nothing; the note is parked only for the pipeline being
     * attached now, which also means a crossfade hand-over counts (its
     * attach is the hand-over) and a session-restore load counts only when
     * the user resumes out of the paused state. */
    g_free(trace->note_path);
    trace->note_path = NULL;
    gchar *loc = NULL;
    if (p->src)
      g_object_get(p->src, "location", &loc, NULL);
    if (loc && loc[0])
      trace->note_path = g_strdup(loc);
    g_free(loc);
  }
  player_watch_bus(w, p);
  /* keep the user's volume + mute setting */
  double v = gtk_range_get_value(GTK_RANGE(w->volume_scale));
  g_object_set(p->volume, "volume", v, "mute", w->muted, NULL);
}

gpointer prewarm_worker(gpointer data) {
  PrewarmJob *job = data;
  AppWin *w = job->w;
  Player *p = &w->player;

  GstElement *pipe =
      build_paused_pipeline(job->path, NULL, job->loudnorm, job->rg_gain_db);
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

void prewarm_start(AppWin *w) {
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
  job->rg_gain_db = t->rg_gain_db;
  p->prewarm_index = (guint)next;
  atomic_store(&p->prewarm_start_us, g_get_monotonic_time());
  atomic_store(&p->prewarm_active, 1);
  g_thread_new("cascara-prewarm", prewarm_worker, job);
}

GstElement *gap_claim_prewarm(AppWin *w, guint index) {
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

gboolean gap_prewarm_ready(AppWin *w) {
  return atomic_load(&w->player.prewarm_pipe) != NULL;
}

void player_load(AppWin *w, Track *t) {
  const char *path = t ? t->path : NULL;
  player_destroy(&w->player);

  // Local files: filesrc -> decodebin. (uridecodebin is used by some players,
  // but on certain GStreamer builds it does not answer position queries; the
  // explicit pipeline below works uniformly for local audio.) Normalization:
  // a ReplayGain tag on the track is baked into a volume element here
  // (0.2.0 §2); without one the optional per-track rgvolume element rides
  // along when loudness normalization is on (§1) — same builder as the
  // prewarm path, so every pipeline has one shape.
  GstElement *pipe =
      build_playback_pipeline(path, w->loudnorm, t ? t->rg_gain_db : 0.0);
  if (!pipe) {
    show_alert(w, _("Could not create playback pipeline"), g_strdup(path));
    return;
  }

  /* The trace belongs to the pipeline attached now (RELEASE_GOALS 0.4.0
   * §3): reset first_us/last_end_us and any pending note, or a stale
   * first_us from the previous pipeline would never re-fire this track's
   * note. The other attach sites (select_and_play, auto_advance,
   * crossfade_finish) already reset explicitly before attaching. */
  trace_reset(&trace_cur);
  player_attach(w, pipe, &trace_cur);
}

void player_play(AppWin *w) {
  if (!w->player.pipeline) return;
  gst_element_set_state(w->player.pipeline, GST_STATE_PLAYING);
  /* A running crossfade pauses/resumes as one unit (RELEASE_GOALS 0.3.0 §4):
   * the incoming track must not keep playing behind a paused outgoing one. */
  if (w->player.xfade_pipe)
    gst_element_set_state(w->player.xfade_pipe, GST_STATE_PLAYING);
  w->player.state = PL_PLAYING;
}

void player_pause(AppWin *w) {
  if (w->player.state != PL_PLAYING) return;
  gst_element_set_state(w->player.pipeline, GST_STATE_PAUSED);
  if (w->player.xfade_pipe)
    gst_element_set_state(w->player.xfade_pipe, GST_STATE_PAUSED);
  w->player.state = PL_PAUSED;
}

void player_seek(AppWin *w, double seconds) {
  if (!w->player.pipeline || seconds < 0) return;
  if (gap_debug()) g_printerr("[seek] -> %.2fs\n", seconds); /* seek-count instrumentation (validation plan) */
  gst_element_seek_simple(w->player.pipeline, GST_FORMAT_TIME,
                          GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT,
                          (gint64)(seconds * 1e9));
}

double player_position(AppWin *w) {
  if (!w->player.pipeline) return -1;
  gint64 pos = 0;
  if (gst_element_query_position(w->player.pipeline, GST_FORMAT_TIME, &pos) && pos >= 0)
    return (double)pos / 1e9;
  return -1;
}

double player_duration(AppWin *w) {
  if (!w->player.pipeline) return -1;
  gint64 dur = 0;
  if (gst_element_query_duration(w->player.pipeline, GST_FORMAT_TIME, &dur) && dur > 0)
    return (double)dur / 1e9;
  return -1;
}

void seek_ui_clear(AppWin *w) {
  w->seeking.active = FALSE;
  gtk_widget_remove_css_class(w->seekbar, "seeking");
  gtk_widget_remove_css_class(w->time_label, "seeking");
}

void seek_cancel(AppWin *w) {
  if (!w->seeking.active) return;
  w->seek_gen++;
  seek_ui_clear(w);
}

void seek_end(AppWin *w, double pos) {
  seek_ui_clear(w);
  if (pos >= 0) {
    gtk_adjustment_set_value(w->pos_adj, pos);
    char buf[32];
    fmt_time(pos, buf, sizeof buf);
    gtk_label_set_text(GTK_LABEL(w->time_label), buf);
  }
}

void seek_begin(AppWin *w, double target) {
  w->seeking.active = TRUE;
  w->seeking.target = w->seeking.issued = target;
  w->seeking.stable = 0;
  w->seeking.deadline = g_get_monotonic_time() / 1000 + SEEK_DEADLINE_MS;
  w->seeking.gen = w->seek_gen;
  gtk_widget_add_css_class(w->seekbar, "seeking");
  gtk_widget_add_css_class(w->time_label, "seeking");
  gtk_label_set_text(GTK_LABEL(w->time_label), _("seeking\xe2\x80\xa6")); /* seeking… */
}

void seek_poll(AppWin *w) {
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

char *settings_path(void) {
  const char *xdg = g_getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "settings.ini", NULL);
  return g_build_filename(g_get_user_config_dir(), "cascara", "settings.ini", NULL);
}
