// Cascara — a feature-rich GTK4 music player for Linux.
//
// UI:      GTK 4 (C)
// Audio:   GStreamer pipeline "filesrc ! decodebin ! audioconvert ! [rgvolume !] volume ! autoaudiosink"
//          (rgvolume = optional per-track loudness normalization, RELEASE_GOALS §1)
// Tags:    built-in ID3v2 / Vorbis-comment readers + FLAC/WAV duration (metadata.cpp, C++)

#include <gtk/gtk.h>
#include <glib.h>
#include <glib/gstdio.h> /* g_unlink: the MPRIS art cache's best-effort cleanup */
#include <gio/gio.h>
#include <gst/gst.h>
#include "i18n.h"
#include "crossfade.h" /* crossfade decision rules (RELEASE_GOALS 0.3.0 §4) */

/* X11 window geometry (RELEASE_GOALS §2 "Window remembers size/position");
 * inert on Wayland-only builds, where client-set positions are impossible. */
#if defined(GDK_WINDOWING_X11)
#include <gdk/x11/gdkx.h>
#endif

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h> /* stat: the library fingerprint (0.4.0 §1) */
#include <limits.h>
#include <stdatomic.h>
#include <math.h>

/* The metadata reader lives in C++ (metadata.cpp); meta_c.h is the shared C
 * ABI between the two, so main.c and metadata.cpp cannot drift apart. */
#include "meta_c.h"
#include "m3u.h"
#include "mpris.h"
#include "libmon.h" /* live folder monitoring (RELEASE_GOALS 0.4.0 §1) */
#include "notify.h"

#ifndef G_FUNC
#define G_FUNC(f) ((void (*)(void))(f))
#endif

#include "cascara.h"

const char *TRACK_CSS_CURRENT = "current";

/* Small helpers                                                       */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Playlist UI                                                         */
/* ------------------------------------------------------------------ */
/* One album of the grouped view. */
 const char ROW_REF_KEY[] = "cascara-row";
/* ------------------------------------------------------------------ */
/* Search / filter (RELEASE_GOALS §2)                                  */
/* ------------------------------------------------------------------ */
/* Store the query (trimmed, lowercased) for rebuild_playlist_rows(). */
/* ------------------------------------------------------------------ */
/* Cover art (RELEASE_GOALS §2)                                        */
/* ------------------------------------------------------------------ */
/* Rounded-rectangle path used for both the clip and the tile border. */
/* FNV-1a: stable per-track colour for the fallback tile. */
/* A prewarmed pipeline for `index` exists. */
/* ------------------------------------------------------------------ */
/* Window geometry (RELEASE_GOALS §2 "Window remembers size/position")  */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Enter plays the first visible match, like activating its row. */
/* ------------------------------------------------------------------ */
/* Add folder (RELEASE_GOALS §3): recursive scan of a chosen directory. */
/* ------------------------------------------------------------------ */
 const char *AUDIO_EXTS[] = {"mp3",  "ogg",  "oga",  "flac", "wav",
                                   "m4a",  "m4b",  "mka",  "opus", "aac",
                                   "aif",  "aiff", "wma",  "webm", NULL};
/* TRUE when `name` ends in one of AUDIO_EXTS (case-insensitive). */
/* ".mp3, .ogg, …" — the filter list as text, for the nothing-found alert. */
/* Folder scan finished: enumerate, sort by filename, hand to add_tracks. */
/* Drag & drop: this GTK build delivers a GdkFileList. */
/* ------------------------------------------------------------------ */
/* CSS                                                                 */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Build the window                                                    */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* App                                                                 */

void fmt_time(double seconds, char *out, size_t n) {
  if (seconds < 0) { snprintf(out, n, "--:--"); return; }
  int s = (int)seconds;
  if (s >= 3600)
    snprintf(out, n, "%d:%02d:%02d", s / 3600, (s % 3600) / 60, s % 60);
  else
    snprintf(out, n, "%d:%02d", s / 60, s % 60);
}

char *file_stem(const char *path) {
  /* "dir/My Song.mp3" -> "My Song" */
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  const char *dot = strrchr(base, '.');
  size_t len = dot && dot > base ? (size_t)(dot - base) : strlen(base);
  if (len == 0) return g_strdup("?");
  return g_strndup(base, len);
}

void on_alert_response(GObject *dlg, GAsyncResult *res,
                              gpointer user_data) {
  (void)user_data;
  gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dlg), res, NULL);
  g_object_unref(dlg);
}

void show_alert_on(GtkWidget *parent, const char *message,
                          char *detail /* may be NULL */) {
  /* "%s" rather than the bare string: gtk_alert_dialog_new() is
   * printf-style, and Debian's hardening flags turn a non-literal format
   * into a -Werror=format-security build failure (seen building the .deb
   * on Kali, RELEASE_GOALS 9). */
  GtkAlertDialog *dlg = gtk_alert_dialog_new("%s", message);
  if (detail)
    gtk_alert_dialog_set_detail(dlg, detail);
  g_free(detail);
  const char *buttons[] = { _("OK"), NULL };
  gtk_alert_dialog_set_buttons(dlg, buttons);
  gtk_alert_dialog_choose(dlg, GTK_WINDOW(parent), NULL,
                          on_alert_response, NULL);
}

void show_alert(AppWin *w, const char *message, char *detail ) {
  show_alert_on(w->window, message, detail);
}

gboolean toast_hide(gpointer user_data) {
  AppWin *w = user_data;
  if (w->toast_revealer)
    gtk_revealer_set_reveal_child(GTK_REVEALER(w->toast_revealer), FALSE);
  w->toast_hide_timer = 0;
  return G_SOURCE_REMOVE;
}

