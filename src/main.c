// Cascara — a simple GTK4 music player for Linux.
//
// UI:      GTK 4 (C)
// Audio:   GStreamer pipeline "filesrc ! decodebin ! audioconvert ! volume ! autoaudiosink"
// Tags:    built-in ID3v2 / Vorbis-comment readers + FLAC/WAV duration (metadata.cpp, C++)

#include <gtk/gtk.h>
#include <glib.h>
#include <gio/gio.h>
#include <gst/gst.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <limits.h>

/* The metadata reader lives in C++ (metadata.cpp). */
void meta_read_tags(const char *path, char **title, char **artist); /* caller frees */
double meta_duration_seconds(const char *path);                     /* -1 if unknown */

#ifndef G_FUNC
#define G_FUNC(f) ((void (*)(void))(f))
#endif

/* ------------------------------------------------------------------ */
/* Playback engine (GStreamer)                                         */
/* ------------------------------------------------------------------ */

typedef enum { PL_STOPPED, PL_PLAYING, PL_PAUSED } PlayerState;

typedef struct {
  GstElement *pipeline;   /* owned */
  GstElement *src;        /* borrowed from pipeline */
  GstElement *volume;     /* borrowed from pipeline */
  GstBus *bus;            /* owned, NULL when stopped */
  PlayerState state;
  gboolean eos;           /* last stop was caused by end-of-stream */
} Player;

static void player_destroy(Player *p) {
  if (p->bus) {
    gst_bus_remove_watch(p->bus);
    while (gst_bus_pop_filtered(p->bus,
                                GST_MESSAGE_ERROR | GST_MESSAGE_EOS)) {}
    g_object_unref(p->bus);
    p->bus = NULL;
  }
  if (p->pipeline) {
    gst_element_set_state(p->pipeline, GST_STATE_NULL);
    g_object_unref(p->pipeline);
    p->pipeline = NULL;
    p->src = p->volume = NULL;
    p->state = PL_STOPPED;
  }
}

/* ------------------------------------------------------------------ */
/* Window / app state                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
  char *path;     /* owned */
  char *title;    /* owned, may be empty */
  char *artist;   /* owned, may be empty */
  double duration;/* seconds, -1 if unknown */
} Track;

typedef struct {
  GtkApplication *app;
  Player player;

  GList *tracks;              /* list of Track* (owned) */
  guint current;              /* index into tracks, or G_MAXUINT */
  GList *pending_paths;       /* command-line files, loaded on activate */

  GtkWidget *window;
  GtkWidget *title_label;
  GtkWidget *artist_label;
  GtkWidget *time_label;
  GtkWidget *total_label;
  GtkWidget *seekbar;
  GtkAdjustment *pos_adj;
  GtkWidget *volume_scale;
  GtkWidget *play_button;
  GtkWidget *play_icon;       /* image inside play_button */
  GtkWidget *playlist_box;    /* GtkListBox */
  guint tick_id;
} AppWin;

static const char *TRACK_CSS_CURRENT = "current";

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

static void show_alert(AppWin *w, const char *message, char *detail /* may be NULL */) {
  GtkAlertDialog *dlg = gtk_alert_dialog_new(message);
  if (detail)
    gtk_alert_dialog_set_detail(dlg, detail);
  g_free(detail);
  const char *buttons[] = { "OK", NULL };
  gtk_alert_dialog_set_buttons(dlg, buttons);
  g_signal_connect_swapped(dlg, "response", G_CALLBACK(gtk_window_destroy), GTK_WINDOW(dlg));
  gtk_window_set_title(GTK_WINDOW(dlg), "Cascara");
  gtk_window_set_transient_for(GTK_WINDOW(dlg), GTK_WINDOW(w->window));
  gtk_window_present(GTK_WINDOW(dlg));
}

/* ------------------------------------------------------------------ */
/* Player glue                                                         */
/* ------------------------------------------------------------------ */

/* Delivered on the main loop thread (gst_bus_add_watch), so it is safe to
 * touch GTK widgets here. */
static gboolean on_bus_message(GstBus *bus, GstMessage *msg, gpointer user_data) {
  AppWin *w = user_data;
  (void)bus;
  switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
      GError *err = NULL; gchar *dbg = NULL;
      gst_message_parse_error(msg, &err, &dbg);
      show_alert(w, "Playback error",
                 err ? g_strdup(err->message) : g_strdup("unknown error"));
      if (err) g_error_free(err);
      g_free(dbg);
      break;
    }
    case GST_MESSAGE_EOS:
      w->player.eos = TRUE;
      player_destroy(&w->player);
      break;
    default:
      break;
  }
  return TRUE; /* keep watching */
}