void show_toast(AppWin *w, const char *message) {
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

RowRef *row_ref(GtkWidget *row) {
  return row ? g_object_get_data(G_OBJECT(row), ROW_REF_KEY) : NULL;
}

void attach_row_ref(GtkWidget *row, gboolean header, guint track,
                           guint group, GtkWidget *artist, GtkWidget *album,
                           GtkWidget *star) {
  RowRef *r = g_new(RowRef, 1);
  r->header = header;
  r->track = track;
  r->group = group;
  r->artist = artist;
  r->album = album;
  r->star = star; /* borrowed; the row owns the widget tree */
  g_object_set_data_full(G_OBJECT(row), ROW_REF_KEY, r, g_free);
}

GtkWidget *row_for_track(GtkWidget *box, guint track) {
  for (GtkWidget *c = gtk_widget_get_first_child(box); c;
       c = gtk_widget_get_next_sibling(c)) {
    RowRef *r = row_ref(c);
    if (r && !r->header && r->track == track) return c;
  }
  return NULL;
}

/* Select exactly one row. The list box is GTK_SELECTION_MULTIPLE (bulk tag
 * editing, RELEASE_GOALS 0.3.0 §2), where gtk_list_box_select_row() ADDS to
 * the selection instead of replacing it — so every place that moves the
 * selection to the current track clears it first: the selection always
 * follows playback, and a Ctrl+click selection only survives until the
 * track changes. */
static void select_only_row(AppWin *w, GtkWidget *row) {
  if (!row) return;
  gtk_list_box_unselect_all(GTK_LIST_BOX(w->playlist_box));
  gtk_list_box_select_row(GTK_LIST_BOX(w->playlist_box),
                          GTK_LIST_BOX_ROW(row));
}

void select_current_row(AppWin *w) {
  if (w->current == G_MAXUINT) return;
  select_only_row(w, row_for_track(w->playlist_box, w->current));
}

gboolean text_contains_ci(const char *haystack, const char *needle_lc) {
  if (!needle_lc || !*needle_lc) return TRUE;
  if (!haystack || !*haystack) return FALSE;
  char *h = g_utf8_strdown(haystack, -1);
  gboolean hit = g_strstr_len(h, -1, needle_lc) != NULL;
  g_free(h);
  return hit;
}

gboolean track_matches_filter(const Track *t, const char *needle_lc) {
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

void set_filter(AppWin *w, const char *text) {
  g_free(w->filter);
  w->filter = NULL;
  char *raw = g_strdup(text ? text : "");
  char *trimmed = g_strstrip(raw);
  if (*trimmed)
    w->filter = g_utf8_strdown(trimmed, -1);
  g_free(raw);
}

void update_search_count(AppWin *w) {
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
    g_snprintf(buf, sizeof buf, _("no matches"));
    gtk_widget_add_css_class(w->search_count_label, "search-none");
  } else {
    g_snprintf(buf, sizeof buf, _("%u of %u"), shown, total);
    gtk_widget_remove_css_class(w->search_count_label, "search-none");
  }
  gtk_label_set_text(GTK_LABEL(w->search_count_label), buf);
  gtk_widget_set_visible(w->search_count_label, TRUE);
}

void cover_rounded_path(cairo_t *cr, int w, int h) {
  const double r = 10;
  cairo_new_sub_path(cr);
  cairo_arc(cr, w - r, r, r, -G_PI_2, 0);
  cairo_arc(cr, w - r, h - r, r, 0, G_PI_2);
  cairo_arc(cr, r, h - r, r, G_PI_2, G_PI);
  cairo_arc(cr, r, r, r, G_PI, 3 * G_PI_2);
  cairo_close_path(cr);
}

guint32 cover_hash(const char *s) {
  guint32 h = 2166136261u;
  for (; *s; ++s) { h ^= (guchar)*s; h *= 16777619u; }
  return h;
}

void on_cover_draw(GtkDrawingArea *area, cairo_t *cr, int width,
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

/* ---- Cover-art cache for MPRIS artUrl (RELEASE_GOALS 0.3.0 §2 DoD) --------
 *
 * D-Bus clients fetch mpris:artUrl as an image, so embedded artwork is
 * mirrored verbatim into the user cache directory under a SHA-256 stem of
 * the track path. update_cover() refreshes the current track's entry; after
 * an in-dialog cover write, cover_cache_refresh() does the same for that
 * file even when it is not the current track. Everything here is
 * best-effort: a cache failure only means artUrl reports "no art" and
 * never breaks playback or tagging. */

static const char *const kArtExts[] = { "jpg", "png", "img" };

static char *art_cache_file(const char *path, const char *ext) {
  char *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, path, -1);
  char *name = g_strdup_printf("%.32s.%s", sum, ext);
  char *f = g_build_filename(g_get_user_cache_dir(), "cascara", "art", name,
                             NULL);
  g_free(name);
  g_free(sum);
  return f;
}

/* Store `raw` (n bytes) as the path's cache entry, or clear every entry for
 * the path when raw is NULL. Best-effort throughout; a partially written
 * file is removed rather than left for clients to fetch. */
void art_cache_store(const char *path, const char *mime,
                     const guchar *raw, gsize n) {
  char *dir = g_build_filename(g_get_user_cache_dir(), "cascara", "art", NULL);
  g_mkdir_with_parents(dir, 0700);
  g_free(dir);
  for (guint i = 0; i < G_N_ELEMENTS(kArtExts); i++) {
    char *old = art_cache_file(path, kArtExts[i]);
    g_unlink(old);
    g_free(old);
  }
  if (!raw || n == 0) return;
  const char *ext = "img";
  if (mime && !g_strcmp0(mime, "image/jpeg")) ext = "jpg";
  else if (mime && !g_strcmp0(mime, "image/png")) ext = "png";
  char *f = art_cache_file(path, ext);
  if (!g_file_set_contents(f, (const char *)raw, (gssize)n, NULL))
    g_unlink(f);
  g_free(f);
}

/* file:// URI of the path's current cache entry, or NULL when no artwork is
 * cached. Caller frees with g_free(). */
char *art_cache_uri(const char *path) {
  for (guint i = 0; i < G_N_ELEMENTS(kArtExts); i++) {
    char *f = art_cache_file(path, kArtExts[i]);
    char *uri = NULL;
    if (g_file_test(f, G_FILE_TEST_IS_REGULAR))
      uri = g_filename_to_uri(f, NULL, NULL);
    g_free(f);
    if (uri) return uri;
  }
  return NULL;
}

/* Re-read a file's embedded artwork and mirror it into the cache — for the
 * tag editor's cover writes to a file that is not the current track (whose
 * tile update_cover() never touches). */
void cover_cache_refresh(const char *path) {
  char *mime = NULL, *b64 = NULL;
  meta_read_cover(path, &mime, &b64);
  if (b64) {
    gsize n = 0;
    guchar *raw = g_base64_decode(b64, &n);
    if (raw && n > 0) art_cache_store(path, mime, raw, n);
    g_free(raw);
  } else {
    art_cache_store(path, NULL, NULL, 0);
  }
  g_free(mime);
  g_free(b64);
}

/* Drop the path-keyed tile cache so the next update_cover() reloads the
 * artwork — e.g. right after a cover write to the current track. */
void invalidate_cover(AppWin *w) {
  g_free(w->cover_for_path);
  w->cover_for_path = NULL;
}

void update_cover(AppWin *w) {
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
      /* Mirror the artwork into the MPRIS artUrl cache whether or not the
       * pixbuf loader can decode it (this machine's loader set may lack
       * JPEG/PNG); a broken b64 clears the entry. */
      art_cache_store(path, (raw && n > 0) ? mime : NULL, raw, raw ? n : 0);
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
    } else {
      art_cache_store(path, NULL, NULL, 0); /* no art: clear any stale cache */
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

void update_now_playing(AppWin *w) {
  if (w->current != G_MAXUINT && w->current < g_list_length(w->tracks)) {
    Track *t = g_list_nth_data(w->tracks, w->current);
    gtk_label_set_text(GTK_LABEL(w->title_label),
                       t->title[0] ? t->title : file_stem(t->path));
    gtk_label_set_text(GTK_LABEL(w->artist_label), t->artist);
  } else {
    gtk_label_set_text(GTK_LABEL(w->title_label), _("No track loaded"));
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

/* Track-change notifications (RELEASE_GOALS 0.2.0 §3): title = track (tag
 * title, else the file stem — the same fallback the now-playing label
 * uses), body = artist — album. Silent unless the toggle is on. Called at
 * every point where playback actually starts a track: select_and_play(),
 * the EOS auto-advance, and the play-first-after-add path. Session restore
 * is deliberately NOT one of them: it loads paused via player_load(). */
void notify_track_changed(AppWin *w) {
  if (!w->notify_tracks)
    return;
  if (w->current == G_MAXUINT || w->current >= g_list_length(w->tracks))
    return; /* nothing playing to announce */
  Track *t = g_list_nth_data(w->tracks, w->current);
  if (!t)
    return;
  char *stem = t->title[0] ? NULL : file_stem(t->path);
  char *body = notify_body(t->artist, t->album);
  notify_send(stem ? stem : t->title, body);
  g_free(stem);
  g_free(body);
}

void update_notify_button(AppWin *w) {
  if (w->notify_tracks)
    gtk_widget_add_css_class(w->notify_button, "mode-active");
  else
    gtk_widget_remove_css_class(w->notify_button, "mode-active");
  gtk_widget_set_tooltip_text(w->notify_button,
      w->notify_tracks
          ? _("Track notifications: on — announces each track that starts")
          : _("Track notifications: off"));
}

void toggle_notify(AppWin *w) {
  w->notify_tracks = !w->notify_tracks;
  settings_save(w);
  update_notify_button(w);
  /* Acknowledge the new state immediately when turning it on mid-track:
   * the feature is otherwise invisible while nothing changes. */
  if (w->notify_tracks && w->player.state == PL_PLAYING)
    notify_track_changed(w);
}

char *path_key(const char *p) {
  char *r = realpath(p, NULL);
  return r ? r : g_strdup(p);
}

/* Upsert one freshly-read track into the library store (RELEASE_GOALS
 * 0.4.0 §1 "Folder registration": anything Cascara is shown is remembered,
 * playlist membership unchanged). The fingerprint comes from a stat; a
 * file that vanished between enumeration and here is simply not indexed —
 * the store keeps whatever it knew. Errors warn, never block the add.
 * Shared with the favorites star write (0.4.0 §3), which indexes the row
 * before starring a path the store has not seen yet. */
void library_index_track(AppWin *w, Track *t) {
  if (!w->lib)
    return;
  struct stat st;
  if (stat(t->path, &st) != 0)
    return;
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  m.title = t->title;
  m.artist = t->artist;
  m.album = t->album;
  m.album_artist = t->album_artist;
  m.date = t->date;
  m.genre = t->genre;
  m.track = t->track;
  m.disc = t->disc;
  m.rg_gain_db = t->rg_gain_db;
  m.duration = t->duration;
  m.mtime_us =
      (gint64)st.st_mtim.tv_sec * 1000000LL + st.st_mtim.tv_nsec / 1000;
  m.size = (gint64)st.st_size;
  GError *err = NULL;
  if (!library_upsert(w->lib, t->path, &m, &err))
    g_warning("[cascara] library upsert failed for %s: %s", t->path,
              err ? err->message : "unknown error");
  g_clear_error(&err);
}

/* add_tracks with per-path #EXTINF overrides (RELEASE_GOALS 0.2.0 §1):
 * `extinf` maps path_key() -> M3uEntry* (borrowed; NULL = no overrides).
 * A file with no title tag takes the EXTINF title as its row label; an
 * unknown metadata duration is filled from the EXTINF. Metadata always
 * wins when present. */
static void add_tracks_ext(AppWin *w, GList *paths,
                       gboolean play_first,
                       gboolean announce_dupes /* silent while restoring */,
                       GHashTable *extinf) {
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
               added == 0 ? _("Already in the playlist")
                          : _("Duplicate tracks skipped"),
               added == 0
                   ? g_strdup_printf(_("All %u track%s you added %s already "
                                       "in the playlist, so nothing was added."),
                                     dupes, dupes == 1 ? "" : "s",
                                     dupes == 1 ? "is" : "are")
                   : g_strdup_printf(_("Added %u track%s; skipped %u %s "
                                       "already in the playlist."),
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
    M3uEntry *ov = extinf ? g_hash_table_lookup(extinf, p) : NULL;
    t->title = g_strdup(tags.title ? tags.title
                                   : (ov && ov->title) ? ov->title : "");
    t->artist = g_strdup(tags.artist ? tags.artist : "");
    t->album = g_strdup(tags.album ? tags.album : "");
    t->album_artist = g_strdup(tags.album_artist ? tags.album_artist : "");
    t->date = g_strdup(tags.date ? tags.date : "");
    t->genre = g_strdup(tags.genre ? tags.genre : "");
    t->track = tags.track;
    t->disc = tags.disc;
    t->rg_gain_db = tags.rg_gain_db; /* 0.2.0 §2: baked in at pipeline build */
    meta_tags_free(&tags);
    t->duration = meta_duration_seconds(p);
    if (t->duration < 0 && ov && ov->duration >= 0)
      t->duration = ov->duration;
    /* 0.4.0 §1: every ingest path — adds, folder scans, M3U imports,
     * drops, CLI opens, session restores — lands in the store here. */
    library_index_track(w, t);
    /* 0.4.0 §3: the store owns the per-track play state (upsert never
     * touches it); a row built from disk carries it in, so tooltips and
     * smart play_count rules see the counts a restarted session already
     * holds. The upsert just ran, so the entry is there unless the store
     * is unavailable — which simply leaves the zeros. */
    if (w->lib) {
      LibraryTrack *lt = NULL;
      if (library_get(w->lib, t->path, &lt, NULL)) {
        t->play_count = lt->play_count;
        t->last_played = lt->last_played;
        library_track_free(lt);
      }
    }
    w->tracks = g_list_append(w->tracks, t);
  }
  g_list_free(fresh);
  g_hash_table_destroy(have);
  /* Live smart view: a just-added track that fails the rules never belongs
   * to the bound list (RELEASE_GOALS 0.2.0 §1). */
  if (w->smart_view)
    smart_filter_view(w);
  /* The rows are rebuilt as a whole (album groups may have moved) rather than
   * appended one by one, so a new track lands in the right album. */
  rebuild_playlist_rows(w);
  if (play_first && first_new < g_list_length(w->tracks)) {
    w->current = first_new;
    Track *t = g_list_nth_data(w->tracks, w->current);
    player_load(w, t);
    player_play(w);
    update_now_playing(w);
    notify_track_changed(w); /* first track added starts playing (0.2.0 §3) */
  }
  invalidate_queue(w); /* the permutation no longer matches the list */
  /* The playlist changed: persist it (RELEASE_GOALS §3). During a session
   * restore this write is suppressed — the restored state must not reach
   * the file until something actually changes (see session_saving_paused). */
  save_session(w);
}

void add_tracks(AppWin *w, GList *paths ,
                       gboolean play_first,
                       gboolean announce_dupes /* silent while restoring */
                       ) {
  add_tracks_ext(w, paths, play_first, announce_dupes, NULL);
}

static gboolean is_m3u_filename(const char *p) {
  char *lower = g_ascii_strdown(p, -1);
  gboolean r = g_str_has_suffix(lower, ".m3u") ||
               g_str_has_suffix(lower, ".m3u8");
  g_free(lower);
  return r;
}

/* Route a mixed batch of paths (drag-and-drop, GApplication ::open, the
 * add dialog): .m3u/.m3u8 files are parsed and their entries added
 * alongside regular files and folders, in the order given
 * (RELEASE_GOALS 0.2.0 §1 "M3U import"). Duplicate handling, metadata,
 * session persistence and row rebuilding all happen inside one
 * add_tracks call, exactly as for a manual add. */
void add_paths_or_playlists(AppWin *w, GList *paths, gboolean play_first,
                            gboolean announce_dupes) {
  GList *audio = NULL;        /* files and folders -> add_tracks */
  GHashTable *extinf = NULL;  /* path_key -> M3uEntry* (owned) */
  guint n_missing = 0;

  for (GList *l = paths; l; l = l->next) {
    char *p = l->data;
    if (!is_m3u_filename(p)) {
      audio = g_list_append(audio, p);
      continue;
    }
    guint miss = 0;
    GError *e = NULL;
    GList *entries = m3u_parse(p, &miss, &e);
    if (!entries) {
      show_alert(w, e ? _("Playlist import failed") : _("No tracks found"),
                 e ? g_strdup(e->message)
                   : g_path_get_basename(p));
      if (e)
        g_error_free(e);
      g_free(p);
      continue;
    }
    if (!extinf)
      extinf = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                     (GDestroyNotify)m3u_entry_free);
    for (GList *m = entries; m; m = m->next) {
      M3uEntry *e2 = m->data;
      char *k = path_key(e2->path);
      g_hash_table_replace(extinf, k, e2); /* entries now owned by the hash */
      audio = g_list_append(audio, g_strdup(e2->path));
    }
    /* Only the list nodes go here; the entries moved into the hash. */
    g_list_free(entries);
    n_missing += miss;
    g_free(p);
  }

  if (audio)
    add_tracks_ext(w, audio, play_first, announce_dupes, extinf);
  if (extinf)
    g_hash_table_destroy(extinf);

  if (n_missing)
    show_alert(w, _("Imported with skips"),
               g_strdup_printf(_("%u %s skipped: file not found."), n_missing,
                               n_missing == 1 ? "entry was" : "entries were"));
}

void gap_cancel(AppWin *w) {
  atomic_fetch_add(&w->player.prewarm_gen, 1);
  GstElement *stale = atomic_exchange(&w->player.prewarm_pipe, NULL);
  if (stale) {
    gst_element_set_state(stale, GST_STATE_NULL);
    g_object_unref(stale);
  }
}

void select_and_play(AppWin *w, guint index) {
  if (index >= g_list_length(w->tracks)) return;

  /* Missing-file guard (RELEASE_GOALS 0.4.0 §2 "Library view"): a row whose
   * file is gone must not hand the pipeline a path that cannot open. Toast
   * and skip forward to the next track whose file IS there — wrapping at the
   * list end, bounded so an all-missing list cannot spin. When nothing is
   * playable, stay put: the row keeps its flag until the file comes back
   * (the store clears it on the next scan that finds the file). */
  {
    guint n = g_list_length(w->tracks);
    Track *t0 = g_list_nth_data(w->tracks, index);
    if (t0 && !g_file_test(t0->path, G_FILE_TEST_IS_REGULAR)) {
      char *msg = g_strdup_printf(_(("File missing: %s")),
                                  t0->title[0] ? t0->title : t0->path);
      show_toast(w, msg);
      g_free(msg);
      guint target = G_MAXUINT;
      for (guint i = 1; i < n; i++) {
        guint cand = (index + i) % n;
        Track *tc = g_list_nth_data(w->tracks, cand);
        if (tc && g_file_test(tc->path, G_FILE_TEST_IS_REGULAR)) {
          target = cand;
          break;
        }
      }
      if (target == G_MAXUINT)
        return; /* nothing playable anywhere: stay put */
      index = target;
    }
  }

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
    select_only_row(w, row_for_track(w->playlist_box, index));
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
    notify_track_changed(w); /* RELEASE_GOALS 0.2.0 §3 */
    return;
  }

  w->current = index;
  /* move the listbox selection */
  select_only_row(w, row_for_track(w->playlist_box, index));

  Track *t = g_list_nth_data(w->tracks, index);
  player_load(w, t);
  player_play(w);
  update_now_playing(w);
  save_session(w); /* track changed: keep the session's current fresh */
  notify_track_changed(w); /* RELEASE_GOALS 0.2.0 §3 */
}

void advance(AppWin *w, int delta) {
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

gboolean replay_current_cb(gpointer user_data) {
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
  /* Repeat-one replay (RELEASE_GOALS 0.4.0 §3): an intentional re-play of
   * the whole track is a fresh audible start, so re-park the play-count
   * note the reset just freed — unlike a seek rebuffer (excluded by the
   * bullet), the user asked to hear this track again. */
  {
    Track *t = w->current != G_MAXUINT
                  ? g_list_nth_data(w->tracks, w->current) : NULL;
    if (t && t->path)
      trace_cur.note_path = g_strdup(t->path);
  }
  player_watch_bus(w, p);
  return G_SOURCE_REMOVE;
}

gboolean silent_reflip_cb(gpointer u) {
  AppWin *w = u;
  Player *p = &w->player;
  if (p->xfade_active) {
    /* Crossfade (RELEASE_GOALS 0.3.0 §4): the incoming pipeline starts at
     * volume 0 by definition, so the silent-start quirk the reflip exists
     * for applies to it unconditionally. The OUTGOING pipeline is left
     * alone: it is mid-fade and must not hiccup. The state check keeps a
     * pause inside the 150 ms window from resuming the incoming track. */
    if (p->xfade_pipe && p->state == PL_PLAYING) {
      gst_element_set_state(p->xfade_pipe, GST_STATE_PAUSED);
      gst_element_set_state(p->xfade_pipe, GST_STATE_PLAYING);
    }
    return G_SOURCE_REMOVE;
  }
  if (p->state == PL_PLAYING && p->pipeline) {
    gst_element_set_state(p->pipeline, GST_STATE_PAUSED);
    gst_element_set_state(p->pipeline, GST_STATE_PLAYING);
  }
  return G_SOURCE_REMOVE;
}

void silent_reflip_schedule(AppWin *w) {
  double v = w->volume_scale
             ? gtk_range_get_value(GTK_RANGE(w->volume_scale)) : 1.0;
  if (!w->muted && v > 0.0) return; /* audible start: leave it alone */
  g_timeout_add(150, silent_reflip_cb, w);
}

void auto_advance(AppWin *w) {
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
  /* Missing-file guard, same rule as select_and_play (0.4.0 §2): the queue
   * can hand EOS a flagged-missing row — toast and move on instead of
   * building a pipeline that cannot open. Nothing left playable falls
   * through to the stop branch below. */
  if (next >= 0) {
    guint n = g_list_length(w->tracks);
    Track *nt = g_list_nth_data(w->tracks, (guint)next);
    if (nt && !g_file_test(nt->path, G_FILE_TEST_IS_REGULAR)) {
      char *msg = g_strdup_printf(_(("File missing: %s")),
                                  nt->title[0] ? nt->title : nt->path);
      show_toast(w, msg);
      g_free(msg);
      guint target = G_MAXUINT;
      for (guint i = 1; i < n; i++) {
        guint cand = ((guint)next + i) % n;
        Track *tc = g_list_nth_data(w->tracks, cand);
        if (tc && g_file_test(tc->path, G_FILE_TEST_IS_REGULAR)) {
          target = cand;
          break;
        }
      }
      next = (target == G_MAXUINT) ? -1 : (int)target;
    }
  }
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
      player_load(w, t);
      player_play(w);
    }
    /* UI selection + labels follow the new track */
    select_only_row(w, row_for_track(w->playlist_box, w->current));
    notify_track_changed(w); /* EOS auto-advance (RELEASE_GOALS 0.2.0 §3) */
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

/* ------------------------------------------------------------------ */
/* Crossfade (RELEASE_GOALS 0.3.0 §4)                                  */
/* ------------------------------------------------------------------ */
/* The outgoing track keeps p->pipeline and the bus watch; the incoming
 * track plays silently alongside it and crossfade_tick_cb ramps both "vol"
 * elements linearly against the outgoing track's POSITION. The outgoing
 * track's EOS (player.c's bus watch) calls crossfade_finish to hand over.
 * A position-driven ramp means pause freezes it and a seek unwinds or
 * replays it smoothly — no clicks, no wall-clock bookkeeping. */

static gboolean crossfade_tick_cb(gpointer user_data) {
  AppWin *w = user_data;
  Player *p = &w->player;
  if (!p->xfade_active || !p->xfade_pipe)
    return G_SOURCE_REMOVE;

  double pos = player_position(w); /* p->pipeline is still the outgoing one */
  if (pos < 0) pos = p->xfade_start_pos; /* query hiccup: hold the ramp */
  double t = xfade_progress(pos, p->xfade_start_pos, p->xfade_span);
  if (gap_debug()) {
    static guint dbg_n = 0;
    if ((dbg_n++ % 10) == 0) {
      gint64 ipos = -1;
      gst_element_query_position(p->xfade_pipe, GST_FORMAT_TIME, &ipos);
      g_printerr("[xfade] tick: out pos=%.2fs in pos=%.2fs t=%.2f\n",
                 pos, ipos >= 0 ? (double)ipos / 1e9 : -1.0, t);
    }
  }
  /* Slider and mute are re-read every tick, so mid-fade changes apply at
   * once (the tick is the single writer within 33 ms of any user change). */
  double target = w->volume_scale
                  ? gtk_range_get_value(GTK_RANGE(w->volume_scale))
                  : w->volume;
  g_object_set(p->volume, "volume", target * (1.0 - t),
               "mute", w->muted, NULL);
  g_object_set(p->xfade_vol, "volume", target * t,
               "mute", w->muted, NULL);
  return G_SOURCE_CONTINUE;
}

void crossfade_begin(AppWin *w) {
  Player *p = &w->player;
  if (p->xfade_active || !p->pipeline)
    return;

  /* Rules (crossfade.h): setting off, a single track, repeat-one, or the
   * last track with repeat off — no fade. Deliberately does NOT call
   * pick_next(): that consumes a shuffle-queue entry, and the incoming
   * index comes from the prewarm request anyway. */
  if (!xfade_should_run((int)g_list_length(w->tracks), (int)w->current,
                        (int)w->repeat_mode, (int)w->shuffle, w->crossfade_s))
    return;

  /* The incoming pipeline must be the pre-rolled one (the 0.1.0 §1 gapless
   * machinery); when it is not ready yet, this transition simply stays
   * gapless. */
  GstElement *warm = atomic_load(&p->prewarm_pipe);
  if (!warm)
    return;

  /* The incoming track must cover the whole fade window, or its tail would
   * run out while the outgoing track is still fading. Skip in that case
   * (the prewarm stays claimable for the ordinary gapless EOS switch). */
  double dur = player_duration(w);
  double pos = player_position(w);
  if (pos < 0)
    return;
  double span = (dur > pos) ? dur - pos : w->crossfade_s;
  if (span < 0.05) span = 0.05; /* degenerate: the EOS is imminent anyway */
  gint64 in_dur = 0;
  if (gst_element_query_duration(warm, GST_FORMAT_TIME, &in_dur) &&
      in_dur > 0 && (double)in_dur / 1e9 < span) {
    if (gap_debug())
      g_printerr("[xfade] skipped: incoming track (%.1fs) is shorter than "
                 "the %.1fs fade window\n", (double)in_dur / 1e9, span);
    return;
  }

  /* Claim it: the index must be the one prewarm_start recorded. */
  warm = gap_claim_prewarm(w, p->prewarm_index);
  if (!warm)
    return;
  p->xfade_index = p->prewarm_index;
  p->xfade_start_pos = pos;
  p->xfade_span = span;
  p->xfade_active = TRUE;

  /* Start silently, then ramp. The incoming pipeline's bus is not watched
   * until the hand-over (player.c keeps one bus per Player); an error in
   * the fade window is vanishingly rare and the track restarts on the next
   * transition if it is broken. */
  p->xfade_vol = gst_bin_get_by_name(GST_BIN(warm), "vol");
  g_object_set(p->xfade_vol, "volume", 0.0, "mute", w->muted, NULL);
  gst_element_set_state(warm, GST_STATE_PLAYING);
  p->xfade_pipe = warm;
  p->xfade_tick = g_timeout_add(33, crossfade_tick_cb, w);
  /* The incoming track is silent by definition for the whole fade window
   * (it starts at volume 0): give it the same silent-start reflip the main
   * pipeline gets, or on stacks with the silent-start quirk it never
   * actually renders (position frozen, no EOS — seen 2026-12 on this
   * machine's pulse stack). */
  g_timeout_add(150, silent_reflip_cb, w);
  if (gap_debug()) {
    GstState ost = GST_STATE_VOID_PENDING;
    gst_element_get_state(p->pipeline, &ost, NULL, GST_CLOCK_TIME_NONE);
    g_printerr("[xfade] fade began: %.2fs window from position %.2fs, "
               "incoming track %u (out pipe=%p state=%d, in pipe=%p)\n",
               span, pos, p->xfade_index, (void *)p->pipeline, (int)ost,
               (void *)warm);
  }
}

void crossfade_finish(AppWin *w) {
  Player *p = &w->player;
  if (!p->xfade_active)
    return;
  if (p->xfade_tick) {
    g_source_remove(p->xfade_tick);
    p->xfade_tick = 0;
  }
  /* Take the incoming pipeline before the generic teardown: player_destroy
   * would otherwise drop it as part of the fade state. */
  GstElement *incoming = p->xfade_pipe;
  p->xfade_pipe = NULL;
  p->xfade_vol = NULL;
  p->xfade_active = FALSE;
  guint idx = p->xfade_index;
  w->current = idx;

  player_destroy(p); /* detach the outgoing bus, tear the outgoing track down */
  trace_reset(&trace_cur); /* first_us now tracks the incoming track */
  player_attach(w, incoming, &trace_cur); /* bus watch + volume/mute from UI */
  p->state = PL_PLAYING; /* incoming has been PLAYING since the fade began */
  if (gap_debug()) {
    gint64 qpos = -1; GstState st = GST_STATE_VOID_PENDING;
    gst_element_query_position(incoming, GST_FORMAT_TIME, &qpos);
    gst_element_get_state(incoming, &st, NULL, GST_CLOCK_TIME_NONE);
    g_printerr("[xfade] post-hand-over: pipe=%p state=%d pos=%.2fs\n",
               (void *)incoming, (int)st, qpos >= 0 ? (double)qpos / 1e9 : -1.0);
  }

  /* UI selection + labels follow the incoming track (same contract as
   * auto_advance's EOS path). */
  select_only_row(w, row_for_track(w->playlist_box, idx));
  update_now_playing(w);
  notify_track_changed(w); /* the hand-over counts as a track change (§3) */
  save_session(w);
  if (gap_debug())
    g_printerr("[xfade] hand-over complete: track %u is now current\n", idx);
}

void toggle_play_pause(AppWin *w) {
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

gboolean x11_available(void) {
  const char *name = gdk_display_get_name(gdk_display_get_default());
  return name != NULL && name[0] == ':';
}

GdkSurface *x11_surface_of(GtkWidget *win) {
  /* GtkWindow implements GtkNative; the header ships no cast macro. */
  return x11_available() ? gtk_native_get_surface((GtkNative *)win) : NULL;
}

/* GDK deprecated its raw X11 accessors in 4.18 and offers no replacement;
 * the X11 backend itself is slated for removal in GTK 5. These two
 * functions are the only place the app touches X11 (window geometry on a
 * reparenting WM), they are guarded by x11_available() so they never run
 * on Wayland, and until GTK 5 there is no other way to do it — hence the
 * scoped pragma instead of rewritten code. */
#ifdef CASCARA_HAVE_X11
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

gboolean x11_window_position(GtkWidget *win, int *x, int *y) {
  GdkSurface *s = x11_surface_of(win);
  if (!s) return FALSE;
  Display *dpy = gdk_x11_display_get_xdisplay(gdk_display_get_default());
  Window child;
  XTranslateCoordinates(dpy, gdk_x11_surface_get_xid(s),
                        DefaultRootWindow(dpy), 0, 0, x, y, &child);
  return TRUE;
}

void x11_window_move_to(GtkWidget *win, int x, int y) {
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

#pragma GCC diagnostic pop
#else
/* Built without libX11 (a Flatpak SDK may not ship libx11-dev, and the
 * X11 symbols would otherwise fail the link): position handling degrades
 * to size-only — exactly the Wayland behavior — instead of not building. */
gboolean x11_window_position(GtkWidget *win, int *x, int *y) {
  (void)win; (void)x; (void)y;
  return FALSE;
}

void x11_window_move_to(GtkWidget *win, int x, int y) {
  (void)win; (void)x; (void)y;
}
#endif



void settings_load(AppWin *w) {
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
    /* Track-change notifications (RELEASE_GOALS 0.2.0 §3): ON by default —
     * the opposite polarity from loudnorm, so a missing key must read back
     * as TRUE. get_boolean reports the missing key through the error; keep
     * the built-in default in that case. */
    {
      GError *ne = NULL;
      gboolean nt = g_key_file_get_boolean(kf, "playback", "track-notifications", &ne);
      w->notify_tracks = ne ? TRUE : nt;
      g_clear_error(&ne);
    }
    /* Crossfade (RELEASE_GOALS 0.3.0 §4): overlap in seconds, 0-10, 0 = off
     * (the default). A missing or out-of-range key reads back as off. */
    {
      GError *xe = NULL;
      double xf = g_key_file_get_double(kf, "playback", "crossfade-seconds", &xe);
      w->crossfade_s = (!xe && xf >= 0.0 && xf <= 10.0) ? xf : 0.0;
      g_clear_error(&xe);
    }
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

void settings_save(AppWin *w) {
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
  g_key_file_set_boolean(kf, "playback", "track-notifications", w->notify_tracks);
  g_key_file_set_double(kf, "playback", "crossfade-seconds", w->crossfade_s);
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
/* The registered-folders mirror (RELEASE_GOALS 0.4.0 §4              */
/* "Corrupt-store resilience")                                       */
/* ------------------------------------------------------------------ */
/*
 * A refused store takes its folders table with it, and the store is the
 * only other home for that list — so the list also lives in its own file,
 * cascara/library-folders.ini beside settings.ini (its own file because
 * settings_save() rewrites settings.ini from scratch and would drop any
 * group added to it). Every registration change rewrites it; main.c reads
 * it when library_open() was refused and a fresh store was built, and
 * replays the registrations before the launch rescan runs.
 */
static char *library_mirror_path(void) {
  const char *xdg = g_getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "library-folders.ini", NULL);
  return g_build_filename(g_get_user_config_dir(), "cascara",
                          "library-folders.ini", NULL);
}

void library_mirror_save(GPtrArray *folders) {
  char *path = library_mirror_path();
  char *dir = g_path_get_dirname(path);
  if (g_mkdir_with_parents(dir, 0755) < 0 &&
      !g_file_test(dir, G_FILE_TEST_IS_DIR)) {
    g_free(dir);
    g_free(path);
    return; /* not fatal: the mirror just won't survive a store loss */
  }
  g_free(dir);
  GKeyFile *kf = g_key_file_new();
  const char **arr = NULL;
  if (folders && folders->len > 0) {
    arr = g_new(const char *, folders->len + 1);
    for (guint i = 0; i < folders->len; i++)
      arr[i] = folders->pdata[i];
    arr[folders->len] = NULL;
  }
  g_key_file_set_string_list(kf, "mirror", "folders", arr,
                             folders ? folders->len : 0);
  g_free(arr); /* the strings inside are borrowed from `folders` */
  char *data = g_key_file_to_data(kf, NULL, NULL);
  if (data) {
    g_file_set_contents(path, data, -1, NULL); /* best effort */
    g_free(data);
  } else {
    g_key_file_free(kf);
    g_free(path);
    return;
  }
  g_key_file_free(kf);
  g_free(path);
}

GPtrArray *library_mirror_load(void) {
  char *path = library_mirror_path();
  GKeyFile *kf = g_key_file_new();
  if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
    g_key_file_free(kf);
    g_free(path);
    return NULL;
  }
  gsize n = 0;
  gchar **list = g_key_file_get_string_list(kf, "mirror", "folders", &n,
                                            NULL);
  GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
  for (gsize i = 0; list && i < n; i++)
    g_ptr_array_add(out, g_strdup(list[i]));
  g_strfreev(list);
  g_key_file_free(kf);
  g_free(path);
  return out;
}

/* Rewrite the mirror from the store — called after every registration
 * change so the mirror never lags the store. */
static void library_mirror_refresh(AppWin *w) {
  if (!w->lib)
    return;
  GPtrArray *folders = library_list_folders(w->lib, NULL);
  library_mirror_save(folders);
  g_ptr_array_free(folders, TRUE);
}

gboolean on_tick(gpointer user_data) {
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

  /* Play-count note (RELEASE_GOALS 0.4.0 §3 "Play counts & last played"):
   * player_attach() parked the playing file's path in the trace; the
   * streaming probe stamped first_us when its first buffer passed the
   * volume element. Both true AND the player PLAYING (a session-restored
   * track sits PAUSED until the user resumes — preroll alone is not
   * audible, and its resume is the audible start): the track has just
   * become actually audible, so consume the note — exactly once per
   * audible start. Prewarm builds park no note (the worker attaches no
   * probe), seeks and rebuffers re-fire nothing (the note is consumed and
   * first_us stays set), and a repeat-one replay resets the trace without
   * re-parking. The store write, the row tooltips and the live Track
   * fields all happen in play_note_audible() (playlist.c). */
  if (trace_cur.note_path && atomic_load(&trace_cur.first_us) >= 0 &&
      w->player.state == PL_PLAYING) {
    char *note = trace_cur.note_path;
    trace_cur.note_path = NULL;
    play_note_audible(w, note);
    g_free(note);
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
   * nothing and needs no urisourcebin restructure.
   * With crossfade on (RELEASE_GOALS 0.3.0 §4) the margin widens to
   * crossfade_s + 2 s so the incoming pipeline is pre-rolled before the
   * fade window opens. */
  double prewarm_margin = PREWARM_MARGIN;
  if (w->crossfade_s + 2.0 > prewarm_margin)
    prewarm_margin = w->crossfade_s + 2.0;
  /* Not while a crossfade is active: the claimed incoming track IS the
   * next track, and re-prewarming it would build a duplicate pipeline that
   * player_destroy then drops at the hand-over (seen under ASan: the
   * transition after the hand-over lost its prewarm entirely). */
  if (w->player.state == PL_PLAYING && dur > 0 && pos >= 0 &&
      !w->player.xfade_active &&
      dur - pos <= prewarm_margin && !atomic_load(&w->player.prewarm_active) &&
      !gap_prewarm_ready(w))
    prewarm_start(w);

  /* Crossfade trigger (RELEASE_GOALS 0.3.0 §4): once the outgoing track is
   * inside the fade window, start the incoming track silently beside it and
   * ramp both gains. crossfade_begin() re-checks the rules and the
   * prewarm's readiness; when it declines, the transition plays gapless
   * exactly as before. */
  if (w->player.state == PL_PLAYING && w->crossfade_s > 0 &&
      !w->player.xfade_active && dur > 0 && pos >= 0 &&
      dur - pos <= w->crossfade_s)
    crossfade_begin(w);
  return G_SOURCE_CONTINUE;
}

void on_repeat_clicked(GtkButton *b, gpointer u) { (void)b; cycle_repeat(u); }

void on_shuffle_clicked(GtkButton *b, gpointer u) { (void)b; toggle_shuffle(u); }

void on_mute_clicked(GtkButton *b, gpointer u) { (void)b; toggle_mute(u); }

void on_loudnorm_clicked(GtkButton *b, gpointer u) { (void)b; toggle_loudnorm(u); }

void on_notify_clicked(GtkButton *b, gpointer u) { (void)b; toggle_notify(u); }

void on_group_clicked(GtkButton *b, gpointer u) { (void)b; toggle_group_by_album(u); }

void on_sort_clicked(GtkButton *b, gpointer u) {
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

void on_seek_changed(GtkAdjustment *adj, gpointer user_data) {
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

/* see build_window(): keeps the tag-toolbar button pointers NULL once the
 * buttons are gone, so the gates' NULL guards cover the teardown window. */
static void on_tag_button_destroyed(GtkWidget *btn, gpointer user_data) {
  AppWin *w = user_data;
  if (w->tagedit_button == btn)
    w->tagedit_button = NULL;
  if (w->guess_button == btn)
    w->guess_button = NULL;
}

void on_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer user_data) {
  (void)box;
  AppWin *w = user_data;
  update_tagedit_button(w); /* the selection moved: re-gate the toolbar buttons */
  update_guess_button(w);
  RowRef *r = row_ref(GTK_WIDGET(row));
  if (!r || r->header) return;
  /* Building a multi-selection (Ctrl+click, RELEASE_GOALS 0.3.0 §2) must not
   * drag the now-playing marker around: "current" follows a lone selection,
   * which is the single-track case exactly as before the bulk editor. */
  GList *sel = gtk_list_box_get_selected_rows(GTK_LIST_BOX(w->playlist_box));
  guint n_sel = g_list_length(sel);
  g_list_free(sel); /* the rows themselves are owned by the list box */
  if (n_sel > 1) return;
  w->current = r->track;
  update_now_playing(w); /* re-marks the list */
}

void on_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer user_data) {
  (void)box;
  AppWin *w = user_data;
  RowRef *r = row_ref(GTK_WIDGET(row));
  if (!r || r->header) return;
  select_and_play(w, r->track);
}

void on_search_changed(GtkEntry *entry, gpointer user_data) {
  AppWin *w = user_data;
  /* The GtkEditable text API, not the entry-specific one: gtk_entry_get_text
   * is gone from current GTK 4 headers, gtk_editable_get_text is the
   * available-in-all spelling and works on every GTK 4 version. */
  set_filter(w, gtk_editable_get_text(GTK_EDITABLE(entry)));
  rebuild_playlist_rows(w); /* also refreshes the N-of-M count label */
}

void on_search_icon_press(GtkEntry *entry, GtkEntryIconPosition pos,
                                 GdkEvent *event, gpointer user_data) {
  (void)event; (void)user_data;
  if (pos == GTK_ENTRY_ICON_SECONDARY)
    gtk_editable_set_text(GTK_EDITABLE(entry), ""); /* "changed" -> refilter */
}

void on_search_activate(GtkEntry *entry, gpointer user_data) {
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

gboolean on_search_key_pressed(GtkEventControllerKey *ctl, guint keyval,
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

void on_remove_clicked(GtkButton *b, gpointer user_data) {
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
    /* Unlink first, then release the whole Track: free_track frees the seven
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

void free_track(gpointer p) {
  Track *t = p;
  if (!t) return;
  g_free(t->path); g_free(t->title); g_free(t->artist);
  g_free(t->album); g_free(t->album_artist); g_free(t->date);
  g_free(t->genre);
  g_free(t);
}

void clear_live_playlist(AppWin *w) {
  seek_cancel(w);
  player_destroy(&w->player);
  g_list_free_full(w->tracks, free_track);
  w->tracks = NULL;
  w->current = G_MAXUINT;
  /* Leaving whatever list was showing, the Favorites and Library views go
   * with it (their show functions re-arm the flags right after the clear). */
  w->favorites_view = FALSE;
  w->library_view = FALSE;
  /* The browser node view goes with it (0.4.0 §2). browser_bound dies the
   * same way: the view's rows are copies, the tree itself is untouched. */
  w->browser_view = FALSE;
  g_clear_pointer(&w->browser_desc, g_free);
  w->browser_bound = NULL;
  invalidate_queue(w);
  rebuild_playlist_rows(w); /* empties the listbox, drops the album groups */
  gtk_adjustment_set_value(w->pos_adj, 0);
  gtk_label_set_text(GTK_LABEL(w->time_label), "0:00");
  gtk_label_set_text(GTK_LABEL(w->total_label), "--:--");
  update_now_playing(w);
}

void on_clear_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  clear_live_playlist(w);
  /* An empty playlist is a session state too: saving it here means the next
   * launch restores nothing instead of the pre-clear list (RELEASE_GOALS §3).
   * While bound to a named playlist the dual-write empties that group too —
   * the playlist stays bound; adding tracks again refills it. */
  save_session(w);
}

gboolean has_audio_extension(const char *name) {
  const char *dot = strrchr(name, '.');
  if (!dot || !dot[1]) return FALSE; /* no extension at all */
  dot++;
  for (int i = 0; AUDIO_EXTS[i]; i++)
    if (g_ascii_strcasecmp(dot, AUDIO_EXTS[i]) == 0) return TRUE;
  return FALSE;
}

char *audio_ext_list(void) {
  GString *s = g_string_new(NULL);
  for (int i = 0; AUDIO_EXTS[i]; i++) {
    if (i) g_string_append(s, ", ");
    g_string_append_printf(s, ".%s", AUDIO_EXTS[i]);
  }
  return g_string_free(s, FALSE);
}

int natural_path_cmp(gconstpointer va, gconstpointer vb) {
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

gboolean collect_audio_files(GFile *dir, GList **paths) {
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

/* ------------------------------------------------------------------ */
/* Library browser (RELEASE_GOALS 0.4.0 §2)                           */
/* ------------------------------------------------------------------ */

/* The two decisions the goal item asks to be made and recorded:
 *
 * - SIDE PANE, not a popover. The playlists picker already learned the
 *   hard way that a popover anchored mid-window is height-capped (its
 *   comment in build_window), and a browser tree is exactly the kind of
 *   list that collapses under that cap. The pane is a fixed-width column
 *   beside the playlist area (an HBox, not a GtkPaned — the goal asks for
 *   a toggle, not drag-resize, and a fixed width keeps the window's
 *   minimum-size story honest the way the controls row does), toggled by
 *   the header row's "Browser" button with the mode-active pattern.
 *
 * - EXPANDER LIST, not GtkColumnView. GTK4 has no tree widget, but the
 *   house list pattern is a GtkListBox of GtkListBoxRows (the playlist
 *   itself, the picker, every dialog list), and the browser needs none of
 *   ColumnView's machinery — one text column plus a count, one selection,
 *   one pointer of per-node data. Artist rows carry a pan-end/pan-down
 *   triangle button; expanding inserts that artist's album rows (one
 *   indent step in) right after it in the same list box, so there is a
 *   single selection model, a single scroll, and the existing row CSS.
 *   Rebuilding the tree collapses every artist (the old expansion state
 *   points at freed nodes).
 *
 * The tree itself (browser.c) is pure data over library_list_all — the
 * same rows the Library view binds — so node counts cannot drift from the
 * store, and the album-artist-preferred grouping matches the grouped
 * playlist by construction. Refresh points: the first show (lazy build),
 * every applied scan job, and the manager's unregister / remove-missing
 * actions (the store's other write paths). A bound node view is NOT
 * re-bound on refresh — the scan's row mirroring (scan_refresh_tracks)
 * keeps live rows honest, and re-binding would stop playback. */

static void browser_populate(AppWin *w);
static GtkWidget *browser_node_row(const BrowserNode *node, gboolean artist,
                                   int indent, AppWin *w);

/* Synthetic bucket labels, translated at display time (browser.c keeps
 * plain literals — it is pure data, out of xgettext's reach). */
static const char *browser_synthetic_label(BrowserNodeKind kind) {
  switch (kind) {
    case BROWSE_ARTIST:
      return _(("(no artist)"));
    case BROWSE_ALBUM:
      return _(("(no album)"));
    case BROWSE_GENRE:
      return _(("(no genre)"));
    case BROWSE_YEAR:
      return _(("(no year)"));
  }
  return "";
}

static const char *browser_node_label(const BrowserNode *n) {
  return n->synthetic ? browser_synthetic_label(n->kind) : n->name;
}

/* Triangle click: expand inserts the artist's album rows right after the
 * artist row; collapse removes them again. The inserted set is tracked on
 * the artist row so collapse finds exactly what expand added. */
static void on_browser_expand_clicked(GtkButton *tri, gpointer user_data) {
  AppWin *w = user_data;
  GtkWidget *row = g_object_get_data(G_OBJECT(tri), "browser-row");
  if (!row || !w->browser_box)
    return;
  gboolean expanded =
      GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "browser-expanded"));
  if (!expanded) {
    BrowserNode *node = g_object_get_data(G_OBJECT(row), "browser-node");
    GList *kids = NULL;
    guint idx = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(row)) + 1;
    for (guint i = 0; node && i < node->children->len; i++) {
      GtkWidget *kid = browser_node_row(node->children->pdata[i], FALSE, 22, w);
      gtk_list_box_insert(GTK_LIST_BOX(w->browser_box), kid, idx++);
      kids = g_list_prepend(kids, kid);
    }
    g_object_set_data(G_OBJECT(row), "browser-kids", kids);
    g_object_set_data(G_OBJECT(row), "browser-expanded", GINT_TO_POINTER(TRUE));
    gtk_button_set_icon_name(GTK_BUTTON(tri), "pan-down-symbolic");
  } else {
    GList *kids = g_object_get_data(G_OBJECT(row), "browser-kids");
    for (GList *l = kids; l; l = l->next)
      gtk_list_box_remove(GTK_LIST_BOX(w->browser_box), GTK_WIDGET(l->data));
    g_list_free(kids);
    g_object_set_data(G_OBJECT(row), "browser-kids", NULL);
    g_object_set_data(G_OBJECT(row), "browser-expanded", GINT_TO_POINTER(FALSE));
    gtk_button_set_icon_name(GTK_BUTTON(tri), "pan-end-symbolic");
  }
}

/* A non-selectable section header ("Artists", "Genres", "Years"). */
static GtkWidget *browser_section_row(const char *title) {
  GtkWidget *row = gtk_list_box_row_new();
  gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
  GtkWidget *lbl = gtk_label_new(title);
  gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
  gtk_widget_add_css_class(lbl, "browser-section");
  gtk_widget_set_margin_start(lbl, 10);
  gtk_widget_set_margin_top(lbl, 10);
  gtk_widget_set_margin_bottom(lbl, 2);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), lbl);
  return row;
}

/* A non-selectable message row (empty store, unreadable store). */
static void browser_message_row(GtkWidget *box, const char *text) {
  GtkWidget *row = gtk_list_box_row_new();
  gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
  GtkWidget *lbl = gtk_label_new(text);
  gtk_widget_add_css_class(lbl, "browser-empty");
  gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
  gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
  gtk_widget_set_margin_start(lbl, 10);
  gtk_widget_set_margin_end(lbl, 10);
  gtk_widget_set_margin_top(lbl, 8);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), lbl);
  gtk_list_box_append(GTK_LIST_BOX(box), row);
}

/* A node row: [triangle][name][count]. Artists carry the pan-end button
 * that inserts/removes their album rows; album, genre and year rows are
 * the same row without the triangle (albums sit one indent step in). The
 * borrowed node pointer rides on the row as its selection payload. */
static GtkWidget *browser_node_row(const BrowserNode *node, gboolean artist,
                                   int indent, AppWin *w) {
  GtkWidget *row = gtk_list_box_row_new();
  g_object_set_data(G_OBJECT(row), "browser-node", (gpointer)node);
  GtkWidget *hb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_margin_start(hb, 8 + indent);
  gtk_widget_set_margin_top(hb, 2);
  gtk_widget_set_margin_bottom(hb, 2);
  gtk_widget_set_margin_end(hb, 8);
  if (artist) {
    GtkWidget *tri = gtk_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(tri), "pan-end-symbolic");
    gtk_widget_add_css_class(tri, "browser-triangle");
    gtk_widget_set_valign(tri, GTK_ALIGN_CENTER);
    gtk_widget_set_focusable(tri, FALSE); /* one tab stop for the panel, not
                                            * one per artist */
    gtk_widget_set_tooltip_text(tri, _(("Show the albums under this artist")));
    g_object_set_data(G_OBJECT(tri), "browser-row", row);
    g_signal_connect(tri, "clicked", G_CALLBACK(on_browser_expand_clicked), w);
    gtk_box_append(GTK_BOX(hb), tri);
  }
  GtkWidget *name = gtk_label_new(browser_node_label(node));
  gtk_label_set_xalign(GTK_LABEL(name), 0.0);
  gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand(name, TRUE);
  char *tip =
      g_strdup_printf(_(("Bind the playlist to this node — %" G_GINT64_FORMAT
                         " track%s")),
                      node->count, node->count == 1 ? "" : "s");
  gtk_widget_set_tooltip_text(name, tip);
  g_free(tip);
  gtk_box_append(GTK_BOX(hb), name);
  GtkWidget *count = gtk_label_new(NULL);
  char *ctxt = g_strdup_printf(G_GINT64_FORMAT, node->count);
  gtk_label_set_text(GTK_LABEL(count), ctxt);
  g_free(ctxt);
  gtk_widget_add_css_class(count, "browser-count");
  gtk_box_append(GTK_BOX(hb), count);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), hb);
  return row;
}

/* Selecting a node binds the main list to that node's tracks — the §2
 * core. Selecting the already-bound node is a no-op: the rebind would
 * restart playback for nothing (row-activated lands here too, so a
 * double-click on the bound node does nothing either). */
static void on_browser_row_selected(GtkListBox *box, GtkListBoxRow *row,
                                    gpointer user_data) {
  (void)box;
  AppWin *w = user_data;
  const BrowserNode *node =
      row ? g_object_get_data(G_OBJECT(row), "browser-node") : NULL;
  if (!node)
    return; /* a section header or message row carries none */
  if (w->browser_view && w->browser_bound == node)
    return;
  browser_bind_node(w, node);
}

static void on_browser_toggled(GtkButton *btn, gpointer user_data) {
  AppWin *w = user_data;
  gboolean show = !gtk_widget_get_visible(w->browser_panel);
  gtk_widget_set_visible(w->browser_panel, show);
  if (show && !w->browser_tree)
    browser_populate(w); /* the first show builds; refresh hooks keep it
                          * current from then on (see browser_refresh) */
  if (show)
    gtk_widget_add_css_class(GTK_WIDGET(btn), "mode-active");
  else
    gtk_widget_remove_css_class(GTK_WIDGET(btn), "mode-active");
}

/* (Re)build the panel's rows from the store. Collapses every artist: the
 * tree is new, so the old expansion state points at freed nodes. */
static void browser_populate(AppWin *w) {
  GtkWidget *box = w->browser_box;
  if (!box)
    return;
  /* Dispose the old rows first — their "browser-node" data points into
   * the tree that is about to be freed. (This GTK dropped
   * gtk_container_get_children: iterate with the widget API, the same way
   * rebuild_playlist_rows does.) */
  for (GtkWidget *c = gtk_widget_get_first_child(box); c;) {
    GtkWidget *next = gtk_widget_get_next_sibling(c);
    gtk_list_box_remove(GTK_LIST_BOX(box), c);
    c = next;
  }
  gtk_list_box_unselect_all(GTK_LIST_BOX(box));
  BrowserTree *old = w->browser_tree;
  w->browser_tree = NULL;
  w->browser_bound = NULL; /* the old node pointers died with the tree */
  browser_tree_free(old);

  GError *err = NULL;
  GPtrArray *arr = w->lib ? library_list_all(w->lib, &err) : NULL;
  if (!arr) {
    browser_message_row(box,
                        w->lib ? _(("Could not read the library"))
                               : _(("Library store unavailable.")));
    g_clear_error(&err);
    return;
  }
  w->browser_tree = browser_build(arr);
  g_ptr_array_free(arr, TRUE);
  BrowserTree *tree = w->browser_tree;

  gint64 total = 0;
  for (guint i = 0; i < tree->artists->len; i++)
    total += ((BrowserNode *)tree->artists->pdata[i])->count;
  if (!total) {
    browser_message_row(
        box, _(("Nothing indexed yet — register a music folder with the "
                "Library button")));
    return;
  }

  /* Empty facets get no header — a "Genres" title over nothing reads as
   * broken, and the store says which facets exist. */
  if (tree->artists->len) {
    gtk_list_box_append(GTK_LIST_BOX(box), browser_section_row(_(("Artists"))));
    for (guint i = 0; i < tree->artists->len; i++)
      gtk_list_box_append(GTK_LIST_BOX(box), browser_node_row(tree->artists->pdata[i], TRUE,
                                                0, w));
  }
  if (tree->genres->len) {
    gtk_list_box_append(GTK_LIST_BOX(box), browser_section_row(_(("Genres"))));
    for (guint i = 0; i < tree->genres->len; i++)
      gtk_list_box_append(GTK_LIST_BOX(box), browser_node_row(tree->genres->pdata[i], FALSE,
                                                0, w));
  }
  if (tree->years->len) {
    gtk_list_box_append(GTK_LIST_BOX(box), browser_section_row(_(("Years"))));
    for (guint i = 0; i < tree->years->len; i++)
      gtk_list_box_append(GTK_LIST_BOX(box), browser_node_row(tree->years->pdata[i], FALSE,
                                                0, w));
  }
  if (gap_debug())
    g_printerr("[browser] populated: %u artists, %u genres, %u years, "
               "%" G_GINT64_FORMAT " tracks\n",
               tree->artists->len, tree->genres->len, tree->years->len, total);
}

/* Refresh after a store change (§2 DoD "nodes refresh after a rescan").
 * Lazy: nothing built and nothing shown means nothing to refresh — the
 * first show builds. Once built, the tree stays current even while
 * hidden, so showing the pane later never flashes stale counts. The bound
 * node view is deliberately NOT re-bound here (playback would stop); the
 * scan's row mirroring keeps live rows honest. */
static void browser_refresh(AppWin *w) {
  if (!w->browser_box)
    return;
  if (w->browser_tree || gtk_widget_get_visible(w->browser_panel))
    browser_populate(w);
}

/* The side pane itself: a fixed-width column, hidden until the toolbar
 * toggle shows it. Built during build_window's assembly. */
static GtkWidget *build_browser_panel(AppWin *w) {
  GtkWidget *panel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_size_request(panel, 232, -1);
  gtk_widget_add_css_class(panel, "browser-panel");

  GtkWidget *title = gtk_label_new(_(("Library browser")));
  gtk_widget_add_css_class(title, "browser-title");
  gtk_label_set_xalign(GTK_LABEL(title), 0.0);
  gtk_widget_set_margin_start(title, 4);
  gtk_box_append(GTK_BOX(panel), title);

  w->browser_box = gtk_list_box_new();
  /* BROWSE keeps the selection when rows are removed under it (collapse). */
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(w->browser_box),
                                  GTK_SELECTION_BROWSE);
  g_signal_connect(w->browser_box, "row-selected",
                   G_CALLBACK(on_browser_row_selected), w);
  g_signal_connect(w->browser_box, "row-activated",
                   G_CALLBACK(on_browser_row_selected), w);
  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), w->browser_box);
  gtk_box_append(GTK_BOX(panel), scroll);

  gtk_widget_set_visible(panel, FALSE);
  return panel;
}