static void player_load(AppWin *w, const char *path) {
  player_destroy(&w->player);
  w->player.eos = FALSE;

  // Local files: filesrc -> decodebin. (uridecodebin is used by some players,
  // but on certain GStreamer builds it does not answer position queries; the
  // explicit pipeline below works uniformly for local audio.)
  GstElement *pipe = gst_parse_launch(
      "filesrc name=src ! decodebin ! audioconvert ! volume name=vol ! autoaudiosink", NULL);
  if (!pipe) {
    show_alert(w, "Could not create playback pipeline", g_strdup(path));
    return;
  }

  w->player.pipeline = pipe;
  w->player.src = gst_bin_get_by_name(GST_BIN(pipe), "src");
  w->player.volume = gst_bin_get_by_name(GST_BIN(pipe), "vol");
  g_object_set(w->player.src, "location", path, NULL);

  w->player.bus = gst_element_get_bus(pipe);
  /* Watch on the main loop: the bus "message" signal fires on a GStreamer
   * worker thread, and touching GTK from there is unsafe. */
  gst_bus_add_watch(w->player.bus, on_bus_message, w);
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
/* Playlist UI                                                         */
/* ------------------------------------------------------------------ */

static GtkWidget *make_row(const Track *t) {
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

  GtkWidget *dur = gtk_label_new("");
  gtk_widget_add_css_class(dur, "track-duration");
  char buf[32];
  if (t->duration > 0) {
    fmt_time(t->duration, buf, sizeof buf);
    gtk_label_set_text(GTK_LABEL(dur), buf);
  }

  gtk_box_append(GTK_BOX(box), name);
  gtk_box_append(GTK_BOX(box), dur);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
  return row;
}

static void refresh_playlist_marks(AppWin *w) {
  /* highlight the current row's name label */
  GList *rows = NULL;
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c; c = gtk_widget_get_next_sibling(c))
    rows = g_list_prepend(rows, c);
  rows = g_list_reverse(rows);
  guint i = 0;
  for (GList *l = rows; l; l = l->next, i++) {
    GtkWidget *row = l->data;
    GtkWidget *box = gtk_widget_get_first_child(row);
    GtkWidget *name = box ? gtk_widget_get_first_child(box) : NULL;
    if (!name) continue;
    if (i == w->current && w->player.state != PL_STOPPED)
      gtk_widget_add_css_class(name, TRACK_CSS_CURRENT);
    else
      gtk_widget_remove_css_class(name, TRACK_CSS_CURRENT);
  }
  g_list_free(rows);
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
  /* play/pause icon */
  if (w->player.state == PL_PLAYING)
    gtk_image_set_from_icon_name(GTK_IMAGE(w->play_icon), "media-playback-pause-symbolic");
  else
    gtk_image_set_from_icon_name(GTK_IMAGE(w->play_icon), "media-playback-start-symbolic");
  refresh_playlist_marks(w);
}

static void add_tracks(AppWin *w, GList *paths /* list of char*, stolen */, gboolean play_first) {
  guint first_new = g_list_length(w->tracks);
  for (GList *l = paths; l; l = l->next) {
    const char *p = l->data;
    Track *t = g_new0(Track, 1);
    t->path = g_strdup(p);
    meta_read_tags(p, &t->title, &t->artist); /* may return NULLs */
    if (!t->title) t->title = g_strdup("");
    if (!t->artist) t->artist = g_strdup("");
    t->duration = meta_duration_seconds(p);
    w->tracks = g_list_append(w->tracks, t);
    gtk_list_box_append(GTK_LIST_BOX(w->playlist_box), make_row(t));
  }
  g_list_free_full(paths, g_free);
  if (play_first && first_new < g_list_length(w->tracks)) {
    w->current = first_new;
    Track *t = g_list_nth_data(w->tracks, w->current);
    player_load(w, t->path);
    player_play(w);
    update_now_playing(w);
  }
}