/* ------------------------------------------------------------------ */
/* Library scan (RELEASE_GOALS 0.4.0 §1 "Folder registration")        */
/* ------------------------------------------------------------------ */

/* Background folder scan (RELEASE_GOALS 0.4.0 §1 "Incremental scan").
 *
 * A job carries one registered folder through three phases, none of them
 * blocking the UI:
 *
 *   1. enqueue (main): snapshot the store's side of the folder
 *      (library_scan_snapshot — one prefix query, no metadata reads).
 *   2. worker (thread): enumerate the disk side (collect_audio_files —
 *      the add-folder mechanism, AUDIO_EXTS, recursive), stat + normalize
 *      every file into a found fingerprint set, diff via
 *      library_scan_plan(), and read metadata for exactly what the plan
 *      says to index. Progress lands in the job's atomics.
 *   3. apply (main, via g_idle_add): library_apply_scan() writes the
 *      whole result in one batched transaction — the store handle stays
 *      main-thread-only (library.h) — then the live playlist rows whose
 *      files changed are refreshed, and the dialog reports.
 *
 * Invariants: vanished files are flagged missing, never deleted (the
 * store's rows outlive the files; playlists keep their entries); an
 * unregistered-mid-scan folder's results are dropped, so nothing writes
 * rows back for a folder nobody tracks; one job runs at a time and the
 * same folder is never queued twice; library_scan_shutdown() flushes a
 * finished job's writes even after the main loop has stopped. */

typedef struct {
  AppWin *w;
  char *folder;       /* owned; the registered folder as stored */
  GHashTable *stored; /* owned snapshot: char* -> LibraryScanEntry* */

  /* progress — the worker writes, the main-thread timer reads */
  _Atomic gint64 done;
  _Atomic gint64 total;
  _Atomic int phase;       /* 0 = enumerate/stat, 1 = read metadata */
  _Atomic int worker_done; /* 1 once the worker thread has finished */

  /* results — produced by the worker, consumed by apply */
  GPtrArray *recs;   /* LibraryScanRec* (library_scan_rec_free) */
  GPtrArray *unflag; /* char* (g_free) */
  GPtrArray *flag;   /* char* (g_free) */
  gboolean failed;    /* folder unreadable: no result, report only */
  gboolean cancelled; /* shutdown mid-scan: partial, discard */
} LibScanJob;

/* Main-thread state. Jobs run strictly sequentially — one worker at a
 * time keeps the progress bar honest and the store writes ordered. */
static GQueue *libscan_pending;      /* LibScanJob*, lazily created */
static LibScanJob *libscan_running;  /* non-NULL while the worker lives */
static _Atomic int libscan_quit;     /* shutdown requested */
static guint libscan_progress_timer; /* main-context source, 0 = none */

/* When this launch's rescan was scheduled (µs epoch; first schedule only).
 * The E2E probes compare the store's own last_scan stamps against it to
 * tell "the launch scan already ran" from "the enqueue idle has not run
 * yet": a cold first loop can block the main context for seconds (portal
 * and Mesa init), and once it unblocks an already-expired probe timeout
 * can dispatch before the idle — the probes would then read an empty store
 * and the launch scan would die with the probe's quit. */
static gint64 rescan_arm_us;

static void library_dialog_status(GtkWidget *win, const char *text);
static void library_dialog_populate(AppWin *w, GtkWidget *win);
static void library_dialog_update_totals(AppWin *w, GtkWidget *win);
static gboolean libscan_apply(gpointer data);
static gpointer libscan_worker(gpointer data);
static gboolean libscan_progress_cb(gpointer data);
static void libscan_start_next(void);
static void libscan_job_finish(LibScanJob *job);
static gboolean libscan_folder_busy(const char *folder);
static gboolean libscan_enqueue(AppWin *w, const char *folder);

static GQueue *libscan_queue(void) {
  if (!libscan_pending)
    libscan_pending = g_queue_new();
  return libscan_pending;
}

static void libscan_job_free(LibScanJob *job) {
  if (!job)
    return;
  g_free(job->folder);
  if (job->stored)
    g_hash_table_destroy(job->stored);
  if (job->recs)
    g_ptr_array_free(job->recs, TRUE);
  if (job->unflag)
    g_ptr_array_free(job->unflag, TRUE);
  if (job->flag)
    g_ptr_array_free(job->flag, TRUE);
  g_free(job);
}

static gboolean libscan_folder_busy(const char *folder) {
  if (libscan_running && !g_strcmp0(libscan_running->folder, folder))
    return TRUE;
  for (GList *l = libscan_queue()->head; l; l = l->next) {
    LibScanJob *j = l->data;
    if (!g_strcmp0(j->folder, folder))
      return TRUE;
  }
  return FALSE;
}

/* A scan's upserts are truth for the files they cover: mirror them into
 * the live Track structs (the tag editor's post-write refresh does the
 * same from a fresh meta_read_tags — here the worker already read the
 * tags), then re-render like that path does: a bound smart view
 * re-evaluates, rows rebuild, now-playing labels follow. Duration is
 * only overwritten when the new read actually got one (-1 keeps a known
 * value); strings are replaced even when empty — an externally stripped
 * tag shows the filename, the playlist's existing fallback. The missing
 * flags mirror too (RELEASE_GOALS 0.4.0 §2 "Library view"): a flagged row
 * dims, an unflagged one — the file came back — un-dims, and an upsert
 * clears a stale flag, so an open Library view stays honest without a
 * rebuild. Flag-only scans (deletions) reach this too: the guard below no
 * longer requires recs. */
static void scan_refresh_tracks(AppWin *w, LibScanJob *job) {
  if (!w->tracks)
    return;
  GHashTable *by_path = g_hash_table_new(g_str_hash, g_str_equal);
  for (GList *l = w->tracks; l; l = l->next) {
    Track *t = l->data;
    if (t->path)
      g_hash_table_replace(by_path, t->path, t); /* borrowed */
  }
  gboolean changed = FALSE;
  for (guint i = 0; job->recs && i < job->recs->len; i++) {
    LibraryScanRec *r = job->recs->pdata[i];
    Track *t = g_hash_table_lookup(by_path, r->path);
    if (!t)
      continue;
    g_free(t->title);
    t->title = g_strdup(r->meta.title ? r->meta.title : "");
    g_free(t->artist);
    t->artist = g_strdup(r->meta.artist ? r->meta.artist : "");
    g_free(t->album);
    t->album = g_strdup(r->meta.album ? r->meta.album : "");
    g_free(t->album_artist);
    t->album_artist =
        g_strdup(r->meta.album_artist ? r->meta.album_artist : "");
    g_free(t->date);
    t->date = g_strdup(r->meta.date ? r->meta.date : "");
    g_free(t->genre);
    t->genre = g_strdup(r->meta.genre ? r->meta.genre : "");
    t->track = r->meta.track;
    t->disc = r->meta.disc;
    t->rg_gain_db = r->meta.rg_gain_db;
    if (r->meta.duration >= 0)
      t->duration = r->meta.duration;
    if (t->missing) { /* the scan found the file on disk */
      t->missing = FALSE;
    }
    changed = TRUE;
  }
  /* Flag lists: no metadata to mirror, just the dim state of the rows. */
  for (gint s = 0; s < 2; s++) {
    GPtrArray *paths = s ? job->unflag : job->flag;
    gboolean miss = (s == 0);
    for (guint i = 0; paths && i < paths->len; i++) {
      Track *t = g_hash_table_lookup(by_path, (const char *)paths->pdata[i]);
      if (t && t->missing != miss) {
        t->missing = miss;
        changed = TRUE;
      }
    }
  }
  g_hash_table_destroy(by_path);
  if (!changed)
    return;
  if (w->smart_view)
    smart_filter_view(w);
  rebuild_playlist_rows(w);
  update_now_playing(w);
}

/* The report line: the dialog's status label while it is open (the
 * launch scan usually finds it closed — the debug line is that report),
 * and always under CASCARA_DEBUG like the rest of the library path. */
static void libscan_report(AppWin *w, const char *folder, gboolean failed,
                           guint n_new, guint n_upd, guint n_flag,
                           guint n_unflag) {
  if (gap_debug())
    g_printerr("[library] scan folder=%s new=%u updated=%u flagged=%u "
               "restored=%u failed=%d\n",
               folder, n_new, n_upd, n_flag, n_unflag, failed ? 1 : 0);
  char *msg;
  if (failed)
    msg = g_strdup_printf(_("Could not read %s"), folder);
  else if (!n_new && !n_upd && !n_flag && !n_unflag)
    msg = g_strdup(_("Scan done: no changes"));
  else
    msg = g_strdup_printf(
        _("Scan done: %u new, %u updated, %u flagged missing, %u restored"),
        n_new, n_upd, n_flag, n_unflag);
  if (w->lib_dialog)
    library_dialog_status(w->lib_dialog, msg);
  g_free(msg);
}

/* Main thread: apply one finished job — the batched store write, the
 * row refresh, the report — then retire it and start the next folder. */
static gboolean libscan_apply(gpointer data) {
  LibScanJob *job = data;
  AppWin *w = job->w;
  gboolean failed = job->failed;
  gboolean discarded = FALSE;
  guint n_new = 0, n_upd = 0;
  guint n_flag = job->flag ? job->flag->len : 0;
  guint n_unflag = job->unflag ? job->unflag->len : 0;

  if (!failed && !job->cancelled && w->lib &&
      ((job->recs && job->recs->len) || n_flag || n_unflag)) {
    /* The folder may have been unregistered mid-scan: its results must
     * not write rows back for a folder nobody tracks anymore. */
    gboolean registered = FALSE;
    GPtrArray *folders = library_list_folders(w->lib, NULL);
    if (folders) {
      for (guint i = 0; i < folders->len; i++)
        if (!g_strcmp0(folders->pdata[i], job->folder)) {
          registered = TRUE;
          break;
        }
      g_ptr_array_free(folders, TRUE);
    }
    if (!registered) {
      discarded = TRUE;
    } else {
      for (guint i = 0; job->recs && i < job->recs->len; i++) {
        LibraryScanRec *r = job->recs->pdata[i];
        if (g_hash_table_contains(job->stored, r->path))
          n_upd++;
        else
          n_new++;
      }
      GError *err = NULL;
      if (library_apply_scan(w->lib, job->recs, job->unflag, job->flag,
                             &err))
        scan_refresh_tracks(w, job);
      else {
        failed = TRUE;
        g_warning("[cascara] scan apply failed for %s: %s", job->folder,
                  err ? err->message : "unknown error");
        g_clear_error(&err);
      }
    }
  }
  if (discarded && gap_debug())
    g_printerr("[library] scan %s dropped — folder was unregistered "
               "mid-scan\n",
               job->folder);
  if (discarded)
    n_new = n_upd = n_flag = n_unflag = 0;
  /* The manager (§2 "Library manager") shows each folder's last-scan
   * time: stamp it when the scan ran to completion — a failed or
   * discarded scan leaves the previous stamp alone, and a scan with no
   * changes still counts as having run (its stamp moves). */
  if (!failed && !discarded && !job->cancelled && w->lib)
    library_note_scan(w->lib, job->folder, g_get_real_time(), NULL);
  libscan_report(w, job->folder, failed, n_new, n_upd, n_flag, n_unflag);
  /* Refresh the open dialog's per-folder counts and the totals: the
   * scan may have added, flagged or restored rows since it opened. */
  if (w->lib_dialog)
    library_dialog_populate(w, w->lib_dialog);
  /* The browser tree mirrors the store (§2 DoD "nodes refresh after a
   * rescan") — rebuild it when it exists or is showing. */
  browser_refresh(w);
  libscan_job_finish(job);
  return G_SOURCE_REMOVE;
}

/* While a scan is in flight: pump the dialog's progress bar and status
 * line from the job's atomics (a racy read of the plain gboolean
 * `failed` is harmless — worst case one stale tick of text). Self-
 * removes when the queue drains. */