static void select_and_play(AppWin *w, guint index) {
  if (index >= g_list_length(w->tracks)) return;
  w->current = index;
  /* move the listbox selection */
  GList *rows = NULL;
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c; c = gtk_widget_get_next_sibling(c))
    rows = g_list_prepend(rows, c);
  rows = g_list_reverse(rows);
  if (index < g_list_length(rows))
    gtk_list_box_select_row(GTK_LIST_BOX(w->playlist_box), GTK_LIST_BOX_ROW(g_list_nth_data(rows, index)));
  g_list_free(rows);

  Track *t = g_list_nth_data(w->tracks, index);
  player_load(w, t->path);
  player_play(w);
  update_now_playing(w);
}

static void advance(AppWin *w, int delta) {
  guint n = g_list_length(w->tracks);
  if (n == 0) return;
  if (w->current == G_MAXUINT) w->current = 0;
  w->current = (w->current + (guint)(delta < 0 ? n - (-delta) : delta)) % n;
  select_and_play(w, w->current);
}

static void toggle_play_pause(AppWin *w) {
  if (w->player.state == PL_PLAYING)
    player_pause(w);
  else if (w->player.state == PL_PAUSED)
    player_play(w);
  else if (g_list_length(w->tracks) > 0)
    select_and_play(w, w->current == G_MAXUINT ? 0 : w->current);
  update_now_playing(w);
}

/* ------------------------------------------------------------------ */
/* Signals                                                             */
/* ------------------------------------------------------------------ */

static gboolean on_tick(gpointer user_data) {
  AppWin *w = user_data;
  double pos = player_position(w);
  double dur = player_duration(w);
  if (dur > 0) {
    gtk_adjustment_set_upper(w->pos_adj, dur);
    char buf[32];
    fmt_time(dur, buf, sizeof buf);
    gtk_label_set_text(GTK_LABEL(w->total_label), buf);
  }
  if (pos >= 0)
    gtk_adjustment_set_value(w->pos_adj, pos);
  char buf[32];
  fmt_time(pos, buf, sizeof buf);
  gtk_label_set_text(GTK_LABEL(w->time_label), buf);

  /* auto-advance when a track finished on its own */
  if (w->player.state == PL_STOPPED && w->player.eos) {
    guint n = g_list_length(w->tracks);
    if (n > 0 && w->current + 1 < n)
      select_and_play(w, w->current + 1);
    else
      update_now_playing(w); /* last track: stay put */
  }
  return G_SOURCE_CONTINUE;
}

/* Seek when the slider moves away from the real position (click/drag/release). */
static void on_seek_changed(GtkAdjustment *adj, gpointer user_data) {
  AppWin *w = user_data;
  if (w->player.state == PL_STOPPED) return;
  double pos = player_position(w);
  double val = gtk_adjustment_get_value(adj);
  if (pos >= 0 && fabs(val - pos) > 1.5)
    player_seek(w, val);
}

static void on_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer user_data) {
  (void)box;
  AppWin *w = user_data;
  if (!row) return;
  GList *rows = NULL;
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c; c = gtk_widget_get_next_sibling(c))
    rows = g_list_prepend(rows, c);
  rows = g_list_reverse(rows);
  guint i = 0;
  for (GList *l = rows; l; l = l->next, i++)
    if (l->data == GTK_WIDGET(row)) {
      w->current = i;
      update_now_playing(w); /* re-marks the list */
      break;
    }
  g_list_free(rows);
}

static void on_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer user_data) {
  (void)box;
  AppWin *w = user_data;
  if (!row) return;
  GList *rows = NULL;
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c; c = gtk_widget_get_next_sibling(c))
    rows = g_list_prepend(rows, c);
  rows = g_list_reverse(rows);
  guint i = 0;
  for (GList *l = rows; l; l = l->next, i++)
    if (l->data == GTK_WIDGET(row)) {
      select_and_play(w, i);
      break;
    }
  g_list_free(rows);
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
    if (sel) {
      GList *rows = NULL;
      for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c; c = gtk_widget_get_next_sibling(c))
        rows = g_list_prepend(rows, c);
      rows = g_list_reverse(rows);
      guint i = 0;
      for (GList *l = rows; l; l = l->next, i++)
        if (l->data == GTK_WIDGET(sel)) { idx = i; break; }
      g_list_free(rows);
    }
  }

  if (idx == G_MAXUINT || idx >= g_list_length(w->tracks))
    return; /* nothing to remove */

  /* Remove the row from the list box. */
  GList *rows = NULL;
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c; c = gtk_widget_get_next_sibling(c))
    rows = g_list_prepend(rows, c);
  rows = g_list_reverse(rows);
  if (idx < g_list_length(rows))
    gtk_list_box_remove(GTK_LIST_BOX(w->playlist_box), GTK_WIDGET(g_list_nth_data(rows, idx)));
  g_list_free(rows);

  /* Remove the track from the model. */
  Track *t = g_list_nth_data(w->tracks, idx);
  if (t) {
    g_free(t->path); g_free(t->title); g_free(t->artist);
    w->tracks = g_list_remove(w->tracks, t);
  }

  /* Keep the current index consistent. */
  gboolean was_current = (idx == w->current);
  if (was_current) {
    player_destroy(&w->player);
    if (w->current >= g_list_length(w->tracks))
      w->current = g_list_length(w->tracks) ? w->current - 1 : G_MAXUINT;
  } else if (idx < w->current) {
    w->current--;
  }

  update_now_playing(w);
}

static void free_track(gpointer p) {
  Track *t = p;
  if (!t) return;
  g_free(t->path); g_free(t->title); g_free(t->artist);
  g_free(t);
}

static void on_clear_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  player_destroy(&w->player);
  g_list_free_full(w->tracks, free_track);
  w->tracks = NULL;
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c; ) {
    GtkWidget *next = gtk_widget_get_next_sibling(c);
    gtk_list_box_remove(GTK_LIST_BOX(w->playlist_box), c);
    c = next;
  }
  w->current = G_MAXUINT;
  gtk_adjustment_set_value(w->pos_adj, 0);
  gtk_label_set_text(GTK_LABEL(w->time_label), "0:00");
  gtk_label_set_text(GTK_LABEL(w->total_label), "--:--");
  update_now_playing(w);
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
  if (paths) add_tracks(w, g_list_reverse(paths), TRUE);
}

static void on_add_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;

  GtkFileDialog *dlg = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dlg, "Open music files");
  gtk_file_dialog_set_accept_label(dlg, "Add");

  GtkFileFilter *filter = gtk_file_filter_new();
  gtk_file_filter_set_name(filter, "Audio files");
  const char *exts[] = {"mp3","ogg","oga","flac","wav","m4a","opus","webm",NULL};
  for (int i = 0; exts[i]; i++) {
    gchar *pat = g_strdup_printf("*%s", exts[i]);
    gtk_file_filter_add_pattern(filter, pat);
    g_free(pat);
  }
  gtk_file_dialog_set_default_filter(dlg, filter);

  gtk_file_dialog_open_multiple(dlg, GTK_WINDOW(w->window), NULL,
                                on_add_opened, w);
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
    add_tracks(w, g_list_reverse(paths), TRUE);
  return TRUE;
}

static gboolean on_key_pressed(GtkEventControllerKey *ctl, guint keyval,
                               guint keycode, GdkModifierType state, gpointer user_data) {
  (void)ctl; (void)keycode; (void)state;
  AppWin *w = user_data;
  switch (keyval) {
    case GDK_KEY_space: toggle_play_pause(w); return TRUE;
    case GDK_KEY_n: advance(w, 1); return TRUE;
    case GDK_KEY_p: advance(w, -1); return TRUE;
    default: return FALSE;
  }
}