static gboolean libscan_progress_cb(gpointer user_data) {
  (void)user_data;
  LibScanJob *job = libscan_running;
  AppWin *w = job ? job->w : NULL;
  if (w && w->lib_dialog) {
    gint64 done = atomic_load_explicit(&job->done, memory_order_relaxed);
    gint64 total = atomic_load_explicit(&job->total, memory_order_relaxed);
    int phase = atomic_load_explicit(&job->phase, memory_order_relaxed);
    GtkWidget *bar = g_object_get_data(G_OBJECT(w->lib_dialog), "lib-bar");
    if (bar && total > 0) {
      gtk_widget_set_visible(bar, TRUE);
      gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar),
                                    (double)done / (double)total);
      char *txt =
          g_strdup_printf(G_GINT64_FORMAT " / " G_GINT64_FORMAT, done, total);
      gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), txt);
      g_free(txt);
    }
    if (!job->failed) {
      char *msg;
      if (phase == 0)
        msg = total > 0
                  ? g_strdup_printf(
                        _("Scanning %s — " G_GINT64_FORMAT " of "
                          G_GINT64_FORMAT " files"),
                        job->folder, done, total)
                  : g_strdup_printf(_("Scanning %s…"), job->folder);
      else
        msg = g_strdup_printf(
            _("Reading tags — " G_GINT64_FORMAT " of " G_GINT64_FORMAT),
            done, total);
      library_dialog_status(w->lib_dialog, msg);
      g_free(msg);
    }
  }
  if (!libscan_running && g_queue_get_length(libscan_queue()) == 0) {
    if (libscan_progress_timer) {
      g_source_remove(libscan_progress_timer);
      libscan_progress_timer = 0;
    }
    if (w && w->lib_dialog) {
      GtkWidget *bar = g_object_get_data(G_OBJECT(w->lib_dialog), "lib-bar");
      if (bar)
        gtk_widget_set_visible(bar, FALSE);
    }
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

/* The worker thread: disk side only, never the store (library.h). */
static gpointer libscan_worker(gpointer data) {
  LibScanJob *job = data;
  GFile *dir = g_file_new_for_path(job->folder);
  GList *paths = NULL;
  gboolean readable = collect_audio_files(dir, &paths);
  g_object_unref(dir);
  job->failed = !readable;

  if (readable) {
    GHashTable *found =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    atomic_store_explicit(&job->total, (gint64)g_list_length(paths),
                          memory_order_relaxed);
    atomic_store_explicit(&job->phase, 0, memory_order_relaxed);
    for (GList *l = paths; l; l = l->next) {
      if (atomic_load_explicit(&libscan_quit, memory_order_relaxed))
        break;
      char *key = library_normalize_path(l->data);
      struct stat st;
      if (stat(key, &st) == 0) {
        LibraryScanEntry *e = g_new0(LibraryScanEntry, 1);
        e->mtime_us =
            (gint64)st.st_mtim.tv_sec * 1000000LL + st.st_mtim.tv_nsec / 1000;
        e->size = (gint64)st.st_size;
        /* Two symlinks to one file normalize to one key: replace merges
         * them, exactly like the store's path keying. */
        g_hash_table_replace(found, key, e); /* steals key */
      } else {
        g_free(key); /* vanished between enumeration and stat */
      }
      atomic_fetch_add_explicit(&job->done, 1, memory_order_relaxed);
    }
    g_list_free_full(paths, g_free);

    LibraryScanPlan *plan = library_scan_plan(job->stored, found);
    g_hash_table_destroy(found);

    job->recs =
        g_ptr_array_new_with_free_func((GDestroyNotify)library_scan_rec_free);
    atomic_store_explicit(&job->phase, 1, memory_order_relaxed);
    atomic_store_explicit(&job->total, (gint64)plan->index->len,
                          memory_order_relaxed);
    atomic_store_explicit(&job->done, 0, memory_order_relaxed);
    for (guint i = 0; i < plan->index->len; i++) {
      if (atomic_load_explicit(&libscan_quit, memory_order_relaxed)) {
        job->cancelled = TRUE;
        break;
      }
      LibraryScanFound *f = plan->index->pdata[i];
      MetaTags tags;
      meta_read_tags(f->path, &tags);
      LibraryScanRec *r = g_new0(LibraryScanRec, 1);
      r->path = g_strdup(f->path);
      /* Owned copies: the rec outlives the MetaTags it was read from. */
      r->meta.title = g_strdup(tags.title ? tags.title : "");
      r->meta.artist = g_strdup(tags.artist ? tags.artist : "");
      r->meta.album = g_strdup(tags.album ? tags.album : "");
      r->meta.album_artist =
          g_strdup(tags.album_artist ? tags.album_artist : "");
      r->meta.date = g_strdup(tags.date ? tags.date : "");
      r->meta.genre = g_strdup(tags.genre ? tags.genre : "");
      r->meta.track = tags.track;
      r->meta.disc = tags.disc;
      r->meta.rg_gain_db = tags.rg_gain_db;
      r->meta.duration = meta_duration_seconds(f->path);
      r->meta.mtime_us = f->fp.mtime_us;
      r->meta.size = f->fp.size;
      meta_tags_free(&tags);
      g_ptr_array_add(job->recs, r);
      atomic_fetch_add_explicit(&job->done, 1, memory_order_relaxed);
    }
    /* Steal the flag lists; library_scan_plan_free tolerates the NULLs. */
    job->unflag = plan->unflag;
    plan->unflag = NULL;
    job->flag = plan->flag;
    plan->flag = NULL;
    library_scan_plan_free(plan);
  }

  /* Shutdown handshake: worker_done (release) before the handoff, so
   * library_scan_shutdown() either sees a finished job and flushes it or
   * waits for it. The quit check keeps a stopped main loop from ever
   * dispatching the idle. */
  atomic_store_explicit(&job->worker_done, 1, memory_order_release);
  if (!atomic_load_explicit(&libscan_quit, memory_order_acquire))
    g_idle_add(libscan_apply, job); /* thread-safe source add */
  return NULL;
}

/* Main thread: launch the next queued job — one worker at a time. */
static void libscan_start_next(void) {
  if (libscan_running || g_queue_get_length(libscan_queue()) == 0)
    return;
  LibScanJob *job = g_queue_pop_head(libscan_queue());
  libscan_running = job;
  atomic_store_explicit(&job->worker_done, 0, memory_order_release);
  g_thread_new("cascara-libscan", libscan_worker, job);
  if (!libscan_progress_timer)
    libscan_progress_timer = g_timeout_add(200, libscan_progress_cb, NULL);
}

/* Main thread: retire one job and start the next. */
static void libscan_job_finish(LibScanJob *job) {
  libscan_running = NULL;
  libscan_job_free(job);
  libscan_start_next();
}

/* Main thread: queue a scan of one folder. The store snapshot happens
 * here (one prefix query) so the worker never touches the store. FALSE
 * when the folder is already queued/running or the snapshot failed
 * (logged). */
static gboolean libscan_enqueue(AppWin *w, const char *folder) {
  if (!w->lib || !folder)
    return FALSE;
  if (libscan_folder_busy(folder))
    return FALSE;
  GError *err = NULL;
  GHashTable *stored = library_scan_snapshot(w->lib, folder, &err);
  if (!stored) {
    g_warning("[cascara] library snapshot failed for %s: %s", folder,
              err ? err->message : "unknown error");
    g_clear_error(&err);
    return FALSE;
  }
  LibScanJob *job = g_new0(LibScanJob, 1);
  job->w = w;
  job->folder = g_strdup(folder);
  job->stored = stored;
  g_queue_push_tail(libscan_queue(), job);
  libscan_start_next();
  return TRUE;
}

/* Shutdown (main.c, before library_close): stop accepting results, wait
 * (bounded) for the running worker, flush its completed writes — the
 * store write is worth keeping even though the UI is gone — and free
 * everything else. A worker that never finishes in time is leaked rather
 * than freed under it; the process is exiting either way. */
void library_scan_shutdown(void) {
  atomic_store_explicit(&libscan_quit, 1, memory_order_seq_cst);
  if (libscan_progress_timer) {
    g_source_remove(libscan_progress_timer);
    libscan_progress_timer = 0;
  }
  LibScanJob *job = libscan_running;
  libscan_running = NULL;
  if (job) {
    for (int i = 0;
         i < 300 &&
         !atomic_load_explicit(&job->worker_done, memory_order_acquire);
         i++)
      g_usleep(10 * 1000);
    if (atomic_load_explicit(&job->worker_done, memory_order_acquire)) {
      AppWin *w = job->w;
      if (w->lib && !job->cancelled && !job->failed &&
          ((job->recs && job->recs->len) ||
           (job->unflag && job->unflag->len) ||
           (job->flag && job->flag->len))) {
        GError *err = NULL;
        if (!library_apply_scan(w->lib, job->recs, job->unflag, job->flag,
                                &err)) {
          g_warning("[cascara] shutdown scan flush failed: %s",
                    err ? err->message : "unknown error");
          g_clear_error(&err);
        }
      }
      libscan_job_free(job);
    }
  }
  /* Pending jobs never started: nothing to flush, just free. */
  while (g_queue_get_length(libscan_queue()) > 0)
    libscan_job_free(g_queue_pop_head(libscan_queue()));
}

/* The launch rescan: an idle callback queues every registered folder;
 * the workers do the rest off the UI thread. Scheduled from on_activate
 * and the ::open first launch, so the window is up before any scanning
 * happens — and stays up: a 1000+ file folder no longer blocks it (§1
 * "Incremental scan": "a 1000+ file scan keeps the UI responsive"). */
static gboolean library_rescan_idle(gpointer user_data) {
  AppWin *w = user_data;
  GPtrArray *folders = w->lib ? library_list_folders(w->lib, NULL) : NULL;
  if (folders) {
    for (guint i = 0; i < folders->len; i++) {
      libscan_enqueue(w, folders->pdata[i]);
      /* Live monitoring (0.4.0 §1): the launch rescan indexes what is
       * there now; the watch covers what arrives after it. */
      libmon_watch_folder(folders->pdata[i]);
    }
    g_ptr_array_free(folders, TRUE);
  }
  return G_SOURCE_REMOVE;
}

void library_rescan_schedule(AppWin *w) {
  if (!w->lib)
    return;
  if (!rescan_arm_us) /* the first schedule of the launch is the reference */
    rescan_arm_us = g_get_real_time();
  g_idle_add(library_rescan_idle, w);
}

/* ------------------------------------------------------------------ */
/* Live folder monitoring (RELEASE_GOALS 0.4.0 §1 "Live folder         */
/* monitoring"): the watch side of the scan machinery. libmon turns     */
/* inotify events into a debounced "something moved under this folder" */
/* callback; this side turns that into the folder's ordinary background */
/* scan — the same job, the same snapshot diff, the same apply and      */
/* refresh path a manual Rescan button takes, so a copied-in track and  */
/* a hand-pressed rescan are indistinguishable from here on.           */
/*                                                                      */
/* The busy guard needs one piece of care: a folder whose scan is       */
/* already queued or running cannot be enqueued twice, and the running   */
/* scan snapshotted the store BEFORE our change landed — so a refused    */
/* enqueue owes a retry (1 s tick, capped) whose fresh snapshot picks    */
/* the change up. One retry per folder; unregistering clears the        */
/* folder's owed retry along with its monitors.                         */
/* ------------------------------------------------------------------ */

typedef struct {
  char *folder; /* owned: the registered folder as stored */
  AppWin *w;
  guint id;     /* the pending retry source */
  int tries;    /* caps a permanently-erroring snapshot */
} MonRetry;

static GHashTable *mon_retries; /* folder (owned) -> MonRetry* (owned) */

static void mon_retry_free(gpointer p) {
  MonRetry *r = p;
  if (r->id)
    g_source_remove(r->id);
  g_free(r->folder);
  g_free(r);
}

static gboolean mon_retry_cb(gpointer p) {
  MonRetry *r = p;
  if (libscan_enqueue(r->w, r->folder)) {
    g_hash_table_remove(mon_retries, r->folder); /* frees r (id is live
                                                  * until this returns) */
    return G_SOURCE_REMOVE;
  }
  if (++r->tries >= 60) { /* ~60 s of a folder never settling */
    g_warning("[cascara] monitor rescan of %s never got started; "
              "giving up (manual rescans still work)",
              r->folder);
    g_hash_table_remove(mon_retries, r->folder);
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

/* libmon's debounced change callback: queue the folder's scan, or owe a
 * retry when the folder is busy or the snapshot failed. */
static void mon_change_cb(const char *folder, gpointer user_data) {
  AppWin *w = user_data;
  if (libscan_enqueue(w, folder))
    return;
  if (!mon_retries)
    mon_retries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        mon_retry_free);
  if (g_hash_table_contains(mon_retries, folder))
    return; /* the owed retry already covers this folder */
  MonRetry *r = g_new0(MonRetry, 1);
  r->folder = g_strdup(folder);
  r->w = w;
  r->id = g_timeout_add(1000, mon_retry_cb, r);
  g_hash_table_replace(mon_retries, g_strdup(folder), r);
}

/* The unregister hook: drop the folder's watches and its owed retry. */
static void mon_drop_folder(const char *folder) {
  libmon_drop_folder(folder);
  if (mon_retries)
    g_hash_table_remove(mon_retries, folder);
}

/* Quit hook (main.c, before library_scan_shutdown()): every inotify watch
 * dies before the scan workers do, so nothing dispatches a change callback
 * at a half-shutdown AppWin. */
void library_monitor_shutdown(void) {
  libmon_shutdown();
  /* The main loop is already stopped here (main.c runs the hook after
   * g_application_run returned), so the idle that frees dropped monitors
   * will not run again: drain it by hand before the store closes. */
  libmon_flush_doomed();
  if (mon_retries)
    g_hash_table_remove_all(mon_retries);
}

/* ------------------------------------------------------------------ */
/* The Library manager (RELEASE_GOALS 0.4.0 §2 "Library manager"):      */
/* the registered-folders dialog — per-folder track count and last-    */
/* scan time, rescan one folder or all, add, unregister, remove        */
/* missing entries, library totals, and the store's location + size.   */
/* A transient dialog window for the same reason the playlists picker  */
/* is one: a popover anchored mid-window is height-capped and collapses */
/* its scrolled list (see the picker's comment in build_window).        */
/* ------------------------------------------------------------------ */

/* The toolbar's Add folder… handler: the dialog's button reuses it, so
 * registration + ingest are identical wherever the folder came from. */
void on_add_folder_clicked(GtkButton *b, gpointer user_data);

/* Human-readable byte size for the store line ("1.4 MB"). */
static char *fmt_size(gint64 bytes) {
  if (bytes < 0)
    return g_strdup("?");
  if (bytes < 1024)
    return g_strdup_printf(G_GINT64_FORMAT " B", bytes);
  if (bytes < 1024 * 1024)
    return g_strdup_printf("%.1f KB", (double)bytes / 1024.0);
  if (bytes < 1024LL * 1024 * 1024)
    return g_strdup_printf("%.1f MB",
                           (double)bytes / (1024.0 * 1024.0));
  return g_strdup_printf("%.1f GB",
                         (double)bytes / (1024.0 * 1024.0 * 1024.0));
}

/* Drop live-Library-view rows a store-side action just removed. The
 * Library view is the store's reflection, so when the manager
 * unregisters a folder or purges missing entries, an open view must lose
 * exactly those rows too — otherwise it would keep showing tracks the
 * store no longer has (§2 DoD). Only the bound Library view is touched:
 * named playlists keep their rows (the documented semantics), and every
 * other view is left alone. `pred` decides per Track; user_data is its
 * context. Mirrors on_remove_clicked's bookkeeping: unlink-then-free,
 * current-index repair, queue invalidation, session save. */
typedef gboolean (*ViewDropPred)(const Track *t, gpointer user_data);

static void library_view_drop(AppWin *w, ViewDropPred pred,
                              gpointer user_data) {
  if (!w->library_view)
    return;
  Track *cur = w->current != G_MAXUINT
                 ? g_list_nth_data(w->tracks, w->current)
                 : NULL;
  gboolean cur_removed = FALSE;
  gboolean any = FALSE;
  for (GList *l = w->tracks; l;) {
    GList *next = l->next;
    Track *t = l->data;
    if (pred(t, user_data)) {
      /* Unlink first, then free (the Remove button's pattern — the list
       * walk never compares freed pointers). */
      w->tracks = g_list_delete_link(w->tracks, l);
      if (t == cur)
        cur_removed = TRUE;
      free_track(t);
      any = TRUE;
    }
    l = next;
  }
  if (!any)
    return;
  if (cur_removed) {
    /* The playing row itself is gone: stop it, exactly like Remove. */
    seek_cancel(w);
    player_destroy(&w->player);
    if (w->current >= g_list_length(w->tracks))
      w->current = g_list_length(w->tracks) ? w->current - 1 : G_MAXUINT;
  } else if (cur) {
    /* Indices shifted: follow the same Track by pointer. */
    w->current = g_list_index(w->tracks, cur);
  }
  invalidate_queue(w);
  rebuild_playlist_rows(w);
  save_session(w); /* the view is session state, like any list (§2) */
}

static gboolean pred_missing(const Track *t, gpointer user_data) {
  (void)user_data;
  return t->missing;
}

static gboolean pred_under_folder(const Track *t, gpointer user_data) {
  const char *folder = user_data;
  if (!t->path || !folder)
    return FALSE;
  gsize flen = strlen(folder);
  /* The store's recursive prefix rule: the file sits under folder + '/'.
   * Both sides are normalized keys, so a symlinked registration matches
   * the realpath'd track keys exactly. */
  return g_str_has_prefix(t->path, folder) && t->path[flen] == '/';
}

static void library_view_drop_missing(AppWin *w) {
  library_view_drop(w, pred_missing, NULL);
}

static void library_view_drop_prefix(AppWin *w, const char *folder) {
  library_view_drop(w, pred_under_folder, (gpointer)folder);
}

static void library_dialog_status(GtkWidget *win, const char *text) {
  GtkWidget *lb = g_object_get_data(G_OBJECT(win), "lib-status");
  if (lb)
    gtk_label_set_text(GTK_LABEL(lb), text);
}

static void on_lib_rescan_clicked(GtkButton *b, gpointer user_data) {
  AppWin *w = user_data;
  GtkWidget *win = g_object_get_data(G_OBJECT(b), "lib-win");
  const char *folder = g_object_get_data(G_OBJECT(b), "lib-folder");
  if (libscan_folder_busy(folder)) {
    library_dialog_status(win, _("Scan of this folder is already running"));
    return;
  }
  if (!libscan_enqueue(w, folder))
    library_dialog_status(win, _("Scan could not start"));
  /* Progress and the completion line land in this dialog's status label
   * while it is open — the scan machinery reports there (libscan_report). */
}

static void on_lib_unregister_clicked(GtkButton *b, gpointer user_data) {
  AppWin *w = user_data;
  GtkWidget *win = g_object_get_data(G_OBJECT(b), "lib-win");
  const char *folder = g_object_get_data(G_OBJECT(b), "lib-folder");
  GError *err = NULL;
  gboolean ok = w->lib && library_unregister_folder(w->lib, folder, &err);
  if (!ok && err) {
    g_warning("[cascara] unregister failed for %s: %s", folder,
              err->message);
    g_clear_error(&err);
  }
  if (ok) /* §4: the mirror follows every registration change */
    library_mirror_refresh(w);
  char *msg =
      ok ? g_strdup_printf(
               _("Unregistered %s — its tracks left the library; "
                 "playlists keep their rows."),
               folder)
         : g_strdup(_("Unregister failed"));
  library_dialog_status(win, msg);
  g_free(msg);
  if (ok) {
    /* §2 DoD: unregistering empties the folder's tracks from the Library
     * view when that view is open — the view reflects the store, and the
     * store just lost them. Named playlists keep their rows (documented
     * in library.h and the dialog's hint). */
    char *key = library_normalize_path(folder);
    library_view_drop_prefix(w, key);
    g_free(key);
    /* 0.4.0 §1: the folder is no longer tracked, so its inotify watches
     * stop now — a change under it must not resurrect a scan (or owe a
     * retry) for a folder nobody registers. */
    mon_drop_folder(folder);
  }
  library_dialog_populate(w, win); /* the row is gone */
  browser_refresh(w); /* the tree mirrors the store (§2) */
}

static void on_lib_rescan_all_clicked(GtkButton *b, gpointer user_data) {
  AppWin *w = user_data;
  GtkWidget *win = g_object_get_data(G_OBJECT(b), "lib-win");
  GPtrArray *folders = w->lib ? library_list_folders(w->lib, NULL) : NULL;
  guint started = 0;
  if (folders) {
    for (guint i = 0; i < folders->len; i++)
      if (libscan_enqueue(w, folders->pdata[i]))
        started++;
    g_ptr_array_free(folders, TRUE);
  }
  char *msg;
  if (started == 0)
    msg = g_strdup(_("Nothing to rescan"));
  else if (started == 1)
    msg = g_strdup(_("Rescanning 1 folder in the background"));
  else
    msg = g_strdup_printf(_("Rescanning %u folders in the background"),
                          started);
  library_dialog_status(win, msg);
  g_free(msg);
}

/* "Remove missing entries" (§2 DoD): the one manual deletion the scan
 * machinery deliberately never does — vanished files are only FLAGGED
 * until the user decides. Purges exactly the flagged rows (the store's
 * library_remove_missing returns the count) and mirrors the removal onto
 * an open Library view, which would otherwise keep showing dimmed rows
 * the store no longer has. */
static void on_lib_remove_missing_clicked(GtkButton *b, gpointer user_data) {
  AppWin *w = user_data;
  GtkWidget *win = g_object_get_data(G_OBJECT(b), "lib-win");
  GError *err = NULL;
  gint64 n = w->lib ? library_remove_missing(w->lib, &err) : -1;
  if (n < 0 && err) {
    g_warning("[cascara] remove-missing failed: %s", err->message);
    g_clear_error(&err);
  }
  char *msg;
  if (n < 0)
    msg = g_strdup(_("Could not remove missing entries"));
  else if (n == 0)
    msg = g_strdup(_("No missing entries — nothing to remove"));
  else
    msg = g_strdup_printf(
        _("Removed %" G_GINT64_FORMAT " missing "
          "entries from the library"),
        n);
  library_dialog_status(win, msg);
  g_free(msg);
  if (n > 0)
    library_view_drop_missing(w);
  library_dialog_populate(w, win); /* counts + totals follow the store */
  browser_refresh(w); /* purged rows leave the tree too (§2) */
}

/* The manager's two summary lines: whole-store totals and the store's
 * location + size. The totals come from ONE library_stats() query — the
 * same numbers the store itself answers with, so the dialog cannot drift
 * from it (the §2 DoD's "totals match the store's own counts"). The
 * duration sum skips unknown-duration entries inside the store. */
static void library_dialog_update_totals(AppWin *w, GtkWidget *win) {
  GtkWidget *totals = g_object_get_data(G_OBJECT(win), "lib-totals");
  GtkWidget *store = g_object_get_data(G_OBJECT(win), "lib-store");
  if (totals) {
    if (!w->lib) {
      gtk_label_set_text(GTK_LABEL(totals), _("Library store unavailable."));
    } else {
      LibraryStats st;
      GError *err = NULL;
      if (library_stats(w->lib, &st, &err)) {
        char dur[32];
        fmt_time(st.duration, dur, sizeof dur);
        char *txt = g_strdup_printf(
            _("Library: %" G_GINT64_FORMAT " tracks · %s total · %"
              G_GINT64_FORMAT " missing"),
            st.count, dur, st.missing);
        gtk_label_set_text(GTK_LABEL(totals), txt);
        g_free(txt);
      } else {
        gtk_label_set_text(GTK_LABEL(totals),
                           _("Library totals unavailable."));
        g_clear_error(&err);
      }
    }
  }
  if (store) {
    const char *p = w->lib ? library_path(w->lib) : NULL;
    if (p) {
      struct stat sb;
      char *size_txt = NULL;
      if (stat(p, &sb) == 0)
        size_txt = fmt_size((gint64)sb.st_size);
      char *txt = size_txt ? g_strdup_printf(_("Store: %s (%s)"), p, size_txt)
                           : g_strdup_printf(_("Store: %s"), p);
      gtk_label_set_text(GTK_LABEL(store), txt);
      g_free(txt);
      g_free(size_txt);
    } else {
      gtk_label_set_text(GTK_LABEL(store), "");
    }
  }
}

static void library_dialog_populate(AppWin *w, GtkWidget *win) {
  GtkWidget *rows = g_object_get_data(G_OBJECT(win), "lib-rows");
  /* Container remove is the disposal (the playlist rows' pattern in
   * playlist.c): this GTK build (4.25) has no gtk_widget_destroy. */
  for (GtkWidget *c = gtk_widget_get_first_child(rows); c;) {
    GtkWidget *next = gtk_widget_get_next_sibling(c);
    gtk_box_remove(GTK_BOX(rows), c);
    c = next;
  }
  GPtrArray *folders = w->lib ? library_list_folders(w->lib, NULL) : NULL;
  if (!folders || folders->len == 0) {
    gtk_box_append(GTK_BOX(rows),
                   gtk_label_new(w->lib
                       ? _("No registered folders yet — “Add folder…” "
                          "registers one.")
                       : _("Library store unavailable.")));
    if (folders)
      g_ptr_array_free(folders, TRUE);
    library_dialog_update_totals(w, win);
    return;
  }
  for (guint i = 0; i < folders->len; i++) {
    const char *folder = folders->pdata[i];
    /* Per-folder stats (§2): the count and the last-scan stamp ARE the
     * store's own answers (library_count_prefix / library_last_scan),
     * so the row cannot disagree with the database. -1 = the query
     * failed: show what we have rather than a wrong number. */
    gint64 count = library_count_prefix(w->lib, folder, NULL);
    gint64 last = library_last_scan(w->lib, folder, NULL);
    char *when_txt = NULL;
    if (last > 0) {
      GDateTime *dt =
          g_date_time_new_from_unix_local((gint64)(last / 1000000));
      if (dt) {
        when_txt = g_date_time_format(dt, "%Y-%m-%d %H:%M");
        g_date_time_unref(dt);
      }
    }
    char *info;
    if (count < 0) {
      info = g_strdup(when_txt ? when_txt : _("Scan state unavailable"));
    } else {
      char *tc = count == 1 ? g_strdup(_("1 track"))
                            : g_strdup_printf(G_GINT64_FORMAT " tracks", count);
      info = when_txt ? g_strdup_printf(_("%s · last scan %s"), tc, when_txt)
                      : g_strdup_printf(_("%s · never scanned"), tc);
      g_free(tc);
    }
    g_free(when_txt);

    GtkWidget *entry = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *label = gtk_label_new(folder);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(top), label);
    GtkWidget *rescan = gtk_button_new_with_label(_("Rescan"));
    g_object_set_data_full(G_OBJECT(rescan), "lib-folder",
                           g_strdup(folder), g_free);
    g_object_set_data(G_OBJECT(rescan), "lib-win", win);
    g_signal_connect(rescan, "clicked", G_CALLBACK(on_lib_rescan_clicked), w);
    gtk_box_append(GTK_BOX(top), rescan);
    GtkWidget *unreg = gtk_button_new_with_label(_("Unregister"));
    g_object_set_data_full(G_OBJECT(unreg), "lib-folder",
                           g_strdup(folder), g_free);
    g_object_set_data(G_OBJECT(unreg), "lib-win", win);
    g_signal_connect(unreg, "clicked",
                     G_CALLBACK(on_lib_unregister_clicked), w);
    gtk_box_append(GTK_BOX(top), unreg);
    gtk_box_append(GTK_BOX(entry), top);
    GtkWidget *info_lb = gtk_label_new(info);
    gtk_label_set_xalign(GTK_LABEL(info_lb), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(info_lb), PANGO_ELLIPSIZE_END);
    gtk_widget_set_halign(info_lb, GTK_ALIGN_START);
    gtk_widget_add_css_class(info_lb, "dim-label");
    gtk_box_append(GTK_BOX(entry), info_lb);
    g_free(info);
    gtk_box_append(GTK_BOX(rows), entry);
  }
  g_ptr_array_free(folders, TRUE);
  library_dialog_update_totals(w, win);
}

static gboolean on_library_win_close(GtkWindow *win, gpointer user_data) {
  AppWin *w = user_data;
  if (w && w->lib_dialog == GTK_WIDGET(win))
    w->lib_dialog = NULL; /* the scan machinery stops targeting it */
  gtk_window_destroy(win);
  return TRUE;
}

/* The Close button destroys the window directly (the house
 * gtk_window_destroy pattern) — bypassing close-request — so it goes
 * through here to keep w->lib_dialog in step. */
static void on_lib_close_clicked(GtkButton *b, gpointer user_data) {
  AppWin *w = user_data;
  GtkWidget *win = g_object_get_data(G_OBJECT(b), "lib-win");
  if (w && win && w->lib_dialog == win)
    w->lib_dialog = NULL;
  if (win)
    gtk_window_destroy(GTK_WINDOW(win));
}

static void on_library_clicked(GtkButton *b, gpointer user_data) {
  AppWin *w = user_data;
  (void)b;
  if (!w->window)
    return;
  GtkWidget *win = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(win), _("Library"));
  gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
  gtk_window_set_transient_for(GTK_WINDOW(win), GTK_WINDOW(w->window));
  gtk_window_set_modal(GTK_WINDOW(win), TRUE);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);
  gtk_widget_set_margin_top(box, 12);
  gtk_widget_set_margin_bottom(box, 12);
  GtkWidget *title = gtk_label_new(NULL);
  gtk_label_set_markup(GTK_LABEL(title),
                       g_markup_printf_escaped("<b>%s</b>",
                                               _("Registered folders")));
  gtk_label_set_xalign(GTK_LABEL(title), 0.0);
  gtk_box_append(GTK_BOX(box), title);

  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                 GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_max_content_height(
      GTK_SCROLLED_WINDOW(scroll), 240);
  gtk_scrolled_window_set_propagate_natural_height(
      GTK_SCROLLED_WINDOW(scroll), TRUE);
  GtkWidget *rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), rows);
  gtk_box_append(GTK_BOX(box), scroll);

  /* Totals line (§2): tracks · total duration · missing, straight from
   * library_stats — refreshed by populate after every action/scan. */
  GtkWidget *totals = gtk_label_new("");
  gtk_label_set_wrap(GTK_LABEL(totals), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(totals), 44);
  gtk_label_set_xalign(GTK_LABEL(totals), 0.0);
  gtk_box_append(GTK_BOX(box), totals);

  GtkWidget *hint = gtk_label_new(_("Unregister removes the folder's "
                                    "tracks from the library, and so does "
                                    "“Remove missing entries”. Playlists "
                                    "keep their rows and stay playable."));
  gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(hint), 44);
  gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
  gtk_widget_add_css_class(hint, "dim-label");
  gtk_box_append(GTK_BOX(box), hint);

  GtkWidget *status = gtk_label_new("");
  gtk_label_set_wrap(GTK_LABEL(status), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(status), 44);
  gtk_label_set_xalign(GTK_LABEL(status), 0.0);
  gtk_box_append(GTK_BOX(box), status);

  /* Scan progress (§1 "Incremental scan"): hidden unless a scan is in
   * flight; the progress callback owns its visibility and fraction. */
  GtkWidget *bar = gtk_progress_bar_new();
  gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(bar), TRUE);
  gtk_widget_set_visible(bar, FALSE);
  gtk_box_append(GTK_BOX(box), bar);

  /* Store location + size (§2 "supportability"): selectable so the path
   * can be copied into a bug report; refreshed with the totals. */
  GtkWidget *store = gtk_label_new("");
  gtk_label_set_selectable(GTK_LABEL(store), TRUE);
  gtk_label_set_wrap(GTK_LABEL(store), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(store), 44);
  gtk_label_set_xalign(GTK_LABEL(store), 0.0);
  gtk_widget_add_css_class(store, "dim-label");
  gtk_box_append(GTK_BOX(box), store);

  GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(btns, GTK_ALIGN_END);
  GtkWidget *add = gtk_button_new_with_label(_("Add folder…"));
  g_signal_connect(add, "clicked",
                   G_CALLBACK(on_add_folder_clicked), w);
  gtk_box_append(GTK_BOX(btns), add);
  GtkWidget *rmmiss =
      gtk_button_new_with_label(_("Remove missing entries"));
  g_object_set_data(G_OBJECT(rmmiss), "lib-win", win);
  g_signal_connect(rmmiss, "clicked",
                   G_CALLBACK(on_lib_remove_missing_clicked), w);
  gtk_box_append(GTK_BOX(btns), rmmiss);
  GtkWidget *all = gtk_button_new_with_label(_("Rescan all"));
  g_object_set_data(G_OBJECT(all), "lib-win", win);
  g_signal_connect(all, "clicked",
                   G_CALLBACK(on_lib_rescan_all_clicked), w);
  gtk_box_append(GTK_BOX(btns), all);
  GtkWidget *close_btn = gtk_button_new_with_label(_("Close"));
  g_object_set_data(G_OBJECT(close_btn), "lib-win", win);
  g_signal_connect(close_btn, "clicked",
                   G_CALLBACK(on_lib_close_clicked), w);
  gtk_box_append(GTK_BOX(btns), close_btn);
  gtk_box_append(GTK_BOX(box), btns);

  gtk_window_set_child(GTK_WINDOW(win), box);
  g_object_set_data(G_OBJECT(win), "lib-rows", rows);
  g_object_set_data(G_OBJECT(win), "lib-status", status);
  g_object_set_data(G_OBJECT(win), "lib-bar", bar);
  g_object_set_data(G_OBJECT(win), "lib-totals", totals);
  g_object_set_data(G_OBJECT(win), "lib-store", store);
  w->lib_dialog = win;
  g_signal_connect(win, "close-request",
                   G_CALLBACK(on_library_win_close), w);
  library_dialog_populate(w, win);
  gtk_window_present(GTK_WINDOW(win));
}

void on_add_opened(GObject *obj, GAsyncResult *res, gpointer user_data) {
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
  if (paths) add_paths_or_playlists(w, g_list_reverse(paths), TRUE, TRUE);
}

void on_add_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;

  GtkFileDialog *dlg = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dlg, _("Open music files"));
  gtk_file_dialog_set_accept_label(dlg, _("Add"));

  GtkFileFilter *filter = gtk_file_filter_new();
  /* M3U/M3U8 files ride along: the dialog's selection is routed through
   * add_paths_or_playlists, which imports playlists instead of treating
   * them as audio (RELEASE_GOALS 0.2.0 §1). */
  gtk_file_filter_set_name(filter, _("Audio files and M3U playlists"));
  gtk_file_filter_add_pattern(filter, "*.m3u");
  gtk_file_filter_add_pattern(filter, "*.m3u8");
  gtk_file_filter_add_pattern(filter, "*.M3U");
  gtk_file_filter_add_pattern(filter, "*.M3U8");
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

void on_add_folder_opened(GObject *obj, GAsyncResult *res,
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
      show_alert_on(w->window, _("Could not open folder"), detail);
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
    char *detail = g_strdup_printf(_("Could not read the contents of\n%s"), path);
    show_alert_on(w->window, _("Could not scan folder"), detail);
    g_free(path);
    return;
  }
  /* 0.4.0 §1 "Folder registration": a folder chosen through Add folder…
   * is registered for the library — persisted in the store, rescanned at
   * launch and on demand, independent of session.ini. Even a folder with
   * no audio in it registers: files that appear under it are indexed by
   * the next rescan. Registration never changes what lands in the
   * playlist — the add below is the only playlist effect. */
  if (w->lib) {
    GError *regerr = NULL;
    if (!library_register_folder(w->lib, path, &regerr))
      g_warning("[cascara] could not register folder %s: %s", path,
                regerr ? regerr->message : "unknown error");
    g_clear_error(&regerr);
    /* §4 "Corrupt-store resilience": keep the mirror in step — the store
     * is the source of truth, the mirror only survives its death. */
    library_mirror_refresh(w);
    /* Live monitoring (0.4.0 §1): watch the tree under the registered
     * path — the store's normalized key, so the unregister side (which
     * hands us store keys) drops the same watch. A folder that cannot be
     * watched degrades to manual rescans inside libmon. */
    if (w->lib) {
      char *mkey = library_normalize_path(path);
      libmon_watch_folder(mkey);
      g_free(mkey);
    }
    /* The manager dialog, when open (its “Add folder…” button lands
     * here), shows the registration right away — count and scan stamp
     * follow from the store and the next scan. */
    if (w->lib_dialog)
      library_dialog_populate(w, w->lib_dialog);
  }
  if (!paths) {
    char *list = audio_ext_list();
    char *detail = g_strdup_printf(_("No audio files (%s) were found under\n%s"),
                                   list, path);
    g_free(list);
    show_alert_on(w->window, _("Nothing to add"), detail);
    g_free(path);
    return;
  }
  /* Filename order (natural, digit-aware) so a rip lands in track order. */
  paths = g_list_sort(paths, natural_path_cmp);
  add_tracks(w, paths, TRUE, TRUE); /* paths stolen by add_tracks */
  g_free(path);
}

void on_add_folder_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  GtkFileDialog *dlg = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dlg, _("Add folder"));
  gtk_file_dialog_set_accept_label(dlg, _("Add"));
  gtk_file_dialog_select_folder(dlg, GTK_WINDOW(w->window), NULL,
                                on_add_folder_opened, w);
  g_object_unref(dlg);
}

gboolean on_drop(GtkDropTarget *target, GValue *value,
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
    add_paths_or_playlists(w, g_list_reverse(paths), TRUE, TRUE);
  return TRUE;
}

/* ---- Keyboard shortcuts (RELEASE_GOALS 0.2.0 §4 "Shortcut help overlay") ----
 *
 * One source of truth for every key binding: on_key_pressed() dispatches
 * through this table and the Ctrl+? overlay is generated from it, so the
 * documented accelerators cannot drift from the real ones. Table order
 * encodes precedence (first match wins — Ctrl+F ahead of plain F, exactly
 * like the switch this replaced). A run() returning FALSE means "matched
 * but not consumed": the event propagates as the old switch's fall-through
 * did (plain arrows reach the list box, Esc with no filter does nothing). */

typedef gboolean (*ShortcutRun)(AppWin *w, guint keyval);

typedef struct {
  guint keyval;          /* primary keyval */
  guint keyval_alt;      /* second accepted keyval (n vs N), 0 when none */
  GdkModifierType need;  /* modifiers that must be held */
  GdkModifierType block; /* modifiers that must NOT be held */
  const char *accel;     /* dialog label; NULL = dispatch-only */
  const char *desc;      /* dialog description; NULL = dispatch-only */
  const char *section;   /* dialog heading; NULL = dispatch-only */
  ShortcutRun run;
} Shortcut;

static gboolean sc_play(AppWin *w, guint k) { (void)k; toggle_play_pause(w); return TRUE; }
static gboolean sc_next(AppWin *w, guint k) { (void)k; advance(w, 1); return TRUE; }
static gboolean sc_prev(AppWin *w, guint k) { (void)k; advance(w, -1); return TRUE; }
static gboolean sc_repeat(AppWin *w, guint k) { (void)k; cycle_repeat(w); return TRUE; }
static gboolean sc_shuffle(AppWin *w, guint k) { (void)k; toggle_shuffle(w); return TRUE; }
static gboolean sc_mute(AppWin *w, guint k) { (void)k; toggle_mute(w); return TRUE; }
static gboolean sc_loudnorm(AppWin *w, guint k) { (void)k; toggle_loudnorm(w); return TRUE; }
static gboolean sc_group(AppWin *w, guint k) { (void)k; toggle_group_by_album(w); return TRUE; }
/* Search / filter (RELEASE_GOALS §2): "/" or Ctrl+F focuses the box. */
static gboolean sc_search(AppWin *w, guint k) { (void)k; gtk_widget_grab_focus(w->search_entry); return TRUE; }
/* Plain F: star the selected (else now-playing) track
 * (RELEASE_GOALS 0.2.0 §1 "Favorites"). */
static gboolean sc_favorite(AppWin *w, guint k) { (void)k; favorites_toggle_selected(w); return TRUE; }
/* E: the tag editor on the selection (RELEASE_GOALS 0.3.0 §2). The prompt
 * re-checks the writability gate itself, so an unwritable or empty target is
 * a silent no-op — exactly like the insensitive toolbar button. */
static gboolean sc_edit_tags(AppWin *w, guint k) {
  (void)k;
  prompt_tag_editor(w);
  return TRUE;
}
/* Move tracks (RELEASE_GOALS §3): one visible slot (see move_selected_track()). */
static gboolean sc_move_up(AppWin *w, guint k) { (void)k; move_selected_track(w, FALSE); return TRUE; }
static gboolean sc_move_down(AppWin *w, guint k) { (void)k; move_selected_track(w, TRUE); return TRUE; }
static gboolean sc_help(AppWin *w, guint k) { (void)k; show_shortcut_help(w); return TRUE; }
/* Escape anywhere cancels an active filter. While the entry itself has
 * focus its capture-phase controller clears the query first and never lets
 * the key reach here. No active filter: propagate, as before. */
static gboolean sc_clear_filter(AppWin *w, guint k) {
  (void)k;
  if (w->filter && w->filter[0]) {
    gtk_editable_set_text(GTK_EDITABLE(w->search_entry), "");
    return TRUE;
  }
  return FALSE;
}

/* Descriptions and section names carry N_() so xgettext extracts them from
 * this static table (a runtime dgettext() could not initialize it); the
 * help dialog applies _() where it builds the labels. Accel strings are
 * key symbols — never translated. */
static const Shortcut shortcuts[] = {
  { GDK_KEY_space, 0, 0, 0,
    "Space", N_("Play / pause"), N_("Playback"), sc_play },
  { GDK_KEY_n, GDK_KEY_N, 0, 0,
    "N", N_("Next track"), N_("Playback"), sc_next },
  { GDK_KEY_p, GDK_KEY_P, 0, 0,
    "P", N_("Previous track"), N_("Playback"), sc_prev },
  { GDK_KEY_r, GDK_KEY_R, 0, 0,
    "R", N_("Repeat: off → all → one"), N_("Playback"), sc_repeat },
  { GDK_KEY_s, GDK_KEY_S, 0, 0,
    "S", N_("Shuffle"), N_("Playback"), sc_shuffle },
  { GDK_KEY_m, GDK_KEY_M, 0, 0,
    "M", N_("Mute"), N_("Playback"), sc_mute },
  { GDK_KEY_l, GDK_KEY_L, 0, 0,
    "L", N_("Loudness normalization"), N_("Playback"), sc_loudnorm },
  { GDK_KEY_g, GDK_KEY_G, 0, 0,
    "G", N_("Group by album"), N_("Library & view"), sc_group },
  /* Ctrl+F ahead of plain F: first match wins. */
  { GDK_KEY_f, 0, GDK_CONTROL_MASK, GDK_ALT_MASK | GDK_SUPER_MASK,
    "Ctrl+F", N_("Focus the search box"), N_("Library & view"), sc_search },
  { GDK_KEY_slash, 0, 0, GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK,
    "/", N_("Focus the search box"), N_("Library & view"), sc_search },
  { GDK_KEY_f, GDK_KEY_F, 0, GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK,
    "F", N_("Star the selected (or now-playing) track"), N_("Library & view"), sc_favorite },
  { GDK_KEY_e, GDK_KEY_E, 0, GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK,
    "E", N_("Edit the tags of the selected track(s)"), N_("Library & view"), sc_edit_tags },
  { GDK_KEY_Escape, 0, 0, 0,
    "Esc", N_("Clear the active filter"), N_("Library & view"), sc_clear_filter },
  { GDK_KEY_Up, 0, GDK_CONTROL_MASK | GDK_SHIFT_MASK, GDK_ALT_MASK | GDK_SUPER_MASK,
    "Ctrl+Shift+↑", N_("Move the selected track up"), N_("Library & view"), sc_move_up },
  { GDK_KEY_Down, 0, GDK_CONTROL_MASK | GDK_SHIFT_MASK, GDK_ALT_MASK | GDK_SUPER_MASK,
    "Ctrl+Shift+↓", N_("Move the selected track down"), N_("Library & view"), sc_move_down },
  /* Ctrl+? = Shift+/ on the standard layout (RELEASE_GOALS 0.2.0 §4). */
  { GDK_KEY_question, 0, GDK_CONTROL_MASK, GDK_ALT_MASK | GDK_SUPER_MASK,
    "Ctrl+?", N_("Show this dialog"), N_("Library & view"), sc_help },
};

/* The overlay (RELEASE_GOALS 0.2.0 §4): a transient modal window listing
 * every table row that carries a description — i.e. every registered
 * accelerator — grouped by section, plus the mouse/drag interactions that
 * have no key binding to derive from (static rows). Esc, via a capture-phase
 * controller like the search entry's, or the Close button dismisses it.
 * Modal + transient means Ctrl+? cannot re-trigger while it is open. */
static gboolean on_help_key(GtkEventControllerKey *ctl, guint keyval,
                            guint keycode, GdkModifierType state, gpointer win) {
  (void)ctl; (void)keycode; (void)state;
  if (keyval == GDK_KEY_Escape) {
    gtk_window_destroy(GTK_WINDOW(win));
    return TRUE;
  }
  return FALSE;
}

void show_shortcut_help(AppWin *w) {
  GtkWidget *win = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(win), _("Keyboard shortcuts"));
  gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
  gtk_window_set_transient_for(GTK_WINDOW(win), GTK_WINDOW(w->window));
  gtk_window_set_modal(GTK_WINDOW(win), TRUE);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_margin_top(box, 18);
  gtk_widget_set_margin_bottom(box, 18);
  gtk_widget_set_margin_start(box, 24);
  gtk_widget_set_margin_end(box, 24);
  gtk_window_set_child(GTK_WINDOW(win), box);

  GtkWidget *grid = gtk_grid_new();
  gtk_grid_set_column_spacing(GTK_GRID(grid), 18);
  gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
  gtk_box_append(GTK_BOX(box), grid);

  guint row = 0;
  const char *section = NULL;
  for (gsize i = 0; i < G_N_ELEMENTS(shortcuts); i++) {
    const Shortcut *sc = &shortcuts[i];
    if (!sc->desc)
      continue; /* dispatch-only row */
    if (!section || g_strcmp0(section, sc->section) != 0) {
      section = sc->section;
      GtkWidget *h = gtk_label_new(NULL);
      gtk_label_set_markup(GTK_LABEL(h), g_markup_printf_escaped("<b>%s</b>", _(section)));
      gtk_widget_set_halign(h, GTK_ALIGN_START);
      gtk_widget_set_margin_top(h, row ? 10 : 0);
      gtk_grid_attach(GTK_GRID(grid), h, 0, row, 2, 1);
      row++;
    }
    GtkWidget *accel = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(accel), g_markup_printf_escaped("<tt>%s</tt>", sc->accel));
    gtk_widget_set_halign(accel, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(grid), accel, 0, row, 1, 1);
    GtkWidget *desc = gtk_label_new(_(sc->desc));
    gtk_widget_set_halign(desc, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(grid), desc, 1, row, 1, 1);
    row++;
  }

  /* Mouse & drag: worth knowing, nothing to derive from — static rows. */
  static const char *mouse[] = {
    N_("Double-click a row — play that track"),
    N_("Drag a row — reorder the playlist"),
    N_("Drop audio files or .m3u/.m3u8 on the window — add / import"),
    N_("Star button on a row — favorite it (F)"),
    N_("Drag the seekbar — scrub the current track"),
  };
  GtkWidget *mh = gtk_label_new(NULL);
  /* The & goes through the %s argument so g_markup_printf_escaped escapes
   * it — a raw "&" in the format string is invalid markup and the label
   * renders empty. */
  gtk_label_set_markup(GTK_LABEL(mh), g_markup_printf_escaped("<b>%s</b>", _("Mouse & drag")));
  gtk_widget_set_halign(mh, GTK_ALIGN_START);
  gtk_widget_set_margin_top(mh, 10);
  gtk_grid_attach(GTK_GRID(grid), mh, 0, row++, 2, 1);
  for (gsize i = 0; i < G_N_ELEMENTS(mouse); i++) {
    GtkWidget *l = gtk_label_new(_(mouse[i]));
    gtk_widget_set_halign(l, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(grid), l, 0, row++, 2, 1);
  }

  GtkWidget *close = gtk_button_new_with_label(_("Close"));
  gtk_widget_set_halign(close, GTK_ALIGN_END);
  g_signal_connect_swapped(close, "clicked", G_CALLBACK(gtk_window_destroy), win);
  gtk_box_append(GTK_BOX(box), close);

  GtkEventController *keys = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
  g_signal_connect(keys, "key-pressed", G_CALLBACK(on_help_key), win);
  gtk_widget_add_controller(win, keys);

  gtk_window_present(GTK_WINDOW(win));
}

gboolean on_key_pressed(GtkEventControllerKey *ctl, guint keyval,
                               guint keycode, GdkModifierType state, gpointer user_data) {
  (void)ctl; (void)keycode;
  AppWin *w = user_data;
  /* Keys typed into the search box belong to the entry: no single-key
   * shortcut may fire while it has focus. The entry consumes printable
   * keys before this bubble-phase controller sees them anyway; the guard
   * makes the invariant explicit and phase-independent. */
  if (w->search_entry && gtk_widget_has_focus(w->search_entry))
    return FALSE;
  for (gsize i = 0; i < G_N_ELEMENTS(shortcuts); i++) {
    const Shortcut *sc = &shortcuts[i];
    if (keyval != sc->keyval && keyval != sc->keyval_alt)
      continue;
    if ((state & sc->need) != sc->need)
      continue;
    if (state & sc->block)
      continue;
    return sc->run(w, keyval);
  }
  return FALSE;
}