static void on_volume_changed(GtkRange *range, gpointer user_data) {
  AppWin *w = user_data;
  if (w->player.volume)
    g_object_set(w->player.volume, "volume", gtk_range_get_value(range), NULL);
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

static void build_window(AppWin *w) {
  w->window = gtk_application_window_new(w->app);
  g_signal_connect(w->window, "close-request", G_CALLBACK(on_window_close_request), w);
  gtk_window_set_title(GTK_WINDOW(w->window), "Cascara");
  gtk_window_set_default_size(GTK_WINDOW(w->window), 820, 560);

  /* Now playing */
  w->title_label = gtk_label_new("No track loaded");
  gtk_widget_add_css_class(w->title_label, "song-title");
  gtk_widget_set_halign(w->title_label, GTK_ALIGN_CENTER);

  w->artist_label = gtk_label_new("");
  gtk_widget_add_css_class(w->artist_label, "song-artist");
  gtk_widget_set_halign(w->artist_label, GTK_ALIGN_CENTER);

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

  /* Volume */
  w->volume_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 0.01);
  gtk_adjustment_set_value(gtk_range_get_adjustment(GTK_RANGE(w->volume_scale)), 0.7);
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

  GtkWidget *transport = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_halign(transport, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(transport), prev_btn);
  gtk_box_append(GTK_BOX(transport), w->play_button);
  gtk_box_append(GTK_BOX(transport), next_btn);

  GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
  gtk_widget_set_halign(controls, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(controls), transport);
  gtk_box_append(GTK_BOX(controls), w->volume_scale);

  /* Playlist */
  w->playlist_box = gtk_list_box_new();
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(w->playlist_box), GTK_SELECTION_SINGLE);
  g_signal_connect(w->playlist_box, "row-selected", G_CALLBACK(on_row_selected), w);
  g_signal_connect(w->playlist_box, "row-activated", G_CALLBACK(on_row_activated), w);

  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), w->playlist_box);

  GtkWidget *header = gtk_label_new("Playlist");
  gtk_widget_set_halign(header, GTK_ALIGN_START);
  gtk_widget_add_css_class(header, "playlist-header");

  GtkWidget *add_btn = gtk_button_new_with_label("Add files\342\200\246"); /* … */
  g_signal_connect(add_btn, "clicked", G_CALLBACK(on_add_clicked), w);
  GtkWidget *remove_btn = gtk_button_new_with_label("Remove");
  g_signal_connect(remove_btn, "clicked", G_CALLBACK(on_remove_clicked), w);
  GtkWidget *clear_btn = gtk_button_new_with_label("Clear");
  g_signal_connect(clear_btn, "clicked", G_CALLBACK(on_clear_clicked), w);

  GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append(GTK_BOX(toolbar), add_btn);
  gtk_box_append(GTK_BOX(toolbar), remove_btn);
  gtk_box_append(GTK_BOX(toolbar), clear_btn);

  /* Assemble */
  GtkWidget *main_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_margin_top(main_box, 16);
  gtk_widget_set_margin_bottom(main_box, 16);
  gtk_widget_set_margin_start(main_box, 20);
  gtk_widget_set_margin_end(main_box, 20);

  gtk_box_append(GTK_BOX(main_box), w->title_label);
  gtk_box_append(GTK_BOX(main_box), w->artist_label);
  gtk_box_append(GTK_BOX(main_box), seek_box);
  gtk_box_append(GTK_BOX(main_box), controls);
  gtk_box_append(GTK_BOX(main_box), toolbar);
  gtk_box_append(GTK_BOX(main_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
  gtk_box_append(GTK_BOX(main_box), header);
  gtk_box_append(GTK_BOX(main_box), scroll);

  gtk_window_set_child(GTK_WINDOW(w->window), main_box);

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
  g_application_quit(G_APPLICATION(w->app));
  return FALSE; /* allow the window to close */
}

static void on_activate(GtkApplication *app, gpointer user_data) {
  AppWin *w = user_data;
  build_window(w);
  gtk_window_present(GTK_WINDOW(w->window));
  if (w->pending_paths) {
    /* pending_paths was collected in command-line order. */
    add_tracks(w, w->pending_paths, TRUE);
    w->pending_paths = NULL;
  }
}

int main(int argc, char **argv) {
  /* Collect plain file arguments before GApplication strips its own. */
  GList *pending = NULL;
  int i;
  for (i = 1; i < argc; i++) {
    if (argv[i][0] == '-') continue;          /* skip options */
    if (g_file_test(argv[i], G_FILE_TEST_IS_REGULAR))
      pending = g_list_append(pending, g_strdup(argv[i]));
  }

  gst_init(&argc, &argv);

  AppWin *w = g_new0(AppWin, 1);
  w->current = G_MAXUINT;
  w->player.state = PL_STOPPED;
  w->pending_paths = pending;

  w->app = gtk_application_new("org.example.cascara", G_APPLICATION_DEFAULT_FLAGS);
  g_signal_connect(w->app, "activate", G_CALLBACK(on_activate), w);

  // Keep the app alive: hold a reference until the window closes.
  g_application_hold(G_APPLICATION(w->app));
  /* Run with no arguments: file paths were collected above. */
  int status = g_application_run(G_APPLICATION(w->app), 1, argv);

  player_destroy(&w->player);
  if (w->tick_id) g_source_remove(w->tick_id);
  g_list_free_full(w->tracks, free_track);
  w->tracks = NULL;
  g_clear_object(&w->app);
  g_free(w);
  return status;
}