void on_volume_changed(GtkRange *range, gpointer user_data) {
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

/* Crossfade seconds (RELEASE_GOALS 0.3.0 §4): persisted immediately, like
 * the transport toggles. The engine reads w->crossfade_s when a fade window
 * opens, so a change applies from the next track transition — a fade
 * already in flight keeps its window. */
void on_xfade_changed(GtkSpinButton *sb, gpointer user_data) {
  AppWin *w = user_data;
  w->crossfade_s = gtk_spin_button_get_value(sb);
  settings_save(w);
}

void apply_css(void) {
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

void on_prev_clicked(GtkButton *b, gpointer u) { (void)b; advance(u, -1); }

void on_play_clicked(GtkButton *b, gpointer u) { (void)b; toggle_play_pause(u); }

void on_next_clicked(GtkButton *b, gpointer u) { (void)b; advance(u, 1); }

gboolean apply_saved_position(gpointer user_data) {
  AppWin *w = user_data;
  if (w->window && (w->saved_x || w->saved_y))
    x11_window_move_to(w->window, w->saved_x, w->saved_y);
  return G_SOURCE_REMOVE;
}

gboolean record_resting_position(gpointer user_data) {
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

/* Geometry probe (RELEASE_GOALS 0.2.0 §3 Wayland verification): with
 * CASCARA_GEOM_PROBE=1 report the initial allocation ~1.5 s after map and
 * quit, so CI can assert size restoration on both backends from a seeded
 * settings.ini (window width/height). The position is X11-only information:
 * x11_window_position leaves it at -1,-1 on Wayland, where the compositor
 * decides placement and the app deliberately does not fight it. */
gboolean geom_probe_cb(gpointer user_data) {
  AppWin *w = user_data;
  if (w->window) {
    int px = -1, py = -1;
    x11_window_position(w->window, &px, &py);
    const char *dn = gdk_display_get_name(gdk_display_get_default());
    g_printerr("[geom] backend=%s size=%dx%d pos=%d,%d\n",
               dn ? dn : "?",
               gtk_widget_get_width(w->window),
               gtk_widget_get_height(w->window), px, py);
  }
  if (w->app)
    g_application_quit(G_APPLICATION(w->app));
  return G_SOURCE_REMOVE;
}

/* Does the launch rescan still owe this launch a completed scan? True
 * while a scan runs or is queued, or while any registered folder's
 * last_scan stamp predates when the rescan was scheduled (never scanned
 * counts: library_last_scan answers -1). Both E2E probes wait on this
 * instead of "the queue is empty == settled" — see rescan_arm_us. */
static gboolean launch_scan_owed(AppWin *w) {
  if (libscan_running || g_queue_get_length(libscan_queue()) > 0)
    return TRUE;
  if (!w->lib || !rescan_arm_us)
    return FALSE; /* nothing was scheduled this launch */
  GPtrArray *folders = library_list_folders(w->lib, NULL);
  gboolean owed = FALSE;
  if (folders) {
    for (guint i = 0; i < folders->len; i++) {
      gint64 stamp = library_last_scan(w->lib, folders->pdata[i], NULL);
      if (stamp < rescan_arm_us) {
        owed = TRUE;
        break;
      }
    }
    g_ptr_array_free(folders, TRUE);
  }
  return owed;
}

/* Library-view probe (RELEASE_GOALS 0.4.0 §2 E2E): CASCARA_LIBVIEW_PROBE=1
 * makes the window, once the launch rescan has settled, bind the Library
 * view and report what it holds — row and missing counts, and the outcome
 * of attempting to play a missing-flagged row (the toast + skip guard) —
 * then quit. The headless counterpart of the geometry probe: the line is
 * what tests/library_e2e.sh asserts on. Polls while scan jobs are in
 * flight so the view never binds against a half-updated store. */
static gboolean libview_probe_cb(gpointer user_data) {
  AppWin *w = user_data;
  static int ticks = 0;
  if (++ticks > 150) { /* ~60 s: the scans never settled */
    g_printerr("[libview] probe timed out waiting for the launch scan\n");
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }
  if (launch_scan_owed(w))
    return G_SOURCE_CONTINUE; /* the launch rescan still owes: retry */

  library_show(w);
  guint n_rows = g_list_length(w->tracks);
  guint n_missing = 0, mi = G_MAXUINT;
  guint i = 0;
  for (GList *l = w->tracks; l; l = l->next, i++) {
    Track *t = l->data;
    if (t->missing) {
      n_missing++;
      if (mi == G_MAXUINT)
        mi = i;
    }
  }
  if (mi != G_MAXUINT) {
    /* The DoD's delete-file-then-play fixture: attempting the flagged row
     * must toast and land on a present file, not fail hard. Read the toast
     * right after the call: the skip toast is up synchronously, before any
     * bus message from the newly started pipeline could replace it. */
    select_and_play(w, mi);
    const char *toast = w->toast_label
                            ? gtk_label_get_text(GTK_LABEL(w->toast_label))
                            : "";
    Track *cur = w->current != G_MAXUINT
                     ? g_list_nth_data(w->tracks, w->current) : NULL;
    g_printerr("[libview] rows=%u missing=%u played=%u current=%s toast=%s\n",
               n_rows, n_missing, mi, cur ? cur->path : "(none)", toast);
  } else {
    g_printerr("[libview] rows=%u missing=0 played=none\n", n_rows);
  }
  if (w->app)
    g_application_quit(G_APPLICATION(w->app));
  return G_SOURCE_REMOVE;
}

/* Library-browser probe (RELEASE_GOALS 0.4.0 §2 E2E): CASCARA_BROWSER_PROBE=1
 * makes the window, once the launch rescan has settled, build the browser
 * tree, bind the node named by CASCARA_BROWSER_ARTIST /
 * CASCARA_BROWSER_ALBUM and report the facet counts, the bound view's rows
 * in playback order, and the outcome of playing the first row — then quit.
 * The headless counterpart of the library-view probe; run 6 of
 * tests/library_e2e.sh asserts on the lines. Polls while scan jobs are in
 * flight so the tree never builds against a half-updated store. */
static gboolean browser_probe_cb(gpointer user_data) {
  AppWin *w = user_data;
  static int ticks = 0;
  if (++ticks > 150) { /* ~60 s: the scans never settled */
    g_printerr("[browser] probe timed out waiting for the launch scan\n");
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }
  if (launch_scan_owed(w))
    return G_SOURCE_CONTINUE; /* the launch rescan still owes: retry */

  browser_populate(w); /* build the tree from the settled store */
  BrowserTree *tree = w->browser_tree;
  if (!tree) {
    g_printerr("[browser] tree unavailable\n");
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }
  guint albums = 0;
  gint64 total = 0;
  for (guint i = 0; i < tree->artists->len; i++) {
    BrowserNode *a = tree->artists->pdata[i];
    albums += a->children->len;
    total += a->count;
  }
  g_printerr("[browser] artists=%u albums=%u genres=%u years=%u "
             "total=%" G_GINT64_FORMAT "\n",
             tree->artists->len, albums, tree->genres->len, tree->years->len,
             total);

  const char *an = g_getenv("CASCARA_BROWSER_ARTIST");
  const char *al = g_getenv("CASCARA_BROWSER_ALBUM");
  BrowserNode *node = browser_find(tree, an, al);
  if (!node) {
    g_printerr("[browser] node not found artist=%s album=%s\n", an ? an : "-",
               al ? al : "-");
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }
  browser_bind_node(w, node);
  GString *order = g_string_new(NULL);
  for (GList *l = w->tracks; l; l = l->next) {
    char *base = g_path_get_basename(((Track *)l->data)->path);
    g_string_append_printf(order, "%s%s", order->len ? "," : "", base);
    g_free(base);
  }
  guint n_rows = g_list_length(w->tracks);
  if (n_rows)
    select_and_play(w, 0);
  const char *toast =
      w->toast_label ? gtk_label_get_text(GTK_LABEL(w->toast_label)) : "";
  Track *cur =
      w->current != G_MAXUINT ? g_list_nth_data(w->tracks, w->current) : NULL;
  char *desc = browser_node_desc(node);
  g_printerr("[browser] node=%s rows=%u order=%s played=%d current=%s "
             "toast=%s\n",
             desc, n_rows, order->str, n_rows ? (int)w->current : -1,
             cur ? cur->path : "(none)", toast);
  g_free(desc);
  g_string_free(order, TRUE);
  if (w->app)
    g_application_quit(G_APPLICATION(w->app));
  return G_SOURCE_REMOVE;
}

/* Play-count probe (RELEASE_GOALS 0.4.0 §3 E2E): CASCARA_PLAYCOUNT_PROBE=
 * seed|play|verify drives the audible-start counting rule against the real
 * pipeline. The probe is a stage machine on a 100 ms tick (the other
 * probes are one-shot; this one must wait for audio): each stage waits
 * for its condition, prints a "[playcount]" line tests/playcount_e2e.sh
 * greps, and advances. Stages:
 *   seed   — wait for the launch scan, bind the Library view, report its
 *            rows (the store is the fixture's index by now).
 *   play   — play row 0, wait for its audible start (trace first_us) and
 *            for the store to show exactly one play; prewarm row 1 and
 *            prove the build counted nothing; auto_advance (the EOS
 *            handler, claiming the prewarmed pipeline) and prove row 1
 *            counted exactly once; seek and prove the rebuffer recounted
 *            nothing; quit.
 *   verify — restart half: report the rows' play counts as the store
 *            carried them into the live Tracks, replay row 0 (count now
 *            2), report the live Track field and the row's tooltip, then
 *            bind the smart playlist named by CASCARA_PLAYCOUNT_SMART
 *            (seeded into playlists.ini by the script) and report which
 *            rows the live counts put in it. Quit. */
enum {
  PCP_WAIT_SCAN = 0,
  PCP_PLAY_A,
  PCP_WAIT_A_AUDIBLE,
  PCP_CHECK_A,
  PCP_PREWARM_B,
  PCP_WAIT_PREWARM,
  PCP_CHECK_B_UNCOUNTED,
  PCP_ADVANCE,
  PCP_WAIT_B,
  PCP_CHECK_B,
  PCP_SEEK,
  PCP_CHECK_SEEK,
  PCP_VERIFY_ROWS,
  PCP_VERIFY_PLAY,
  PCP_WAIT_VERIFY_AUDIBLE,
  PCP_VERIFY_CHECK,
  PCP_VERIFY_SMART,
  PCP_DONE
};

static gboolean playcount_probe_cb(gpointer user_data) {
  AppWin *w = user_data;
  static int stage = PCP_WAIT_SCAN;
  static int ticks = 0;
  static char *path_a = NULL, *path_b = NULL;

  /* No early-out on PCP_DONE here: the switch's PCP_DONE case is what
   * frees the stage state and quits the app — an early return would
   * strand it (and every run would then wait for the script's timeout). */
  if (++ticks > 600) { /* ~60 s per stage: something never arrived */
    g_printerr("[playcount] probe timed out at stage %d\n", stage);
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }

  /* The store's count for one path (-1 on any failure — the stages poll
   * until the number they expect shows up). */
  #define STORE_COUNT(p) ({ \
    gint64 _c = -1; \
    if (w->lib && (p)) { \
      LibraryTrack *_lt = NULL; \
      if (library_get(w->lib, (p), &_lt, NULL)) { \
        _c = _lt->play_count; \
        library_track_free(_lt); \
      } \
    } \
    _c; \
  })

  switch (stage) {
  case PCP_WAIT_SCAN:
    if (launch_scan_owed(w))
      break; /* the launch rescan still owes: retry */
    library_show(w);
    ticks = 0;
    if (g_getenv("CASCARA_PLAYCOUNT_PROBE")[0] == 's') { /* "seed" */
      guint n = g_list_length(w->tracks);
      const char *r0 = n ? ((Track *)w->tracks->data)->path : "-";
      const char *r1 = n > 1
                           ? ((Track *)w->tracks->next->data)->path : "-";
      char *b0 = g_path_get_basename(r0), *b1 = g_path_get_basename(r1);
      g_printerr("[playcount] seed rows=%u row0=%s row1=%s\n", n, b0, b1);
      g_free(b0);
      g_free(b1);
      stage = PCP_DONE;
      break;
    }
    if (g_getenv("CASCARA_PLAYCOUNT_PROBE")[0] == 'v') { /* "verify" */
      stage = PCP_VERIFY_ROWS;
      break;
    }
    /* "play": row 0 is A, row 1 is B (the store sorts by path). */
    if (g_list_length(w->tracks) < 2) {
      g_printerr("[playcount] seed rows=%u — need 2\n",
                 g_list_length(w->tracks));
      stage = PCP_DONE;
      break;
    }
    path_a = g_strdup(((Track *)w->tracks->data)->path);
    path_b = g_strdup(((Track *)w->tracks->next->data)->path);
    select_and_play(w, 0);
    stage = PCP_WAIT_A_AUDIBLE;
    break;

  case PCP_WAIT_A_AUDIBLE:
    if (atomic_load(&trace_cur.first_us) < 0)
      break; /* no buffer through vol yet */
    stage = PCP_CHECK_A;
    /* fall through */
  case PCP_CHECK_A:
    if (STORE_COUNT(path_a) != 1)
      break; /* the tick has not consumed the note yet */
    g_printerr("[playcount] audible %s plays=%" G_GINT64_FORMAT "\n",
               g_path_get_basename(path_a), STORE_COUNT(path_a));
    ticks = 0;
    stage = PCP_PREWARM_B;
    break;

  case PCP_PREWARM_B: {
    /* The tick may have armed the prewarm itself near the track end; either
     * way, make sure one for the NEXT track is in flight or ready. */
    if (!gap_prewarm_ready(w) && !atomic_load(&w->player.prewarm_active))
      prewarm_start(w);
    stage = PCP_WAIT_PREWARM;
    break;
  }

  case PCP_WAIT_PREWARM:
    if (!gap_prewarm_ready(w))
      break;
    ticks = 0;
    stage = PCP_CHECK_B_UNCOUNTED;
    /* fall through */
  case PCP_CHECK_B_UNCOUNTED:
    /* One extra second of grace: the prewarmed pipeline sits PAUSED, so
     * nothing may ever count B here — this stage is the assertion. */
    if (ticks < 10)
      break;
    {
      gint64 cb = STORE_COUNT(path_b);
      g_printerr("[playcount] prewarm %s plays=%" G_GINT64_FORMAT
                 " (build must not count)\n",
                 g_path_get_basename(path_b), cb);
      stage = PCP_ADVANCE;
    }
    break;

  case PCP_ADVANCE:
    auto_advance(w); /* the EOS handler: claims the prewarmed pipeline */
    stage = PCP_WAIT_B;
    break;

  case PCP_WAIT_B:
    if (atomic_load(&trace_cur.first_us) < 0 ||
        STORE_COUNT(path_b) < 1)
      break; /* trace reset on attach; B not audible/counted yet */
    stage = PCP_CHECK_B;
    /* fall through */
  case PCP_CHECK_B: {
    if (STORE_COUNT(path_b) != 1)
      break;
    g_printerr("[playcount] advanced %s plays=%" G_GINT64_FORMAT "\n",
               g_path_get_basename(path_b), STORE_COUNT(path_b));
    ticks = 0;
    stage = PCP_SEEK;
    break;
  }

  case PCP_SEEK:
    player_seek(w, 2.0); /* mid-track: rebuffer, must not recount */
    stage = PCP_CHECK_SEEK;
    break;

  case PCP_CHECK_SEEK:
    if (ticks < 10)
      break; /* let the rebuffer settle ~1 s */
    g_printerr("[playcount] seek %s plays=%" G_GINT64_FORMAT
               " (rebuffer must not recount)\n",
               g_path_get_basename(path_b), STORE_COUNT(path_b));
    stage = PCP_DONE;
    break;

  case PCP_VERIFY_ROWS: {
    /* Restart half: the rows carry what the store held — persisted counts
     * and stamps, loaded by the ingest/row_from_library paths. */
    GString *s = g_string_new(NULL);
    for (GList *l = w->tracks; l; l = l->next)
      g_string_append_printf(
          s, "%s%s plays=%" G_GINT64_FORMAT " last=%" G_GINT64_FORMAT,
          s->len ? "," : "", g_path_get_basename(((Track *)l->data)->path),
          ((Track *)l->data)->play_count, ((Track *)l->data)->last_played);
    g_printerr("[playcount] rows %s\n", s->str);
    g_string_free(s, TRUE);
    path_a = g_strdup(((Track *)w->tracks->data)->path);
    ticks = 0;
    stage = PCP_VERIFY_PLAY;
    break;
  }

  case PCP_VERIFY_PLAY:
    select_and_play(w, 0); /* replay row 0: its count crosses to 2 */
    stage = PCP_WAIT_VERIFY_AUDIBLE;
    break;

  case PCP_WAIT_VERIFY_AUDIBLE:
    if (STORE_COUNT(path_a) != 2)
      break; /* audible start + note consumption have not both landed */
    stage = PCP_VERIFY_CHECK;
    /* fall through */
  case PCP_VERIFY_CHECK: {
    Track *ta = w->tracks ? w->tracks->data : NULL;
    const char *tip = "(none)";
    if (ta) {
      GtkWidget *row = row_for_track(w->playlist_box, 0);
      const char *rt = row ? gtk_widget_get_tooltip_text(row) : NULL;
      if (rt && rt[0])
        tip = rt;
    }
    g_printerr("[playcount] replayed %s plays=%" G_GINT64_FORMAT
               " live=%" G_GINT64_FORMAT " tooltip=%s\n",
               g_path_get_basename(path_a), STORE_COUNT(path_a),
               ta ? ta->play_count : -1, tip);
    ticks = 0;
    stage = PCP_VERIFY_SMART;
    break;
  }

  case PCP_VERIFY_SMART: {
    const char *sname = g_getenv("CASCARA_PLAYCOUNT_SMART");
    if (!sname || !sname[0]) {
      g_printerr("[playcount] smart=(unset)\n");
      stage = PCP_DONE;
      break;
    }
    smart_show(w, sname);
    guint n = 0;
    GString *s = g_string_new(NULL);
    for (GList *l = w->tracks; l; l = l->next, n++)
      g_string_append_printf(s, "%s%s",
                             s->len ? "," : "",
                             g_path_get_basename(((Track *)l->data)->path));
    g_printerr("[playcount] smart %s rows=%u [%s]\n", sname, n, s->str);
    g_string_free(s, TRUE);
    stage = PCP_DONE;
    break;
  }

  case PCP_DONE:
  default:
    g_free(path_a);
    g_free(path_b);
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }
  #undef STORE_COUNT
  return G_SOURCE_CONTINUE;
}

/* Favorites probe (RELEASE_GOALS 0.4.0 §3 E2E): CASCARA_FAV_PROBE=show|toggle
 * drives the migrated star state against the real app. "show" binds the
 * Favorites view once the launch scan has settled and reports its rows;
 * "toggle" flips the star of CASCARA_FAV_TOGGLE_PATH — live hash, row and
 * store together — and reports the before/after states. The headless
 * counterpart of the favorites wiring; run 7 of tests/library_e2e.sh
 * asserts on the lines. Polls while scan jobs are in flight, like the
 * library-view probe, so the view never binds against a half-updated
 * store. */
static gboolean fav_probe_cb(gpointer user_data) {
  AppWin *w = user_data;
  static int ticks = 0;
  if (++ticks > 150) { /* ~60 s: the scans never settled */
    g_printerr("[fav] probe timed out waiting for the launch scan\n");
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }
  if (launch_scan_owed(w))
    return G_SOURCE_CONTINUE; /* the launch rescan still owes: retry */

  const char *mode = g_getenv("CASCARA_FAV_PROBE");
  if (mode && mode[0] == 't') { /* "toggle" */
    const char *p = g_getenv("CASCARA_FAV_TOGGLE_PATH");
    if (!p || !*p) {
      g_printerr("[fav] toggle needs CASCARA_FAV_TOGGLE_PATH\n");
    } else {
      gboolean was = favorites_is_starred(w, p);
      favorites_toggle_path(w, p);
      g_printerr("[fav] toggle %s: %d -> %d\n", p, was,
                 favorites_is_starred(w, p));
    }
  } else { /* "show" */
    favorites_show(w);
    GString *s = g_string_new(NULL);
    for (GList *l = w->tracks; l; l = l->next) {
      char *b = g_path_get_basename(((Track *)l->data)->path);
      g_string_append_printf(s, "%s%s", s->len ? "," : "", b);
      g_free(b);
    }
    g_printerr("[fav] show rows=%u [%s]\n", g_list_length(w->tracks),
               s->str);
    g_string_free(s, TRUE);
  }
  if (w->app)
    g_application_quit(G_APPLICATION(w->app));
  return G_SOURCE_REMOVE;
}

/* Live-monitoring probe (RELEASE_GOALS 0.4.0 §1 E2E): CASCARA_MON_PROBE=1
 * with CASCARA_MON_SRC=<file to copy> drives the watch tree against the
 * real app. Once the launch scan has settled it copies the source into the
 * first registered folder, waits for the debounced rescan to index it — and
 * for the bound Library view to show it — then deletes the file and waits
 * for the scan to flag it missing. No manual rescan anywhere: this is the
 * §1 DoD's copy-in / delete-flag cycle, and the [mon] lines are what
 * tests/library_e2e.sh run 8 asserts on. */
static gboolean mon_probe_cb(gpointer user_data) {
  AppWin *w = user_data;
  static int phase = 0; /* 0 settle, 1 copy, 2 wait added, 3 wait flagged */
  static int ticks = 0;
  static char *dest = NULL, *key = NULL;
  if (phase == 0) {
    if (++ticks > 300) { /* ~60 s: the scans never settled */
      g_printerr("[mon] probe timed out waiting for the launch scan\n");
      if (w->app)
        g_application_quit(G_APPLICATION(w->app));
      return G_SOURCE_REMOVE;
    }
    if (launch_scan_owed(w))
      return G_SOURCE_CONTINUE; /* the launch rescan still owes: retry */
    GPtrArray *folders = w->lib ? library_list_folders(w->lib, NULL) : NULL;
    const char *src = g_getenv("CASCARA_MON_SRC");
    if (!folders || folders->len == 0 || !src || !*src) {
      g_printerr("[mon] probe needs a registered folder and "
                 "CASCARA_MON_SRC\n");
      if (folders)
        g_ptr_array_free(folders, TRUE);
      if (w->app)
        g_application_quit(G_APPLICATION(w->app));
      return G_SOURCE_REMOVE;
    }
    dest = g_build_filename((const char *)folders->pdata[0], "mon_probe.mp3",
                            NULL);
    g_ptr_array_free(folders, TRUE);
    GError *err = NULL;
    GFile *s = g_file_new_for_path(src);
    GFile *d = g_file_new_for_path(dest);
    gboolean copied =
        g_file_copy(s, d, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &err);
    g_object_unref(s);
    g_object_unref(d);
    if (!copied) {
      g_printerr("[mon] copy of %s failed: %s\n", src,
                 err ? err->message : "unknown error");
      g_clear_error(&err);
      if (w->app)
        g_application_quit(G_APPLICATION(w->app));
      return G_SOURCE_REMOVE;
    }
    key = library_normalize_path(dest);
    g_printerr("[mon] copied %s -> %s\n", src, dest);
    phase = 1;
    ticks = 0;
    return G_SOURCE_CONTINUE;
  }
  if (phase == 1) {
    if (++ticks > 150) { /* ~30 s: the debounced rescan never landed */
      g_printerr("[mon] added=0 (timed out)\n");
      if (w->app)
        g_application_quit(G_APPLICATION(w->app));
      return G_SOURCE_REMOVE;
    }
    LibraryTrack *t = NULL;
    GError *err = NULL;
    gboolean found = library_get(w->lib, key, &t, &err);
    g_clear_error(&err);
    if (!found)
      return G_SOURCE_CONTINUE;
    /* The DoD's other half: a bound Library view shows the new row within
     * seconds — the scan's apply path refreshes views exactly like a manual
     * rescan does, so this is the same refresh under a watch trigger. */
    library_show(w);
    gboolean in_view = FALSE;
    for (GList *l = w->tracks; l; l = l->next)
      if (!g_strcmp0(((Track *)l->data)->path, key)) {
        in_view = TRUE;
        break;
      }
    g_printerr("[mon] added=1 view=%d\n", in_view);
    library_track_free(t);
    /* Now the delete half: the file vanishes, the next debounced scan must
     * flag it missing (flagged, never deleted — §1's rule). */
    GError *derr = NULL;
    GFile *d = g_file_new_for_path(dest);
    if (!g_file_delete(d, NULL, &derr))
      g_printerr("[mon] delete of %s failed: %s\n", dest,
                 derr ? derr->message : "unknown error");
    g_clear_error(&derr);
    g_object_unref(d);
    phase = 2;
    ticks = 0;
    return G_SOURCE_CONTINUE;
  }
  if (++ticks > 150) {
    g_printerr("[mon] flagged=0 (timed out)\n");
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }
  LibraryTrack *t = NULL;
  gboolean found = library_get(w->lib, key, &t, NULL);
  if (found && t->missing) {
    g_printerr("[mon] flagged=1\n");
    library_track_free(t);
    if (w->app)
      g_application_quit(G_APPLICATION(w->app));
    return G_SOURCE_REMOVE;
  }
  if (found)
    library_track_free(t);
  return G_SOURCE_CONTINUE;
}

/* Corrupt-store recovery probe (RELEASE_GOALS 0.4.0 §4 E2E):
 * CASCARA_STORE_PROBE=1 makes the window, once the launch rescan has
 * settled, report the recovery facts — whether this launch rebuilt a
 * refused store, the toast text, the replayed folder count and the
 * re-indexed track count — and quit. tests/store_recovery_e2e.sh drives
 * it: corrupt the store between launches and assert the whole cycle. */
static gboolean store_probe_cb(gpointer user_data) {
  AppWin *w = user_data;
  if (launch_scan_owed(w))
    return G_SOURCE_CONTINUE;
  const char *toast =
      w->toast_label ? gtk_label_get_text(GTK_LABEL(w->toast_label)) : "";
  gint64 tracks = w->lib ? library_count(w->lib, NULL) : -1;
  GPtrArray *folders = w->lib ? library_list_folders(w->lib, NULL) : NULL;
  g_printerr("[store-probe] recovered=%d toast=%s folders=%u tracks=%" G_GINT64_FORMAT "\n",
             store_recovered_flag(), toast, folders ? folders->len : 0,
             tracks);
  if (folders)
    g_ptr_array_free(folders, TRUE);
  if (w->app)
    g_application_quit(G_APPLICATION(w->app));
  return G_SOURCE_REMOVE;
}

void on_window_map(GtkWidget *win, gpointer user_data) {
  AppWin *w = user_data;
  /* Position restore and the drift-guard capture are X11-only: on Wayland
   * the position is compositor-controlled (a client cannot set it), so
   * there is nothing to schedule there. Size restoration is backend-
   * agnostic and already happened in build_window via
   * gtk_window_set_default_size. */
  if (x11_available()) {
    if (w->saved_x || w->saved_y)
      g_timeout_add(200, apply_saved_position, w);
    g_timeout_add(1200, record_resting_position, w);
  }
  if (g_getenv("CASCARA_GEOM_PROBE"))
    g_timeout_add(1500, geom_probe_cb, w);
  if (g_getenv("CASCARA_LIBVIEW_PROBE"))
    g_timeout_add(400, libview_probe_cb, w);
  if (g_getenv("CASCARA_BROWSER_PROBE"))
    g_timeout_add(400, browser_probe_cb, w);
  if (g_getenv("CASCARA_PLAYCOUNT_PROBE"))
    g_timeout_add(100, playcount_probe_cb, w);
  if (g_getenv("CASCARA_FAV_PROBE"))
    g_timeout_add(400, fav_probe_cb, w);
  if (g_getenv("CASCARA_MON_PROBE"))
    g_timeout_add(200, mon_probe_cb, w);
  if (g_getenv("CASCARA_STORE_PROBE"))
    g_timeout_add(200, store_probe_cb, w);
}

void build_window(AppWin *w) {
  w->window = gtk_application_window_new(w->app);
  g_signal_connect(w->window, "close-request", G_CALLBACK(on_window_close_request), w);
  gtk_window_set_title(GTK_WINDOW(w->window), "Cascara");
  /* Window geometry (RELEASE_GOALS §2): the remembered size wins when sane,
   * otherwise the stock 820x560; the remembered position lands on map. */
  int dw = w->saved_w, dh = w->saved_h;
  if (dw < 400 || dh < 300) { dw = 820; dh = 560; }
  gtk_window_set_default_size(GTK_WINDOW(w->window), dw, dh);
  g_signal_connect(w->window, "map", G_CALLBACK(on_window_map), w);

  /* Live monitoring (0.4.0 §1): libmon's debounced change callback queues
   * the folder's ordinary background scan — set once per window, before
   * any folder is watched (the launch rescan idle watches them). */
  libmon_set_change_cb(mon_change_cb, w);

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

  w->title_label = gtk_label_new(_("No track loaded"));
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
  gtk_widget_set_tooltip_text(prev_btn, _("Previous (P)"));
  g_signal_connect(prev_btn, "clicked", G_CALLBACK(on_prev_clicked), w);

  w->play_icon = gtk_image_new_from_icon_name("media-playback-start-symbolic");
  w->play_button = gtk_button_new();
  gtk_button_set_child(GTK_BUTTON(w->play_button), w->play_icon);
  gtk_widget_add_css_class(w->play_button, "play-button");
  gtk_widget_set_tooltip_text(w->play_button, _("Play / Pause (Space)"));
  g_signal_connect(w->play_button, "clicked", G_CALLBACK(on_play_clicked), w);

  GtkWidget *next_btn = gtk_button_new();
  gtk_button_set_icon_name(GTK_BUTTON(next_btn), "media-skip-forward-symbolic");
  gtk_widget_add_css_class(next_btn, "transport");
  gtk_widget_set_tooltip_text(next_btn, _("Next (N)"));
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
  w->loudnorm_button = gtk_button_new_with_label(_("Norm"));
  gtk_widget_add_css_class(w->loudnorm_button, "transport");
  gtk_widget_set_sensitive(w->loudnorm_button, rgvolume_available);
  gtk_widget_set_tooltip_text(w->loudnorm_button, _("Loudness normalization (L)"));
  g_signal_connect(w->loudnorm_button, "clicked", G_CALLBACK(on_loudnorm_clicked), w);

  /* Track-change notifications (RELEASE_GOALS 0.2.0 §3): on/off toggle for
   * the GNotification now-playing announce; on by default, persisted with
   * the other playback settings. Same mode-active pattern as loudnorm. */
  w->notify_button = gtk_button_new_with_label(_("Notify"));
  gtk_widget_add_css_class(w->notify_button, "transport");
  gtk_widget_set_tooltip_text(w->notify_button, _("Track notifications"));
  g_signal_connect(w->notify_button, "clicked", G_CALLBACK(on_notify_clicked), w);

  /* Crossfade (RELEASE_GOALS 0.3.0 §4): overlap seconds 0-10 between tracks;
   * 0 = off (default). Value is set before the signal connects so startup
   * does not fire a spurious settings_save.
   *
   * The spin lives in a popover hung off a small menu button on the controls
   * row: a GtkSpinButton's minimum width is 142 px on this GTK (and
   * size_request cannot pull it below its own minimum), while the controls
   * row sets the window's minimum width — inline, it clamped a restored
   * 900 px window to ~1025 px and broke the 0.2.0 §3 geometry-restore
   * probe. A popover surface is anchored to its button and does not
   * constrain the window's size at all. */
  w->xfade_spin = gtk_spin_button_new_with_range(0, 10, 1);
  gtk_spin_button_set_digits(GTK_SPIN_BUTTON(w->xfade_spin), 0);
  gtk_spin_button_set_value(GTK_SPIN_BUTTON(w->xfade_spin), w->crossfade_s);
  g_signal_connect(w->xfade_spin, "value-changed", G_CALLBACK(on_xfade_changed), w);

  GtkWidget *xfade_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start(xfade_box, 12);
  gtk_widget_set_margin_end(xfade_box, 12);
  gtk_widget_set_margin_top(xfade_box, 12);
  gtk_widget_set_margin_bottom(xfade_box, 12);
  GtkWidget *xfade_title = gtk_label_new(_("Crossfade (seconds)"));
  gtk_label_set_xalign(GTK_LABEL(xfade_title), 0.0);
  gtk_box_append(GTK_BOX(xfade_box), w->xfade_spin);
  GtkWidget *xfade_hint = gtk_label_new(
      _("Overlap the outgoing and incoming tracks. 0 = off."));
  gtk_label_set_wrap(GTK_LABEL(xfade_hint), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(xfade_hint), 30);
  gtk_label_set_xalign(GTK_LABEL(xfade_hint), 0.0);
  gtk_box_append(GTK_BOX(xfade_box), xfade_hint);
  GtkWidget *xfade_pop = gtk_popover_new();
  gtk_popover_set_child(GTK_POPOVER(xfade_pop), xfade_box);

  w->xfade_button = gtk_menu_button_new();
  gtk_menu_button_set_label(GTK_MENU_BUTTON(w->xfade_button), _("xfade"));
  gtk_menu_button_set_popover(GTK_MENU_BUTTON(w->xfade_button), xfade_pop);
  gtk_widget_set_tooltip_text(w->xfade_button,
      _("Crossfade seconds: overlap the outgoing and incoming tracks (0 = off)"));

  GtkWidget *transport = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_halign(transport, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(transport), prev_btn);
  gtk_box_append(GTK_BOX(transport), w->play_button);
  gtk_box_append(GTK_BOX(transport), next_btn);

  GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_set_halign(controls, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(controls), transport);
  gtk_box_append(GTK_BOX(controls), w->repeat_button);
  gtk_box_append(GTK_BOX(controls), w->shuffle_button);
  gtk_box_append(GTK_BOX(controls), w->loudnorm_button);
  gtk_box_append(GTK_BOX(controls), w->notify_button);
  gtk_box_append(GTK_BOX(controls), w->volume_scale);
  gtk_box_append(GTK_BOX(controls), w->xfade_button);
  gtk_box_append(GTK_BOX(controls), w->mute_button);

  update_mode_buttons(w);
  update_mute_button(w);
  update_loudnorm_button(w);
  update_notify_button(w);
  /* update_group_button() is *not* called here: the group button and the
   * playlist header label it writes to are created further down, and calling
   * it on the half-built window would assert on NULL widgets (and leave the
   * toolbar showing "off" while a persisted grouping is on). It is called
   * once the toolbar exists, below. */

  /* Playlist */
  w->playlist_box = gtk_list_box_new();
  /* Multi-selection (RELEASE_GOALS 0.3.0 §2 "Edit Tags dialog"): Ctrl+click
   * adds rows to the selection for a bulk tag edit. Playback and restore
   * still collapse it to the current track — select_only_row() clears first,
   * because gtk_list_box_select_row() ADDS in this mode. */
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(w->playlist_box),
                                  GTK_SELECTION_MULTIPLE);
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

  w->playlist_header_label = gtk_label_new(_("Playlist"));
  gtk_widget_set_halign(w->playlist_header_label, GTK_ALIGN_START);
  gtk_widget_set_hexpand(w->playlist_header_label, TRUE);
  gtk_label_set_ellipsize(GTK_LABEL(w->playlist_header_label),
                          PANGO_ELLIPSIZE_END);
  gtk_widget_add_css_class(w->playlist_header_label, "playlist-header");

  /* Named playlists (RELEASE_GOALS §3 "Named playlists"): the "Playlists"
   * picker on the header row. The popover's content is rebuilt by
   * refresh_playlist_menu() — one button per saved playlist plus the
   * save/rename/delete/new actions. */
  w->playlist_menu_button = gtk_button_new_with_label(_("Playlists"));
  gtk_widget_set_tooltip_text(w->playlist_menu_button,
                              _("Saved playlists: load, save, rename, delete"));
  gtk_widget_set_valign(w->playlist_menu_button, GTK_ALIGN_CENTER);
  /* The picker is a small transient dialog window, not a popover: a popover
   * anchored mid-window is height-capped to the space below the anchor (measured
   * ~220px here), and the scrolled list — the only shrinkable child — collapses
   * to a sliver with its rows clipped. A dialog window sizes to its content
   * with no space cap. */
  w->playlist_popover = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(w->playlist_popover), _("Playlists"));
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

  /* Library browser (RELEASE_GOALS 0.4.0 §2): the side-pane toggle. The
   * pane itself is built in the assembly below (hidden until this shows
   * it); the button carries the mode-active pattern while it is open. */
  w->browser_toggle = gtk_button_new_with_label(_("Browser"));
  gtk_widget_set_tooltip_text(
      w->browser_toggle,
      _(("Browse the library by artist, album, genre and year")));
  gtk_widget_set_valign(w->browser_toggle, GTK_ALIGN_CENTER);
  g_signal_connect(w->browser_toggle, "clicked",
                   G_CALLBACK(on_browser_toggled), w);
  gtk_box_append(GTK_BOX(header_row), w->browser_toggle);

  /* Library (RELEASE_GOALS 0.4.0 §1 "Folder registration"): the
   * registered-folders manager — rescan one folder or all, unregister. */
  GtkWidget *library_btn = gtk_button_new_with_label(_("Library"));
  gtk_widget_set_tooltip_text(library_btn,
                              _("Registered library folders: rescan, "
                                "unregister"));
  gtk_widget_set_valign(library_btn, GTK_ALIGN_CENTER);
  g_signal_connect(library_btn, "clicked",
                   G_CALLBACK(on_library_clicked), w);
  gtk_box_append(GTK_BOX(header_row), library_btn);

  /* Search / filter (RELEASE_GOALS §2): a live filter on its own row above
   * the playlist. The entry's secondary icon doubles as the clear button;
   * a capture-phase key controller on the entry lets Escape clear the
   * query (and then leave the box) before the entry sees the key. */
  w->search_entry = gtk_entry_new();
  gtk_widget_set_hexpand(w->search_entry, TRUE);
  gtk_entry_set_placeholder_text(GTK_ENTRY(w->search_entry),
                                 _("Search title, artist, album\342\200\246")); /* … */
  gtk_entry_set_icon_from_icon_name(GTK_ENTRY(w->search_entry),
                                    GTK_ENTRY_ICON_PRIMARY, "edit-find-symbolic");
  gtk_entry_set_icon_from_icon_name(GTK_ENTRY(w->search_entry),
                                    GTK_ENTRY_ICON_SECONDARY, "edit-clear-symbolic");
  gtk_entry_set_icon_activatable(GTK_ENTRY(w->search_entry),
                                 GTK_ENTRY_ICON_SECONDARY, TRUE);
  gtk_entry_set_icon_tooltip_text(GTK_ENTRY(w->search_entry),
                                  GTK_ENTRY_ICON_SECONDARY, _("Clear filter"));
  gtk_widget_set_tooltip_text(w->search_entry,
                              _("Filter the playlist (/ or Ctrl+F, Esc clears)"));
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
    char *tip = g_strdup_printf(_(("Sort by %s — click: ascending, "
                                   "descending, off")),
                                _(sort_column_name(col)));
    gtk_widget_set_tooltip_text(btn, tip);
    g_free(tip);
    GtkWidget *lbl = gtk_label_new(_(sort_column_name(col)));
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

  GtkWidget *add_btn = gtk_button_new_with_label(_("Add files\342\200\246")); /* … */
  g_signal_connect(add_btn, "clicked", G_CALLBACK(on_add_clicked), w);
  /* Add folder (RELEASE_GOALS §3): recursive scan of a whole directory. */
  GtkWidget *add_folder_btn =
      gtk_button_new_with_label(_("Add folder\342\200\246")); /* … */
  gtk_widget_set_tooltip_text(add_folder_btn,
                              _(("Recursively add a folder's audio files, "
                                 "sorted by filename")));
  g_signal_connect(add_folder_btn, "clicked",
                   G_CALLBACK(on_add_folder_clicked), w);
  GtkWidget *remove_btn = gtk_button_new_with_label(_("Remove"));
  g_signal_connect(remove_btn, "clicked", G_CALLBACK(on_remove_clicked), w);
  GtkWidget *clear_btn = gtk_button_new_with_label(_("Clear"));
  g_signal_connect(clear_btn, "clicked", G_CALLBACK(on_clear_clicked), w);

  /* Edit tags (RELEASE_GOALS 0.3.0 §2): the tag editor on the selection
   * (Ctrl+click adds rows for the bulk edit). Gated to writable formats —
   * update_tagedit_button() maintains sensitivity and tooltip wherever the
   * selection moves. */
  GtkWidget *tagedit_btn =
      gtk_button_new_with_label(_("Edit tags\342\200\246")); /* … */
  g_signal_connect_swapped(tagedit_btn, "clicked",
                           G_CALLBACK(prompt_tag_editor), w);
  /* Clear the field when the button goes away: window teardown destroys the
   * toolbar before the list box releases its rows, and the selection release
   * fires row-selected — which would otherwise reach update_tagedit_button()
   * with a finalized widget (Gtk-CRITICAL GTK_IS_WIDGET at shutdown). The
   * child's ::destroy is emitted before its memory is freed, so the NULL
   * guard in update_tagedit_button() then covers the whole window of risk. */
  g_signal_connect(tagedit_btn, "destroy",
                   G_CALLBACK(on_tag_button_destroyed), w);
  w->tagedit_button = tagedit_btn;

  /* Guess tags (RELEASE_GOALS 0.3.0 §2 "Filename guessing"): suggestions
   * from "Artist - Title"-style filenames for the selection — or the whole
   * playlist with nothing selected — reviewed row by row before anything
   * is written. Same writability gate as the editor (update_guess_button
   * maintains it wherever the selection moves) and the same destroy
   * handler covers the teardown window above. */
  GtkWidget *guess_btn =
      gtk_button_new_with_label(_("Guess tags\342\200\246")); /* … */
  g_signal_connect_swapped(guess_btn, "clicked",
                           G_CALLBACK(prompt_filename_guess), w);
  g_signal_connect(guess_btn, "destroy",
                   G_CALLBACK(on_tag_button_destroyed), w);
  w->guess_button = guess_btn;

  /* Album grouping is a view option rather than a list action, so a spacer
   * pushes it to the right edge of the toolbar. */
  w->group_button = gtk_button_new_with_label(_("Group by album"));
  gtk_widget_add_css_class(w->group_button, "transport");
  g_signal_connect(w->group_button, "clicked", G_CALLBACK(on_group_clicked), w);

  GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand(spacer, TRUE);

  GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append(GTK_BOX(toolbar), add_btn);
  gtk_box_append(GTK_BOX(toolbar), add_folder_btn);
  gtk_box_append(GTK_BOX(toolbar), remove_btn);
  gtk_box_append(GTK_BOX(toolbar), clear_btn);
  gtk_box_append(GTK_BOX(toolbar), w->tagedit_button);
  gtk_box_append(GTK_BOX(toolbar), w->guess_button);
  gtk_box_append(GTK_BOX(toolbar), spacer);
  gtk_box_append(GTK_BOX(toolbar), w->group_button);

  /* Now that both widgets exist, sync the toggle to the persisted state. */
  update_group_button(w);
  update_tagedit_button(w); /* empty library: the gate starts insensitive */
  update_guess_button(w);

  /* Assemble */
  GtkWidget *main_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_margin_top(main_box, 16);
  gtk_widget_set_margin_bottom(main_box, 16);
  gtk_widget_set_margin_start(main_box, 20);
  gtk_widget_set_margin_end(main_box, 20);

  gtk_box_append(GTK_BOX(main_box), now_row);
  gtk_box_append(GTK_BOX(main_box), seek_box);
  gtk_box_append(GTK_BOX(main_box), controls);

  /* Library browser split (0.4.0 §2): the pane beside the playlist area,
   * hidden until the header row's "Browser" toggle shows it. right_col
   * carries everything that used to sit below the controls, so with the
   * pane hidden the window lays out exactly as it did before. */
  GtkWidget *right_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_vexpand(right_col, TRUE);
  gtk_box_append(GTK_BOX(right_col), toolbar);
  gtk_box_append(GTK_BOX(right_col),
                 gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
  gtk_box_append(GTK_BOX(right_col), header_row);
  gtk_box_append(GTK_BOX(right_col), search_row);
  gtk_box_append(GTK_BOX(right_col), col_headers);
  gtk_box_append(GTK_BOX(right_col), scroll);

  GtkWidget *mid = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
  gtk_widget_set_vexpand(mid, TRUE);
  w->browser_panel = build_browser_panel(w);
  gtk_box_append(GTK_BOX(mid), w->browser_panel);
  gtk_box_append(GTK_BOX(mid), right_col);
  gtk_box_append(GTK_BOX(main_box), mid);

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
