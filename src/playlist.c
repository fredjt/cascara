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
#include "i18n.h"
#include "smart.h"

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
/* Filename guessing (RELEASE_GOALS 0.3.0 §2): the pure pattern parser the
 * "Guess tags…" dialog reviews its suggestions with. */
#include "nameguess.h"
#include "m3u.h"
#include "favorites.h"
#include "library.h"
#include "mpris.h"

#ifndef G_FUNC
#define G_FUNC(f) ((void (*)(void))(f))
#endif

#include "cascara.h"

/* Column sort (RELEASE_GOALS §2 "Column headers + sortable playlist")  */
/* ------------------------------------------------------------------ */
/* settings.ini spelling of the same columns. */
 gboolean sort_cmp_desc;
/* Orders one album's entries by the global display rank (see build_sort_order). */
/* ------------------------------------------------------------------ */
/* Album grouping (RELEASE_GOALS §2)                                   */
/* ------------------------------------------------------------------ */
/* Albums alphabetically; the synthetic "(no album)" group always sorts last. */
/* ------------------------------------------------------------------ */
/* Drag-to-reorder (RELEASE_GOALS §3 "Move tracks")                    */
/* ------------------------------------------------------------------ */
 int reorder_debug_on = -1;
/* ------------------------------------------------------------------ */
/* Session persistence (RELEASE_GOALS §3 "Playlist persistence")       */
/* ------------------------------------------------------------------ */
/* Tick checkpoint cadence while playing (see on_tick). */
/* Last checkpoint timestamp (monotonic µs) of the tick-driven saves. */
 gint64 session_last_save_us = 0;
 gboolean session_saving_paused = FALSE;
/* ------------------------------------------------------------------ */
/* Named playlists (RELEASE_GOALS §3 "Named playlists")                */
/* ------------------------------------------------------------------ */
/* Write the store back (best effort, like every other config write). */
/* The saved playlist names (the file's groups), collation-sorted. */
/* Save the live list under a new name and bind to it. */
/* Move a playlist's group to a new name (all keys carry over). */
/* Remove a playlist; the live list stays as it is, unbound. */
/* ---- the name prompt (save as / rename / new) --------------------- */
/* The small modal name entry shared by the three prompt flows. */
/* ---- picker menu handlers ------------------------------------------ */
/* gtk_alert_dialog_choose callback; response 1 = "New playlist". */
/* Closing the picker just hides it; the window is reused across opens. */
/* "Playlists" button: refresh then show the picker dialog. */
/* ------------------------------------------------------------------ */
/* Signals                                                             */

const char *sort_column_name(SortColumn c) {
  /* Display names: N_()-marked for xgettext (static initializer); the
   * matching _() happens at display time (update_sort_headers, the column
   * header bar in ui.c). Persistence uses sort_column_ini() — unaffected. */
  static const char *names[] = {"", N_("Title"), N_("Artist"), N_("Album"),
                                N_("Length")};
  return names[c];
}

const char *sort_column_ini(SortColumn c) {
  static const char *names[] = {"none", "title", "artist", "album", "length"};
  return names[c];
}

SortColumn parse_sort_column(const char *name) {
  for (int i = SORT_NONE; i <= SORT_LENGTH; i++)
    if (g_strcmp0(name, sort_column_ini((SortColumn)i)) == 0)
      return (SortColumn)i;
  return SORT_NONE; /* unknown or missing: the natural order */
}

const char *track_artist_text(const Track *t) {
  if (t->artist && t->artist[0]) return t->artist;
  if (t->album_artist && t->album_artist[0]) return t->album_artist;
  return "";
}

char *sort_key_text(SortColumn col, const Track *t) {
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

int cmp_sort_key(gconstpointer pa, gconstpointer pb) {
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

int cmp_group_entry_pos(gconstpointer pa, gconstpointer pb) {
  const GroupEntry *a = pa, *b = pb;
  return a->pos < b->pos ? -1 : (a->pos > b->pos ? 1 : 0);
}

void build_sort_order(AppWin *w, GArray *all, GArray **order_out,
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

void update_sort_headers(AppWin *w) {
  static const char *up = "\342\226\262";   /* ▲ */
  static const char *down = "\342\226\274"; /* ▼ */
  for (SortColumn c = SORT_TITLE; c <= SORT_LENGTH; c++) {
    if (!w->sort_header_button[c]) continue; /* defensive: pre-window callers */
    gboolean active = (w->sort_col == c);
    char *text = active ? g_strdup_printf("%s %s", _(sort_column_name(c)),
                                          w->sort_desc ? down : up)
                        : g_strdup(_(sort_column_name(c)));
    gtk_label_set_text(GTK_LABEL(w->sort_header_label[c]), text);
    g_free(text);
    if (active)
      gtk_widget_add_css_class(w->sort_header_button[c], "sorted");
    else
      gtk_widget_remove_css_class(w->sort_header_button[c], "sorted");
  }
}

char *album_group_key(const Track *t) {
  if (!t->album[0])
    return g_strdup("(no album)");
  char *who = g_utf8_strdown(t->album_artist[0] ? t->album_artist : t->artist, -1);
  char *title = g_utf8_strdown(t->album, -1);
  char *key = g_strdup_printf("%s\x1f%s", who, title); /* \x1f: cannot occur in a title */
  g_free(who);
  g_free(title);
  return key;
}

AlbumGroup *find_group(AppWin *w, const char *key) {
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

int cmp_group_entry(gconstpointer pa, gconstpointer pb) {
  const GroupEntry *a = pa, *b = pb;
  if (a->disc && b->disc && a->disc != b->disc) return a->disc < b->disc ? -1 : 1;
  if (a->track && b->track && a->track != b->track) return a->track < b->track ? -1 : 1;
  return a->index < b->index ? -1 : (a->index > b->index ? 1 : 0);
}

int cmp_album_group(gconstpointer pa, gconstpointer pb) {
  const AlbumGroup *a = pa, *b = pb;
  gboolean a_none = !a->album || !a->album[0];
  gboolean b_none = !b->album || !b->album[0];
  if (a_none || b_none) return a_none ? (b_none ? 0 : 1) : -1;
  return g_utf8_collate(a->album, b->album);
}

void clear_groups(AppWin *w) {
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

void compute_view(AppWin *w) {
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

char *album_header_meta(const AlbumGroup *g, guint n_shown,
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

/* ------------------------------------------------------------------ */
/* Favorites (RELEASE_GOALS 0.2.0 §1 "Favorites")                      */
/* ------------------------------------------------------------------ */
/* The star state lives in the library store's star column (RELEASE_GOALS
 * 0.4.0 §3 "Favorites migration" moved favorites.kf into it); favorites.c
 * remains the pure kf module — the migration's reader and the degraded-
 * mode fallback for when the store was refused at launch. This is the
 * AppWin wiring: the row's star button, the F key's target, the targeted
 * row refresh and — while the Favorites view is showing — the removal of
 * un-starred tracks. favorites_show() and on_favorites_pick_clicked() sit
 * further down, next to bind_playlist() they unbind through. */

void favorites_init(AppWin *w) {
  if (w->favorites)
    return; /* already loaded; both launch paths are idempotent */
  if (w->lib) {
    /* The store is the single home for per-path state (0.4.0 §3): the
     * launch migration moved favorites.kf into the star column, so the
     * live hash seeds from the store. */
    GError *err = NULL;
    GPtrArray *paths = library_list_starred(w->lib, &err);
    w->favorites =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if (paths) {
      for (guint i = 0; i < paths->len; i++)
        g_hash_table_add(w->favorites,
                         g_strdup((const char *)paths->pdata[i]));
      g_ptr_array_free(paths, TRUE);
    } else {
      g_warning("[cascara] favorites: the starred query failed: %s",
                err ? err->message : "unknown error");
      g_clear_error(&err);
    }
    return;
  }
  /* Degraded mode (0.4.0 §1: a refused store disables the library but
   * never the player): favorites.kf keeps its 0.3.0 role — the stars
   * load from it and toggles write it — until a launch with a working
   * store migrates them. */
  char *path = favorites_path();
  w->favorites = favorites_load(path);
  g_free(path);
}

gboolean favorites_is_starred(AppWin *w, const char *path) {
  return favorites_has(w->favorites, path);
}

/* Re-draw one row's star button from the hash. Targeted instead of a full
 * rebuild so scroll position, selection and the now-playing mark survive
 * a star toggle. */
static void favorites_update_row(AppWin *w, const char *path) {
  guint n = g_list_length(w->tracks);
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c;
       c = gtk_widget_get_next_sibling(c)) {
    RowRef *r = row_ref(c);
    if (!r || r->header || !r->star || r->track >= n)
      continue;
    Track *t = g_list_nth_data(w->tracks, r->track);
    if (!t || g_strcmp0(t->path, path) != 0)
      continue;
    gboolean starred = favorites_is_starred(w, path);
    gtk_button_set_label(GTK_BUTTON(r->star),
                         starred ? "\342\230\205" : "\342\230\206"); /* ★ / ☆ */
    if (starred) {
      gtk_widget_add_css_class(r->star, "starred");
      gtk_widget_set_tooltip_text(r->star, _("Remove from favorites (F)"));
    } else {
      gtk_widget_remove_css_class(r->star, "starred");
      gtk_widget_set_tooltip_text(r->star, _("Add to favorites (F)"));
    }
  }
}

/* The live half of the bullet: while the Favorites view is showing, a
 * track that loses its star leaves the list. Mirrors on_remove_clicked's
 * index bookkeeping for the removed track. */
static void favorites_drop_from_view(AppWin *w, const char *path) {
  guint idx = G_MAXUINT, i = 0;
  for (GList *l = w->tracks; l; l = l->next, i++) {
    if (g_strcmp0(((Track *)l->data)->path, path) == 0) {
      idx = i;
      break;
    }
  }
  if (idx == G_MAXUINT)
    return;
  Track *t = g_list_nth_data(w->tracks, idx);
  gboolean was_current = (idx == w->current);
  w->tracks = g_list_remove(w->tracks, t);
  free_track(t);
  if (was_current) {
    seek_cancel(w);
    player_destroy(&w->player);
    if (w->current >= g_list_length(w->tracks))
      w->current = g_list_length(w->tracks) ? w->current - 1 : G_MAXUINT;
  } else if (idx < w->current) {
    w->current--;
  }
  invalidate_queue(w);
  rebuild_playlist_rows(w);
  save_session(w);
}

/* One flip's store side (RELEASE_GOALS 0.4.0 §3): the tracks table is
 * the permanent home of the star. Starring first makes sure the path is
 * stored — the live row's metadata when there is a row (indexing
 * refreshes metadata and never touches state), a bare entry when there
 * is not (a 0.3.0-era playlist path, or a file that has since vanished,
 * which also gets the missing flag) — because a star on a path the
 * store never saw would be lost at the next restart, and the kf is
 * retired. The bare entry's fingerprint stays zero, so the next scan or
 * ingest fills its metadata in. Un-star of a never-stored path is a
 * no-op in the store. Errors warn; the live hash and the row stay
 * correct either way. */
static void fav_store_star(AppWin *w, const char *path, gboolean starred) {
  GError *err = NULL;
  if (starred) {
    for (GList *l = w->tracks; l; l = l->next) {
      Track *t = l->data;
      if (g_strcmp0(t->path, path) == 0) {
        library_index_track(w, t); /* row metadata; state untouched */
        break;
      }
    }
    LibraryTrack *have = NULL;
    gboolean stored = library_get(w->lib, path, &have, &err);
    g_clear_error(&err);
    if (have)
      library_track_free(have);
    if (!stored) {
      LibraryMeta m;
      memset(&m, 0, sizeof m);
      m.duration = -1; /* unknown until a scan reads the tags */
      if (!library_upsert(w->lib, path, &m, &err)) {
        g_warning("[cascara] star: could not store %s: %s", path,
                  err ? err->message : "unknown error");
        g_clear_error(&err);
        return; /* the hash and the row are right; the store lags */
      }
      g_clear_error(&err);
      if (!g_file_test(path, G_FILE_TEST_IS_REGULAR) &&
          !library_set_missing(w->lib, path, TRUE, &err))
        g_warning("[cascara] star: could not flag %s missing: %s", path,
                  err ? err->message : "unknown error");
      g_clear_error(&err);
    }
  }
  if (!library_set_star(w->lib, path, starred, &err)) {
    /* FALSE without an error just means "not stored" — an un-star of a
     * path the store never saw has nothing to update and loses nothing
     * (the hash owns it live, and the kf is retired only alongside a
     * working store). */
    if (err)
      g_warning("[cascara] star write failed for %s: %s", path,
                err->message);
    g_clear_error(&err);
  }
}

void favorites_toggle_path(AppWin *w, const char *path) {
  if (!path || !*path)
    return;
  if (!w->favorites)
    favorites_init(w); /* defensive: the store is loaded before any rows */
  gboolean starred = favorites_toggle(w->favorites, path);
  if (w->lib) {
    fav_store_star(w, path, starred); /* the store write (0.4.0 §3) */
  } else {
    /* Degraded mode: favorites.kf is still the only home. */
    char *fp = favorites_path();
    favorites_store(fp, w->favorites);
    g_free(fp);
  }
  favorites_update_row(w, path);
  if (w->favorites_view && !starred)
    favorites_drop_from_view(w, path);
}

/* F: toggle the star of the selected row's track, falling back to the
 * now-playing one when nothing is selected (the two stay in step through
 * on_row_selected, so the fallback is rarely a real choice). */
void favorites_toggle_selected(AppWin *w) {
  guint idx = G_MAXUINT;
  GtkListBoxRow *sel =
      gtk_list_box_get_selected_row(GTK_LIST_BOX(w->playlist_box));
  RowRef *r = sel ? row_ref(GTK_WIDGET(sel)) : NULL;
  if (r && !r->header)
    idx = r->track;
  if (idx == G_MAXUINT)
    idx = w->current;
  if (idx == G_MAXUINT || idx >= g_list_length(w->tracks))
    return;
  Track *t = g_list_nth_data(w->tracks, idx);
  if (t)
    favorites_toggle_path(w, t->path);
}

/* Star-button click: toggle the favorite of the row this button belongs
 * to. The path rides on the button as data, so one handler serves every
 * row without a lookup. */
static void on_fav_toggle_clicked(GtkButton *btn, gpointer user_data) {
  const char *path = g_object_get_data(G_OBJECT(btn), "cascara-fav-path");
  if (path)
    favorites_toggle_path((AppWin *)user_data, path);
}


/* ---- Play counts & last played (RELEASE_GOALS 0.4.0 §3) --------------- */
/*
 * The counting rule (probed and documented, per the bullet): a track is
 * counted when it becomes ACTUALLY AUDIBLE — the first buffer through the
 * pipeline's volume element (the AudioTrace probe timestamps exactly that
 * moment) while the player is PLAYING. ui.c's on_tick consumes the note
 * player_attach() parked in the trace and calls play_note_audible() here.
 * The consequences, all intended:
 *   - a prewarm build counts nothing: the worker attaches no probe and
 *     parks no note; the note is parked when the claimed pipeline is
 *     attached, and fires on its first buffer — so the gapless switch
 *     counts the incoming track exactly once;
 *   - a seek rebuffer counts nothing: the note is consumed at the first
 *     buffer and first_us stays set for the pipeline's life;
 *   - a crossfade hand-over counts: crossfade_finish attaches the incoming
 *     pipeline, whose next buffer is its audible start;
 *   - a session-restored track counts on resume, not on load: the restore
 *     path attaches while PAUSED, and the tick only consumes under
 *     PL_PLAYING;
 *   - a repeat-one replay counts nothing further: replay_current_cb
 *     resets the trace (freeing any note) without re-parking one.
 * Surfacing: the row tooltip below, and the smart-playlist genre /
 * play_count rule fields (smart.c). Track fields are populated from the
 * store at every ingest and store-backed view build (ui.c add_tracks_ext,
 * row_from_library), so the counts survive restarts.
 */

/* The tooltip text for one track, or NULL when it has nothing to say: never
 * played, or missing — a missing row keeps the missing tooltip (the more
 * urgent fact; the play history stays in the store). */
static char *play_tooltip_text(const Track *t) {
  if (t->missing || t->play_count <= 0)
    return NULL;
  /* The count is formatted before the translation: a G_GINT64_FORMAT
   * macro inside _() does not survive xgettext's literal concatenation,
   * and a "%s" holding a plain integer translates the same everywhere. */
  char nbuf[32];
  g_snprintf(nbuf, sizeof nbuf, "%" G_GINT64_FORMAT, t->play_count);
  if (t->last_played > 0) {
    GDateTime *dt = g_date_time_new_from_unix_local(
        (gint64)t->last_played / G_USEC_PER_SEC);
    char *day = dt ? g_date_time_format(dt, "%Y-%m-%d") : NULL;
    if (dt)
      g_date_time_unref(dt);
    char *s = day ? g_strdup_printf(_("Played %s× · last %s"), nbuf, day)
                  : NULL;
    g_free(day);
    return s;
  }
  return g_strdup_printf(_("Played %s×"), nbuf);
}

/* Refresh the play tooltip of every visible row of `path` in place — the
 * targeted update the star button gets in favorites_update_row — so a row
 * built before the count changed gains its tooltip without a rebuild
 * (selection, scroll position and the now-playing mark survive). */
static void play_update_row_tooltips(AppWin *w, const char *path) {
  guint n = g_list_length(w->tracks);
  for (GtkWidget *c = gtk_widget_get_first_child(w->playlist_box); c;
       c = gtk_widget_get_next_sibling(c)) {
    RowRef *r = row_ref(c);
    if (!r || r->header || r->track >= n)
      continue;
    Track *t = g_list_nth_data(w->tracks, r->track);
    if (!t || g_strcmp0(t->path, path) != 0)
      continue;
    char *tip = play_tooltip_text(t);
    if (!tip)
      continue; /* missing rows keep theirs; count-0 rows were built bare */
    gtk_widget_set_tooltip_text(c, tip);
    GtkWidget *box = gtk_widget_get_first_child(c); /* the row's child box */
    if (box)
      gtk_widget_set_tooltip_text(box, tip);
    g_free(tip);
  }
}

/* One audible start (ui.c on_tick): the store increments play_count and
 * stamps last_played, the live Track structs of this path follow (the
 * smart-playlist rules evaluate those, so every later evaluation — a
 * rebind, a new add — sees the current counts for the rest of the
 * session), and the visible rows refresh in place. A path the store does
 * not hold (the store failed to open, or the upsert never ran) still
 * updates the live rows: the session state is what the UI shows. */
void play_note_audible(AppWin *w, const char *path) {
  if (!path || !*path)
    return;
  gint64 now = g_get_real_time(); /* µs epoch, like library_note_scan */
  if (w->lib) {
    char *key = library_normalize_path(path);
    if (!library_mark_played(w->lib, key, now, NULL))
      g_warning("[cascara] play note: %s is not in the store", path);
    g_free(key);
  }
  for (GList *l = w->tracks; l; l = l->next) {
    Track *t = l->data;
    if (g_strcmp0(t->path, path) == 0) {
      t->play_count++;
      t->last_played = now;
    }
  }
  play_update_row_tooltips(w, path);
}


GtkWidget *make_row(AppWin *w, const Track *t, guint track, guint group) {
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

  /* Missing-flagged track (RELEASE_GOALS 0.4.0 §2 "Library view"): the file
   * was gone at the last scan. The row keeps its stored metadata but draws
   * dimmed, and the tooltip says why — hovering the labels keeps their own
   * hints, so the missing note goes on the row and its box (the areas the
   * labels do not cover). Playing one toasts and skips (select_and_play). */
  if (t->missing) {
    gtk_widget_add_css_class(row, "track-missing");
    gtk_widget_set_tooltip_text(row, _(("File missing — the file is no "
                                        "longer on disk")));
    gtk_widget_set_tooltip_text(box, _(("File missing — the file is no "
                                        "longer on disk")));
  } else {
    /* Play counts (RELEASE_GOALS 0.4.0 §3): "Played 3× · last
     * 2026-12-10" on the row and its box — the same areas the missing
     * note uses. play_tooltip_text() says NULL for never-played tracks,
     * and the in-place refresh after an audible start lives in
     * play_update_row_tooltips(). */
    char *play_tip = play_tooltip_text(t);
    if (play_tip) {
      gtk_widget_set_tooltip_text(row, play_tip);
      gtk_widget_set_tooltip_text(box, play_tip);
      g_free(play_tip);
    }
  }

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

  /* Star toggle (RELEASE_GOALS 0.2.0 §1 "Favorites"): trailing, after the
   * length column, so the aligned Title/Artist/Album/Length columns keep
   * their pitch in the flat view. Non-focusable: Tab stays on the rows,
   * and F / the right-click menu cover keyboard and pointer users. */
  gboolean starred = favorites_is_starred(w, t->path);
  GtkWidget *star =
      gtk_button_new_with_label(starred ? "\342\230\205" : "\342\230\206");
  gtk_widget_add_css_class(star, "row-star");
  if (starred)
    gtk_widget_add_css_class(star, "starred");
  gtk_widget_set_focusable(star, FALSE);
  gtk_widget_set_valign(star, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text(star, starred ? _("Remove from favorites (F)")
                                            : _("Add to favorites (F)"));
  g_object_set_data_full(G_OBJECT(star), "cascara-fav-path", g_strdup(t->path),
                         g_free);
  g_signal_connect(star, "clicked", G_CALLBACK(on_fav_toggle_clicked), w);

  gtk_box_append(GTK_BOX(box), name);
  gtk_box_append(GTK_BOX(box), artist);
  gtk_box_append(GTK_BOX(box), album);
  gtk_box_append(GTK_BOX(box), dur);
  gtk_box_append(GTK_BOX(box), star);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
  /* The row itself carries the path too: the right-click menu reads it
   * from wherever the press landed. */
  g_object_set_data_full(G_OBJECT(row), "cascara-fav-path", g_strdup(t->path),
                         g_free);
  attach_row_ref(row, FALSE, track, group, artist, album, star);

  /* Draggable only while the flat, unsorted view is showing (RELEASE_GOALS
   * §3 "Move tracks"): attach_drag_source() is the whole drag side — see
   * that section for what a drop does to the canonical order. */
  if (reorder_draggable(w))
    attach_drag_source(row, w, t->path);
  reorder_flag_trace(w, "make_row");
  return row;
}

GtkWidget *make_header_row(const AlbumGroup *g, guint n_shown,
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
      gtk_label_new(g->album && g->album[0] ? g->album : _("(no album)"));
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
  attach_row_ref(row, TRUE, 0, group, NULL, NULL, NULL);
  return row;
}

void rebuild_playlist_rows(AppWin *w) {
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
  update_tagedit_button(w); /* the selection moved with the rebuild too */
  update_guess_button(w);
}

void refresh_playlist_marks(AppWin *w) {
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

gboolean reorder_debug(void) {
  if (reorder_debug_on < 0)
    reorder_debug_on = (g_getenv("CASCARA_REORDER_DEBUG") &&
                        g_strcmp0(g_getenv("CASCARA_REORDER_DEBUG"), "0") != 0) ? 1 : 0;
  return reorder_debug_on;
}

gboolean reorder_draggable(AppWin *w) {
  return !w->group_by_album && w->sort_col == SORT_NONE;
}

void reorder_flag_trace(AppWin *w, const char *where) {
  if (reorder_debug())
    g_printerr("[reorder] flags @ %s: w=%p group=%d sort=%d\n", where, (void *)w,
               w->group_by_album, (int)w->sort_col);
}

void clear_reorder_line(AppWin *w) {
  if (w->reorder_line_row) {
    gtk_widget_remove_css_class(w->reorder_line_row, "drop-before");
    gtk_widget_remove_css_class(w->reorder_line_row, "drop-after");
    w->reorder_line_row = NULL;
  }
  w->reorder_line_after = FALSE;
}

void set_reorder_line(AppWin *w, GtkWidget *row, gboolean after) {
  if (w->reorder_line_row == row && w->reorder_line_after == after)
    return;
  clear_reorder_line(w);
  w->reorder_line_row = row;
  w->reorder_line_after = after;
  gtk_widget_add_css_class(row, after ? "drop-after" : "drop-before");
}

GtkListBoxRow *reorder_target_row(AppWin *w, double y, gboolean *after) {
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

void on_row_drag_begin(GtkDragSource *source, GdkDrag *drag, gpointer u) {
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

void on_row_drag_end(GtkDragSource *source, GdkDrag *drag,
                            gboolean delete_data, gpointer u) {
  (void)source; (void)drag; (void)delete_data;
  clear_reorder_line((AppWin *)u); /* no-op after a drop; removes a line
                                    * left behind by an unobserved end */
}

gboolean on_row_drag_cancel(GtkDragSource *source, GdkDrag *drag,
                                   GdkDragCancelReason reason, gpointer u) {
  (void)source; (void)drag; (void)reason;
  clear_reorder_line((AppWin *)u);
  return FALSE; /* let GTK play its usual drag-cancelled animation */
}

void attach_drag_source(GtkWidget *row, AppWin *w, const char *path) {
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

GdkDragAction on_reorder_motion(GtkDropTarget *target,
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

void on_reorder_leave(GtkDropTarget *target, gpointer user_data) {
  (void)target;
  clear_reorder_line((AppWin *)user_data);
}

gboolean on_reorder_drop(GtkDropTarget *target, GValue *value,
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

void move_selected_track(AppWin *w, gboolean down) {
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

char *session_path(void) {
  const char *xdg = g_getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "session.ini", NULL);
  return g_build_filename(g_get_user_config_dir(), "cascara", "session.ini", NULL);
}

char *session_store_path(const char *path) {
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

guint write_path_keys(GKeyFile *kf, const char *group, AppWin *w) {
  guint i = 0;
  for (GList *l = w->tracks; l; l = l->next, i++) {
    Track *t = l->data;
    char *key = g_strdup_printf("path%u", i);
    /* g_key_file_set_string copies; session_store_path() hands back a fresh
     * allocation (strdup/realpath/build_filename) that would otherwise leak
     * on every save — caught by LSan on the 0.4.0 §2 library-view probe. */
    char *stored = session_store_path(t->path);
    g_key_file_set_string(kf, group, key, stored);
    g_free(stored);
    g_free(key);
  }
  return i;
}

void write_state_keys(GKeyFile *kf, const char *group, AppWin *w) {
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

void save_session(AppWin *w) {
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

void activate_saved_group(AppWin *w, GKeyFile *kf,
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
      player_load(w, t);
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

void restore_session(AppWin *w) {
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

char *playlists_path(void) {
  const char *xdg = g_getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "playlists.ini", NULL);
  return g_build_filename(g_get_user_config_dir(), "cascara", "playlists.ini",
                          NULL);
}

GKeyFile *playlists_load(void) {
  char *path = playlists_path();
  GKeyFile *kf = g_key_file_new();
  if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
    g_key_file_free(kf);
    kf = NULL;
  }
  g_free(path);
  return kf;
}

void playlists_store(GKeyFile *kf) {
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

gint cmp_playlist_name(gconstpointer a, gconstpointer b) {
  return g_utf8_collate((const char *)a, (const char *)b);
}

GSList *playlist_names(GKeyFile *kf) {
  GSList *names = NULL;
  if (!kf)
    return NULL;
  gsize n = 0;
  gchar **groups = g_key_file_get_groups(kf, &n);
  for (gsize i = 0; i < n; i++)
    /* The "rules" key marks a smart playlist (smart.h); it is not a named
     * playlist and must not bind as one. */
    if (!g_key_file_has_key(kf, groups[i], "rules", NULL))
      names = g_slist_prepend(names, g_strdup(groups[i]));
  g_strfreev(groups);
  return g_slist_sort(names, cmp_playlist_name);
}

char *playlist_name_normalize(const char *raw, char **error) {
  *error = NULL;
  if (!raw) {
    *error = g_strdup(_("The name is empty."));
    return NULL;
  }
  char *name = g_strstrip(g_strdup(raw));
  if (!name[0]) {
    *error = g_strdup(_("The name is empty."));
    g_free(name);
    return NULL;
  }
  for (const char *p = name; *p; p++) {
    guint8 c = (guint8)*p;
    /* Structural for GKeyFile (groups are written raw), corrupting for a
     * line-based file, or invisible. UTF-8 continuation bytes are >= 0x80
     * and pass, so accented/CJK names are fine. */
    if (c < 0x20 || c == 0x7f || c == '=' || c == '[' || c == ']') {
      *error = g_strdup(_(("The name cannot contain '=', '[', ']' or "
                           "control characters.")));
      g_free(name);
      return NULL;
    }
  }
  return name;
}

void update_playlist_header(AppWin *w) {
  if (!w->playlist_header_label)
    return; /* not built yet */
  /* " — " separators stay code-side (punctuation); the words translate. */
  GString *s = g_string_new(_("Playlist"));
  /* Exactly one live view at a time (clear_live_playlist resets the flags),
   * so the header names one thing: the star view, the bound smart ruleset,
   * or the bound playlist. The smart clause is what tells a live smart view
   * apart from an unbound scratch list — on the real desktop it read just
   * "Playlist" while filtering. */
  if (w->favorites_view) {
    g_string_append(s, " \342\200\224 "); /* — */
    g_string_append(s, _("\342\230\205 Favorites")); /* ★ Favorites */
  } else if (w->library_view) {
    g_string_append(s, " \342\200\224 "); /* — */
    g_string_append(s, _("\342\231\253 Library")); /* ♫ Library */
  } else if (w->browser_view) {
    /* A browser node view: the ♫ marks the store-backed views, and the
     * node's own label says which one is bound. */
    g_string_append(s, " \342\200\224 "); /* — */
    g_string_append_printf(s, "\342\231\253 %s", /* ♫ */
                           w->browser_desc ? w->browser_desc
                                           : _(("Browser")));
  } else if (w->smart_bound && w->smart_bound[0]) {
    g_string_append_printf(s, " \342\200\224 %s", w->smart_bound); /* — */
  } else if (w->playlist_name && w->playlist_name[0]) {
    g_string_append_printf(s, " \342\200\224 %s", w->playlist_name); /* — */
  }
  if (w->group_by_album) {
    g_string_append(s, " \342\200\224 "); /* — */
    g_string_append(s, _("grouped by album"));
  }
  gtk_label_set_text(GTK_LABEL(w->playlist_header_label), s->str);
  g_string_free(s, TRUE);
}

void bind_playlist(AppWin *w, const char *name ) {
  g_free(w->playlist_name);
  w->playlist_name = (name && name[0]) ? g_strdup(name) : NULL;
  settings_save(w);
  update_playlist_header(w);
  refresh_playlist_menu(w);
}

/* ---- the Favorites view (RELEASE_GOALS 0.2.0 §1) ------------------- */

/* Load the starred tracks into the live list as a scratch, unbound view —
 * what the picker's pinned "★ Favorites" entry does. Unbinding first
 * matters: a bound session dual-writes every save into the named playlist,
 * and this view must never be poured into it. Paths that no longer exist
 * are skipped, but their stars stay: bring the file back and the track
 * returns with it (the documented by-path limitation cuts both ways). */
void favorites_show(AppWin *w) {
  if (!w->favorites)
    favorites_init(w);
  if (w->playlist_name && w->playlist_name[0])
    bind_playlist(w, NULL);

  GList *paths = NULL;
  GHashTableIter it;
  gpointer k, v;
  g_hash_table_iter_init(&it, w->favorites);
  while (g_hash_table_iter_next(&it, &k, &v)) {
    if (g_file_test((const char *)k, G_FILE_TEST_IS_REGULAR))
      paths = g_list_append(paths, g_strdup((const char *)k));
  }

  clear_live_playlist(w); /* also resets favorites_view */
  w->favorites_view = TRUE;
  if (paths) {
    add_tracks(w, paths, FALSE, FALSE); /* steals `paths`; saves the session */
  } else {
    save_session(w); /* empty view: persist it, like Clear does */
  }
  update_playlist_header(w); /* "Playlist — ★ Favorites" */
}

void on_favorites_pick_clicked(GtkButton *btn, gpointer user_data) {
  (void)btn;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  favorites_show(w);
}

/* ---- the Library view (RELEASE_GOALS 0.4.0 §2) ----------------------- */

/* Bind the whole store into the live list as a scratch, unbound view — what
 * the picker's pinned "♫ Library" entry does. Unlike favorites_show() the
 * rows come from the STORE, not from a disk re-read: every indexed track is
 * listed — missing-flagged ones included, with their stored metadata (the
 * scans keep it fresh) — so the view works even for files that are gone.
 * Re-clicking the entry re-reads the store, which is how the view stays a
 * live reflection of it; a completed scan also mirrors metadata and flag
 * changes onto the live rows (scan_refresh_tracks). The view is never saved
 * into a playlist, renamed or deleted (the Favorites rules — and "Library"
 * is a reserved name too). */
/* One live row from one store entry — the copy every store-backed view
 * (the Library view, a browser node view) builds its list from. The row
 * owns its strings, so the view outlives the query array and any tree
 * rebuild. */
static Track *row_from_library(const LibraryTrack *lt) {
  Track *t = g_new0(Track, 1);
  t->path = g_strdup(lt->path);
  t->title = g_strdup(lt->title);
  t->artist = g_strdup(lt->artist);
  t->album = g_strdup(lt->album);
  t->album_artist = g_strdup(lt->album_artist);
  t->date = g_strdup(lt->date);
  t->genre = g_strdup(lt->genre);
  t->track = lt->track;
  t->disc = lt->disc;
  t->rg_gain_db = lt->rg_gain_db;
  t->duration = lt->duration;
  t->missing = lt->missing;
  /* Play state (RELEASE_GOALS 0.4.0 §3): the store-backed views carry the
   * counts into the live rows, so tooltips and smart play_count rules see
   * them from the first rebuild after a restart. */
  t->play_count = lt->play_count;
  t->last_played = lt->last_played;
  return t;
}

void library_show(AppWin *w) {
  if (!w->lib) {
    /* The store could not be opened at launch: the picker does not offer
     * the entry, so this is belt-and-braces only. */
    show_toast(w, _(("The library store is not available")));
    return;
  }
  /* Query BEFORE touching the live list: a failed read must leave whatever
   * is showing exactly as it was. */
  GError *err = NULL;
  GPtrArray *arr = library_list_all(w->lib, &err);
  if (!arr) {
    g_warning("[cascara] library list failed: %s",
              err ? err->message : "unknown error");
    show_toast(w, _(("Could not read the library")));
    g_clear_error(&err);
    return;
  }

  if (w->playlist_name && w->playlist_name[0])
    bind_playlist(w, NULL); /* the view must never be poured into a playlist */
  clear_live_playlist(w); /* resets every live-view flag (incl. browser) */
  w->library_view = TRUE;

  for (guint i = 0; i < arr->len; i++)
    w->tracks = g_list_append(w->tracks, row_from_library(arr->pdata[i]));
  g_ptr_array_free(arr, TRUE);

  invalidate_queue(w);
  rebuild_playlist_rows(w);
  save_session(w); /* the view is session state, like any list (§2 DoD) */
  update_playlist_header(w); /* "Playlist — ♫ Library" */
  if (gap_debug())
    g_printerr("[library] view: %u rows\n", g_list_length(w->tracks));
}

/* The Library browser's node views (RELEASE_GOALS 0.4.0 §2): bind exactly
 * the tracks one tree node selects, in the node's playback order
 * (browser_sort_tracks — album nodes strict disc/track, the §2 DoD),
 * through the same scratch-unbound machinery library_show uses. The rows
 * are copies, so the view outlives a tree rebuild; the borrowed node
 * pointer is kept only so the UI can skip a redundant rebind. */
void browser_bind_node(AppWin *w, const BrowserNode *node) {
  if (!w->lib || !node)
    return;
  /* Query BEFORE touching the live list, exactly like library_show: a
   * failed read leaves whatever is showing as it was. */
  GError *err = NULL;
  GPtrArray *arr = library_list_all(w->lib, &err);
  if (!arr) {
    g_warning("[cascara] library list failed: %s",
              err ? err->message : "unknown error");
    show_toast(w, _(("Could not read the library")));
    g_clear_error(&err);
    return;
  }
  GPtrArray *sel = g_ptr_array_new();
  for (guint i = 0; i < arr->len; i++)
    if (browser_node_matches(node, arr->pdata[i]))
      g_ptr_array_add(sel, arr->pdata[i]); /* borrowed rows */
  browser_sort_tracks(sel, node);

  if (w->playlist_name && w->playlist_name[0])
    bind_playlist(w, NULL); /* the view must never be poured into a playlist */
  clear_live_playlist(w); /* resets every live-view flag (incl. browser) */
  w->browser_view = TRUE;
  w->browser_bound = node;
  g_free(w->browser_desc);
  w->browser_desc = browser_node_desc(node);

  for (guint i = 0; i < sel->len; i++)
    w->tracks = g_list_append(w->tracks, row_from_library(sel->pdata[i]));
  /* TRUE frees the array's own pdata buffer as well — the rows are
   * borrowed from `arr` and carry no free func, so nothing of theirs is
   * touched (FALSE would leak the buffer; ASan caught exactly that). */
  g_ptr_array_free(sel, TRUE);
  g_ptr_array_free(arr, TRUE);

  invalidate_queue(w);
  rebuild_playlist_rows(w);
  save_session(w); /* the view is session state, like any list (§2 DoD) */
  update_playlist_header(w); /* "Playlist — ♫ <node>" */
  if (gap_debug())
    g_printerr("[browser] view: %s — %u rows\n", w->browser_desc,
               g_list_length(w->tracks));
}

void on_library_pick_clicked(GtkButton *btn, gpointer user_data) {
  (void)btn;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  library_show(w);
}

/* ---- Smart playlists (RELEASE_GOALS 0.2.0 §1) ------------------------- */

static SmartPlaylist *smart_find(AppWin *w, const char *name) {
  for (GList *l = w->smart; l; l = l->next)
    if (g_strcmp0(((SmartPlaylist *)l->data)->name, name) == 0)
      return l->data;
  return NULL;
}

/* Load the saved rule sets at launch; a missing or broken playlists.ini
 * simply leaves the picker without smart entries. */
void smart_init(AppWin *w) {
  GList *loaded = NULL;
  GKeyFile *kf = playlists_load();
  if (kf) {
    loaded = smart_load(kf);
    g_key_file_free(kf);
  }
  g_list_free_full(w->smart, (GDestroyNotify)smart_playlist_free);
  w->smart = loaded;
}

static guint smart_count(AppWin *w, const SmartPlaylist *p) {
  guint n = 0;
  for (GList *l = w->tracks; l; l = l->next)
    if (smart_eval(p, l->data))
      n++;
  return n;
}

/* Write the rule sets back, replacing every previous smart group: Delete
 * must really delete, and a group for a removed name must not linger in the
 * same file the named playlists live in. */
void smart_persist(AppWin *w) {
  GKeyFile *kf = g_key_file_new();
  char *path = playlists_path();
  if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
    g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
  g_free(path);
  gsize ng = 0;
  gchar **groups = g_key_file_get_groups(kf, &ng);
  for (gsize i = 0; i < ng; i++)
    if (g_key_file_has_key(kf, groups[i], "rules", NULL))
      g_key_file_remove_group(kf, groups[i], NULL);
  g_strfreev(groups);
  smart_store(kf, w->smart);
  playlists_store(kf);
  g_key_file_free(kf);
}

/* Bind a smart playlist as a live view, the way favorites_show() does for
 * the stars: evaluate the current list, hand the matches to add_tracks(),
 * and let later mutations keep the view honest (smart_filter_view on add). */
void smart_show(AppWin *w, const char *name) {
  SmartPlaylist *p = smart_find(w, name);
  if (!p)
    return;
  if (w->playlist_name && w->playlist_name[0])
    bind_playlist(w, NULL);

  GList *paths = NULL;
  for (GList *l = w->tracks; l; l = l->next)
    if (smart_eval(p, l->data))
      paths = g_list_append(paths, g_strdup(((Track *)l->data)->path));

  clear_live_playlist(w); /* resets favorites_view; smart flags follow */
  w->favorites_view = FALSE;
  w->smart_view = TRUE;
  g_free(w->smart_bound);
  w->smart_bound = g_strdup(name);
  if (paths)
    add_tracks(w, paths, FALSE, FALSE); /* steals `paths` */
  else
    save_session(w); /* empty view: persist it, like Clear does */
  update_playlist_header(w);
  refresh_playlist_menu(w);
}

/* The live half of "updates as tracks are added": called from add_tracks()
 * while a smart view is bound, so a track that fails the rules never lands
 * in the list. Removals need no hook — the row is already gone from
 * w->tracks. */
void smart_filter_view(AppWin *w) {
  if (!w->smart_view || !w->smart_bound)
    return;
  SmartPlaylist *p = smart_find(w, w->smart_bound);
  if (!p)
    return;
  for (GList *l = w->tracks; l;) {
    GList *next = l->next;
    if (!smart_eval(p, l->data)) {
      w->tracks = g_list_delete_link(w->tracks, l);
      free_track(l->data);
    }
    l = next;
  }
  guint len = g_list_length(w->tracks);
  if (w->current != G_MAXUINT && w->current >= len)
    w->current = len ? 0 : G_MAXUINT;
}

static void on_smart_pick_clicked(GtkButton *btn, gpointer user_data) {
  AppWin *w = user_data;
  const char *name =
      (const char *)g_object_get_data(G_OBJECT(btn), "cascara-name");
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  smart_show(w, name);
}

/* Drop a smart playlist from the store by name; a missing name is a no-op.
 * Shared by the picker's Delete button and the edit dialog's rename path. */
static void smart_remove(AppWin *w, const char *name) {
  GList *prev = NULL;
  for (GList *l = w->smart; l; l = l->next) {
    SmartPlaylist *p = l->data;
    if (g_strcmp0(p->name, name)) {
      prev = l;
      continue;
    }
    if (prev)
      prev->next = l->next;
    else
      w->smart = l->next;
    g_list_free_1(l);
    smart_playlist_free(p);
    return;
  }
}

static void on_smart_delete_clicked(GtkButton *btn, gpointer user_data) {
  AppWin *w = user_data;
  const char *name =
      (const char *)g_object_get_data(G_OBJECT(btn), "cascara-name");
  if (w->smart_bound && g_strcmp0(w->smart_bound, name) == 0) {
    w->smart_view = FALSE; /* the live rows stay; they are just unfiltered */
    g_free(w->smart_bound);
    w->smart_bound = NULL;
  }
  smart_remove(w, name);
  smart_persist(w);
  refresh_playlist_menu(w);
}

/* ---- Smart playlist edit dialog (RELEASE_GOALS 0.2.0 §1) ---------------- */

/* The dropdown labels are static tables, so N_() marks them for xgettext
 * (i18n.h: a runtime dgettext() call could not be an initializer); the _()
 * happens where the label is displayed — the model factories below build the
 * GtkStringList at display time. */
static const char *const smart_field_keys[SMART_FIELD_N] = {
    N_("Title"), N_("Artist"), N_("Album"), N_("Year"), N_("Length"),
    N_("Path"), N_("Genre"), N_("Play count")};
static const char *const smart_op_keys[SMART_OP_N] = {
    N_("contains"), N_("equals"), N_("starts with"), N_("is greater than")};

static GListModel *smart_field_model(void) {
  const char *labels[SMART_FIELD_N + 1];
  for (int i = 0; i < SMART_FIELD_N; i++)
    labels[i] = _(smart_field_keys[i]);
  labels[SMART_FIELD_N] = NULL;
  return G_LIST_MODEL(gtk_string_list_new(labels));
}

static GListModel *smart_op_model(void) {
  const char *labels[SMART_OP_N + 1];
  for (int i = 0; i < SMART_OP_N; i++)
    labels[i] = _(smart_op_keys[i]);
  labels[SMART_OP_N] = NULL;
  return G_LIST_MODEL(gtk_string_list_new(labels));
}

/* One rule row: [field dropdown][op dropdown][value entry][remove]. The row
 * struct rides on the row box as data, so removing the box frees the struct
 * with it; the widgets are plain children the box owns. */
typedef struct {
  GtkWidget *field; /* GtkDropDown */
  GtkWidget *op;    /* GtkDropDown */
  GtkWidget *value; /* GtkEntry */
} SmartRuleRow;

static void on_smart_rule_remove_clicked(GtkButton *btn, gpointer row) {
  (void)btn;
  gtk_box_remove(GTK_BOX(gtk_widget_get_parent(GTK_WIDGET(row))),
                 GTK_WIDGET(row));
}

static GtkWidget *smart_editor_new_row(const SmartRule *initial) {
  GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  SmartRuleRow *rr = g_new0(SmartRuleRow, 1);

  /* GtkDropDown's dispose drops the model it was handed (verified against
   * GTK 4.25 with a four-iteration repro), so sink the floating ref at
   * creation and let the dropdown own it for the widget's whole life.
   * Keeping an extra reference of our own — the earlier "the model rides on
   * the dropdown as data" fix — unref-ed freed memory on dialog destroy:
   * GLib-GObject-CRITICAL on every save, seen on the real desktop. */
  rr->field = gtk_drop_down_new(g_object_ref_sink(smart_field_model()), NULL);
  rr->op = gtk_drop_down_new(g_object_ref_sink(smart_op_model()), NULL);
  rr->value = gtk_entry_new();
  gtk_widget_set_hexpand(rr->value, TRUE);

  if (initial) {
    gtk_drop_down_set_selected(GTK_DROP_DOWN(rr->field), initial->field);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(rr->op), initial->op);
    gtk_editable_set_text(GTK_EDITABLE(rr->value), initial->value);
  }

  GtkWidget *rm = gtk_button_new_with_label("\342\234\225"); /* ✕ */
  gtk_widget_add_css_class(rm, "flat");
  gtk_widget_set_tooltip_text(rm, _("Remove this rule"));
  g_signal_connect(rm, "clicked", G_CALLBACK(on_smart_rule_remove_clicked),
                   row);

  gtk_box_append(GTK_BOX(row), rr->field);
  gtk_box_append(GTK_BOX(row), rr->op);
  gtk_box_append(GTK_BOX(row), rr->value);
  gtk_box_append(GTK_BOX(row), rm);

  g_object_set_data_full(G_OBJECT(row), "cascara-rule-row", rr, g_free);
  return row;
}

typedef struct {
  AppWin *w;
  char *editing; /* smart playlist being edited (NULL for a new one) */
  GtkWidget *name_entry;
  GtkWidget *rules_box;
} SmartEditor;

static void smart_editor_free(gpointer p) {
  SmartEditor *ed = p;
  g_free(ed->editing);
  g_free(ed);
}

static void on_smart_editor_add_rule(GtkButton *btn, gpointer rules_box) {
  (void)btn;
  gtk_box_append(GTK_BOX(rules_box), smart_editor_new_row(NULL));
}

static void on_smart_editor_save(GtkButton *btn, gpointer user_data) {
  (void)btn;
  GtkWidget *dlg = user_data;
  SmartEditor *ed = g_object_get_data(G_OBJECT(dlg), "cascara-smart");
  AppWin *w = ed->w;

  char *error = NULL;
  char *name = playlist_name_normalize(
      gtk_editable_get_text(GTK_EDITABLE(ed->name_entry)), &error);
  if (!name) {
    show_alert_on(dlg, _("Invalid playlist name"), error);
    return; /* the dialog stays open to fix the name */
  }
  /* Same reserved-name rule as named playlists: two "Favorites" rows in the
   * picker would be a lie (RELEASE_GOALS 0.2.0 §1), and so would a smart
   * playlist sharing the pinned view's "Library" name (0.4.0 §2). */
  if (!g_ascii_strcasecmp(name, "Favorites") ||
      !g_ascii_strcasecmp(name, "Library")) {
    show_alert_on(dlg, _("Name reserved"),
                  g_strdup(_(("\342\200\234Favorites\342\200\235 and \342\200\234Library\342\200\235 are the "
                              "built-in views; a smart playlist cannot use "
                              "those names.")))); /* “ ” */
    g_free(name);
    return;
  }
  /* Smart groups share playlists.ini with named playlists, so the name must
   * not collide with a named playlist's group. The "rules" key marks a smart
   * group (the same marker playlist_names() uses to keep smart playlists out
   * of the named list), and a same-named smart playlist is not a collision:
   * saving over it edits it (smart_upsert) — including the very playlist
   * this dialog is editing, which must be able to keep its own name. */
  GKeyFile *kf = playlists_load();
  gboolean named = kf && g_key_file_has_group(kf, name) &&
                   !g_key_file_has_key(kf, name, "rules", NULL);
  if (kf)
    g_key_file_free(kf);
  if (named) {
    show_alert_on(dlg, _("Name already used"),
                  g_strdup_printf(_(("A saved playlist is already named "
                                     "\342\200\234%s\342\200\235.")), name)); /* “ ” */
    g_free(name);
    return;
  }

  GList *rules = NULL;
  guint row_no = 0;
  for (GtkWidget *child = gtk_widget_get_first_child(ed->rules_box); child;
       child = gtk_widget_get_next_sibling(child)) {
    SmartRuleRow *rr = g_object_get_data(G_OBJECT(child), "cascara-rule-row");
    if (!rr)
      continue;
    row_no++;
    char *value = g_strstrip(g_strdup(
        gtk_editable_get_text(GTK_EDITABLE(rr->value))));
    if (!value[0]) {
      g_free(value);
      show_alert_on(dlg, _("Empty rule"),
                    g_strdup_printf(_("Rule %u needs a value."), row_no));
      g_list_free_full(rules, (GDestroyNotify)smart_rule_free);
      g_free(name);
      return;
    }
    rules = g_list_append(rules,
                          smart_rule_new((SmartField)gtk_drop_down_get_selected(
                                             GTK_DROP_DOWN(rr->field)),
                                         (SmartOp)gtk_drop_down_get_selected(
                                             GTK_DROP_DOWN(rr->op)),
                                         value));
    g_free(value); /* smart_rule_new copies */
  }
  if (!rules) {
    show_alert_on(dlg, _("No rules"),
                  g_strdup(_("Add at least one rule.")));
    g_free(name);
    return;
  }

  /* Renaming an edited playlist: drop the old entry so the store holds the
   * new name only — smart_persist() rewrites every smart group from
   * w->smart, so a stale entry would otherwise survive as a duplicate. */
  if (ed->editing && g_strcmp0(ed->editing, name))
    smart_remove(w, ed->editing);

  SmartPlaylist *p = smart_playlist_new(name);
  p->rules = rules; /* the playlist owns the rule list from here */
  smart_upsert(&w->smart, p);
  smart_persist(w);
  refresh_playlist_menu(w);
  /* A bound view follows the edit: rebind so the live rows use the new
   * rules (this also covers the rename case, where smart_bound still holds
   * the old name). */
  if (w->smart_bound &&
      (!g_strcmp0(w->smart_bound, name) ||
       (ed->editing && !g_strcmp0(w->smart_bound, ed->editing))))
    smart_show(w, name);
  gtk_window_destroy(GTK_WINDOW(dlg));
}

/* The edit dialog (RELEASE_GOALS 0.2.0 §1): "editing via a dialog" — the
 * only way rule sets are built in the app. editing == NULL opens a blank
 * "New smart playlist"; a name opens it pre-filled with that playlist's
 * rules, and saving under a different name renames it. */
void prompt_smart_playlist(AppWin *w, const char *editing) {
  GtkWidget *dlg = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dlg),
                       editing ? _("Edit smart playlist")
                               : _("New smart playlist"));
  gtk_window_set_transient_for(GTK_WINDOW(dlg), GTK_WINDOW(w->window));
  gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
  gtk_window_set_default_size(GTK_WINDOW(dlg), 560, -1);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_top(box, 16);
  gtk_widget_set_margin_bottom(box, 16);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);

  GtkWidget *hint = gtk_label_new(_("Name for the smart playlist:"));
  gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
  gtk_widget_set_halign(hint, GTK_ALIGN_START);
  GtkWidget *name_entry = gtk_entry_new();
  if (editing && editing[0])
    gtk_editable_set_text(GTK_EDITABLE(name_entry), editing);

  GtkWidget *rules_hint = gtk_label_new(_("Every rule must match (AND):"));
  gtk_label_set_xalign(GTK_LABEL(rules_hint), 0.0);
  gtk_widget_set_halign(rules_hint, GTK_ALIGN_START);
  gtk_widget_set_margin_top(rules_hint, 4);
  GtkWidget *rules_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);

  /* Editing: one row per saved rule; new: a single empty row to fill in. */
  const SmartPlaylist *existing = editing ? smart_find(w, editing) : NULL;
  if (existing) {
    for (GList *l = existing->rules; l; l = l->next)
      gtk_box_append(GTK_BOX(rules_box), smart_editor_new_row(l->data));
  } else {
    gtk_box_append(GTK_BOX(rules_box), smart_editor_new_row(NULL));
  }

  GtkWidget *add_btn = gtk_button_new_with_label(_("Add rule"));
  gtk_widget_set_halign(add_btn, GTK_ALIGN_START);
  g_signal_connect(add_btn, "clicked",
                   G_CALLBACK(on_smart_editor_add_rule), rules_box);

  GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(btns, GTK_ALIGN_END);
  gtk_widget_set_margin_top(btns, 4);
  GtkWidget *cancel_btn = gtk_button_new_with_label(_("Cancel"));
  g_signal_connect_swapped(cancel_btn, "clicked",
                           G_CALLBACK(gtk_window_destroy), dlg);
  GtkWidget *save_btn = gtk_button_new_with_label(_("Save"));
  gtk_widget_add_css_class(save_btn, "suggested-action");
  g_signal_connect(save_btn, "clicked",
                   G_CALLBACK(on_smart_editor_save), dlg);
  /* Enter in the name field is the same as clicking Save. */
  g_signal_connect(name_entry, "activate",
                   G_CALLBACK(on_smart_editor_save), dlg);

  gtk_box_append(GTK_BOX(btns), cancel_btn);
  gtk_box_append(GTK_BOX(btns), save_btn);
  gtk_box_append(GTK_BOX(box), hint);
  gtk_box_append(GTK_BOX(box), name_entry);
  gtk_box_append(GTK_BOX(box), rules_hint);
  gtk_box_append(GTK_BOX(box), rules_box);
  gtk_box_append(GTK_BOX(box), add_btn);
  gtk_box_append(GTK_BOX(box), btns);
  gtk_window_set_child(GTK_WINDOW(dlg), box);

  SmartEditor *ed = g_new0(SmartEditor, 1);
  ed->w = w;
  ed->editing = editing ? g_strdup(editing) : NULL;
  ed->name_entry = name_entry;
  ed->rules_box = rules_box;
  g_object_set_data_full(G_OBJECT(dlg), "cascara-smart", ed,
                         smart_editor_free);
  gtk_window_present(GTK_WINDOW(dlg));
}

static void on_smart_new_clicked(GtkButton *btn, gpointer user_data) {
  (void)btn;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  prompt_smart_playlist(w, NULL);
}

static void on_smart_edit_clicked(GtkButton *btn, gpointer user_data) {
  AppWin *w = user_data;
  const char *name =
      (const char *)g_object_get_data(G_OBJECT(btn), "cascara-name");
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  prompt_smart_playlist(w, name);
}

/* ---- tag editor dialog (RELEASE_GOALS 0.3.0 §2 "Edit Tags dialog") -------
 *
 * One dialog for the single-track and the bulk edit: the target set is the
 * multi-selection (Ctrl+click adds rows), falling back to the current track
 * when nothing is selected — the same fallback F and the row move use. A
 * single selection prefills the current values, read fresh from the file;
 * a bulk edit starts empty and applies only the non-empty fields, because
 * empty means "keep each file's own value" (explicit clearing is out of
 * scope for 0.3.0 and documented in the dialog's hint line).
 *
 * Save goes through the §1 writers (meta_write_tags, per file, atomic): a
 * field is only sent when the entry is non-empty AND — against the prefilled
 * single-track case — differs from the prefill, so an untouched prefill
 * never rewrites the file and a prefilled track "3" never clobbers a stored
 * "3/12" (the reader only parses the leading number). After a successful
 * write the affected Track structs are refreshed from disk, the rows are
 * rebuilt (the album grouping derives from album and album artist), a bound
 * smart view re-evaluates its rules through the existing smart_filter path,
 * and the now-playing labels plus the MPRIS metadata follow via
 * update_now_playing(). The session file stores paths only, so a restart
 * re-reads the new tags through add_tracks(). Cancel — and closing the
 * dialog — touch nothing.
 */

#define TAG_FIELD_COUNT 9

enum TagField {
  TAG_TITLE, TAG_ARTIST, TAG_ALBUM, TAG_ALBUM_ARTIST,
  TAG_TRACK, TAG_DISC, TAG_DATE, TAG_GENRE, TAG_COMMENT
};

typedef struct {
  AppWin *w;
  GtkWidget *entries[TAG_FIELD_COUNT];
  char *orig[TAG_FIELD_COUNT]; /* prefill text ("" in bulk mode) for diffing */
  GPtrArray *paths;            /* strdup'd targets, in selection order */
  /* Cover-art section — single-track mode only (NULL widgets in bulk):
   * the embedded picture, its mime · size status line, the Remove button,
   * and the file the section acts on (RELEASE_GOALS 0.3.0 §2). */
  GtkWidget *cover_img;
  GtkWidget *cover_status;
  GtkWidget *cover_remove;
  char *cover_path;
} TagEditor;

static void tag_editor_free(gpointer p) {
  TagEditor *ed = p;
  if (!ed) return;
  for (int i = 0; i < TAG_FIELD_COUNT; i++) g_free(ed->orig[i]);
  if (ed->paths) g_ptr_array_free(ed->paths, TRUE);
  g_free(ed->cover_path);
  g_free(ed);
}

/* The files the editor acts on: every selected non-header row, else the
 * current track. Paths are the stable identity — playback keeps running
 * behind the modal dialog, and a path survives any list mutation. */
static GPtrArray *tag_editor_paths(AppWin *w) {
  GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
  GList *sel = gtk_list_box_get_selected_rows(GTK_LIST_BOX(w->playlist_box));
  for (GList *l = sel; l; l = l->next) {
    RowRef *r = row_ref(GTK_WIDGET(l->data));
    if (!r || r->header || r->track >= g_list_length(w->tracks))
      continue;
    Track *t = g_list_nth_data(w->tracks, r->track);
    if (t) g_ptr_array_add(paths, g_strdup(t->path));
  }
  g_list_free(sel); /* the rows themselves are owned by the list box */
  if (paths->len == 0 && w->current != G_MAXUINT &&
      w->current < g_list_length(w->tracks)) {
    Track *t = g_list_nth_data(w->tracks, w->current);
    if (t) g_ptr_array_add(paths, g_strdup(t->path));
  }
  return paths;
}

/* The writers cover MP3 (ID3v2), OGG (Vorbis/Opus) and FLAC; the extension
 * gate mirrors that for the toolbar button and the E key. The writer stays
 * the authority at save time — it refuses anything else, and a refusal is
 * reported per file, never silently skipped. */
static gboolean path_tag_writable(const char *path) {
  static const char *const exts[] = {"mp3", "ogg", "oga", "flac", "opus"};
  const char *dot = strrchr(path, '.');
  if (!dot) return FALSE;
  char *ext = g_ascii_strdown(dot + 1, -1);
  gboolean ok = FALSE;
  for (guint i = 0; i < G_N_ELEMENTS(exts); i++)
    if (!g_strcmp0(ext, exts[i])) { ok = TRUE; break; }
  g_free(ext);
  return ok;
}

/* Gate for the toolbar button (and, through prompt_tag_editor's own check,
 * for the E accelerator): sensitive when the target set holds at least one
 * writable file; the tooltip says why it is not
 * (RELEASE_GOALS 0.3.0 §2 DoD: "disabled (with tooltip)"). */
void update_tagedit_button(AppWin *w) {
  if (!w->tagedit_button) return;
  GPtrArray *paths = tag_editor_paths(w);
  gboolean writable = FALSE;
  for (guint i = 0; i < paths->len; i++)
    if (path_tag_writable(paths->pdata[i])) { writable = TRUE; break; }
  gtk_widget_set_sensitive(w->tagedit_button, writable);
  char *tip;
  if (!writable && paths->len == 0)
    tip = g_strdup(_("Select a track to edit its tags"));
  else if (!writable)
    tip = g_strdup(_("Tag editing supports MP3, OGG and FLAC files"));
  else if (paths->len > 1)
    tip = g_strdup_printf(_("Edit the tags of %u selected tracks (E)"),
                          paths->len);
  else
    tip = g_strdup(_("Edit the tags of this track (E)"));
  gtk_widget_set_tooltip_text(w->tagedit_button, tip);
  g_free(tip);
  g_ptr_array_free(paths, TRUE);
}

static Track *track_for_path(AppWin *w, const char *path) {
  for (GList *l = w->tracks; l; l = l->next) {
    Track *t = l->data;
    if (!g_strcmp0(t->path, path)) return t;
  }
  return NULL;
}

/* Re-read a written file's tags into its Track struct: the rows, the
 * now-playing labels, the MPRIS metadata and the album grouping all derive
 * from these fields. The writers preserve the audio and every non-editable
 * tag (cover art, ReplayGain), so duration and gain do not move. */
static void track_refresh_tags(Track *t) {
  MetaTags tags;
  meta_read_tags(t->path, &tags);
  g_free(t->title);
  t->title = g_strdup(tags.title ? tags.title : "");
  g_free(t->artist);
  t->artist = g_strdup(tags.artist ? tags.artist : "");
  g_free(t->album);
  t->album = g_strdup(tags.album ? tags.album : "");
  g_free(t->album_artist);
  t->album_artist = g_strdup(tags.album_artist ? tags.album_artist : "");
  g_free(t->date);
  t->date = g_strdup(tags.date ? tags.date : "");
  g_free(t->genre);
  t->genre = g_strdup(tags.genre ? tags.genre : "");
  t->track = tags.track;
  t->disc = tags.disc;
  t->rg_gain_db = tags.rg_gain_db;
  meta_tags_free(&tags);
}

/* ---- Cover art in the tag editor (RELEASE_GOALS 0.3.0 §2) -----------------
 *
 * Cover art is per-file, so the section appears in single-track mode only:
 * a thumbnail of the embedded art (when this machine's pixbuf loaders can
 * decode the format), a status line naming what is embedded, and two
 * actions — "Set from file…" embeds a chosen JPEG/PNG verbatim through
 * meta_write_cover() (warning above COVER_WARN_BYTES but never refusing),
 * and "Remove cover" deletes the picture frame/key while leaving every
 * other tag untouched. Each action writes immediately — the dialog stays
 * open for further edits — then re-mirrors the MPRIS art cache, forces the
 * now-playing tile to reload when the edited file is the current track, and
 * re-renders this view. Bulk mode has no single "current cover", so it gets
 * no section: cover-art editing is a single-track operation in 0.3.0. */

#define COVER_WARN_BYTES (10 * 1024 * 1024) /* the §2 warn threshold */

/* Sniff a supported cover format from magic bytes. The writer sniffs
 * independently — this early check keeps the file chooser from
 * base64-encoding a BMP just to be refused. */
static gboolean cover_sniff_mime(const guchar *d, gsize n, const char **mime) {
  static const guchar png_sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
  if (n >= 8 && memcmp(d, png_sig, 8) == 0) { *mime = "image/png"; return TRUE; }
  if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) {
    *mime = "image/jpeg";
    return TRUE;
  }
  return FALSE;
}

/* (Re)load the dialog's cover view from disk. The thumbnail goes through
 * GdkPixbufLoader like the now-playing tile does; machines without a
 * JPEG/PNG loader (like the fixture box) fall through to a placeholder
 * icon, and the status line always reports what is embedded, so the
 * section stays meaningful either way. */
static void tag_editor_show_cover(TagEditor *ed) {
  char *mime = NULL, *b64 = NULL;
  meta_read_cover(ed->cover_path, &mime, &b64);
  guchar *raw = NULL;
  gsize n = 0;
  if (b64) raw = g_base64_decode(b64, &n);

  GdkPixbuf *pb = NULL;
  if (raw && n > 0) {
    GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
    if (loader) {
      gdk_pixbuf_loader_write(loader, raw, n, NULL);
      gdk_pixbuf_loader_close(loader, NULL);
      pb = gdk_pixbuf_loader_get_pixbuf(loader);
      if (pb) g_object_ref(pb); /* the loader owns its pixbuf */
      g_object_unref(loader);
    }
  }
  if (pb) {
    int pw = gdk_pixbuf_get_width(pb), ph = gdk_pixbuf_get_height(pb);
    const int cap = 96;
    if (pw > cap || ph > cap) {
      double s = fmin((double)cap / pw, (double)cap / ph);
      int tw = MAX(1, (int)(pw * s)), th = MAX(1, (int)(ph * s));
      GdkPixbuf *scaled =
          gdk_pixbuf_scale_simple(pb, tw, th, GDK_INTERP_BILINEAR);
      g_object_unref(pb);
      pb = scaled;
    }
    gtk_image_set_from_paintable(GTK_IMAGE(ed->cover_img),
                                 GDK_PAINTABLE(pb));
    g_object_unref(pb);
  } else {
    gtk_image_set_from_icon_name(GTK_IMAGE(ed->cover_img),
                                 "image-x-generic-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(ed->cover_img), 96);
  }

  char *status;
  if (raw && n > 0) {
    char *size = g_format_size((goffset)n);
    status = g_strdup_printf("%s · %s", mime ? mime : _("cover art"), size);
    g_free(size);
  } else {
    status = g_strdup(_("No cover art"));
  }
  gtk_label_set_text(GTK_LABEL(ed->cover_status), status);
  gtk_widget_set_sensitive(ed->cover_remove, raw && n > 0);
  g_free(status);
  g_free(raw);
  g_free(mime);
  g_free(b64);
}

/* The shared post-write refresh for both cover actions: re-mirror the
 * file's art into the MPRIS cache, force the now-playing tile to reload
 * when the edited file is the current track, and re-render this view. */
static void cover_write_refresh(TagEditor *ed) {
  AppWin *w = ed->w;
  cover_cache_refresh(ed->cover_path);
  if (w->current != G_MAXUINT && w->current < g_list_length(w->tracks)) {
    Track *t = g_list_nth_data(w->tracks, w->current);
    if (t && !g_strcmp0(t->path, ed->cover_path)) invalidate_cover(w);
  }
  update_now_playing(w); /* tile + labels + the MPRIS PropertiesChanged push */
  tag_editor_show_cover(ed);
}

static void on_cover_chosen(GObject *obj, GAsyncResult *res, gpointer user_data) {
  GtkWidget *dlg = GTK_WIDGET(user_data);
  TagEditor *ed = g_object_get_data(G_OBJECT(dlg), "cascara-tagedit");
  GFile *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(obj), res, NULL);
  if (!ed || !file) {
    if (file) g_object_unref(file);
    return; /* cancelled, or the editor closed while the chooser was open */
  }
  /* Synchronous read, like the writers' own whole-file reads: the chooser
   * is modal and the payload is bounded by what the user just picked. */
  char *contents = NULL;
  gsize n = 0;
  GError *err = NULL;
  if (!g_file_load_contents(file, NULL, &contents, &n, NULL, &err)) {
    if (err) g_error_free(err);
    g_object_unref(file);
    show_toast(ed->w, _("Could not read the selected image"));
    return;
  }
  g_object_unref(file);

  const char *mime = NULL;
  if (!cover_sniff_mime((const guchar *)contents, n, &mime)) {
    g_free(contents);
    show_toast(ed->w, _("Cover art must be a JPEG or PNG image"));
    return;
  }
  if (n > COVER_WARN_BYTES) {
    /* Warn but embed: the §2 bytes are embedded verbatim, and a large scan
     * is the user's choice — players simply take longer to load it. */
    char *size = g_format_size((goffset)n);
    char *msg = g_strdup_printf(
        _("Cover art is %s — large artwork can slow players"), size);
    show_toast(ed->w, msg);
    g_free(msg);
    g_free(size);
  }

  char *b64 = g_base64_encode((const guchar *)contents, n);
  MetaTagWriteResult r = meta_write_cover(ed->cover_path, b64, 0);
  g_free(b64);
  g_free(contents);
  if (r == CASCARA_TAGWRITE_OK) {
    cover_write_refresh(ed);
    show_toast(ed->w, _("Cover art updated"));
  } else {
    char *detail = g_strdup(meta_write_errstr(r));
    show_alert(ed->w, _("Cover art could not be saved"), detail);
    g_free(detail);
  }
}

static void on_cover_set_clicked(GtkButton *btn, gpointer dlg) {
  (void)btn;
  TagEditor *ed = g_object_get_data(G_OBJECT(dlg), "cascara-tagedit");
  if (!ed || !ed->cover_path) return;

  GtkFileDialog *fd = gtk_file_dialog_new();
  gtk_file_dialog_set_title(fd, _("Select cover image"));
  /* JPEG/PNG filters: the chooser narrows to what meta_write_cover() can
   * embed; anything smuggled past it is sniffed again in the callback. */
  GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
  GtkFileFilter *fj = gtk_file_filter_new();
  gtk_file_filter_set_name(fj, _("JPEG image"));
  gtk_file_filter_add_mime_type(fj, "image/jpeg");
  gtk_file_filter_add_pattern(fj, "*.jpg");
  gtk_file_filter_add_pattern(fj, "*.jpeg");
  g_list_store_append(filters, G_OBJECT(fj));
  g_object_unref(fj);
  GtkFileFilter *fp = gtk_file_filter_new();
  gtk_file_filter_set_name(fp, _("PNG image"));
  gtk_file_filter_add_mime_type(fp, "image/png");
  gtk_file_filter_add_pattern(fp, "*.png");
  g_list_store_append(filters, G_OBJECT(fp));
  g_object_unref(fp);
  gtk_file_dialog_set_filters(fd, G_LIST_MODEL(filters));
  g_object_unref(filters);
  gtk_file_dialog_open(fd, GTK_WINDOW(ed->w->window), NULL,
                       on_cover_chosen, dlg);
  g_object_unref(fd);
}

static void on_cover_remove_clicked(GtkButton *btn, gpointer dlg) {
  (void)btn;
  TagEditor *ed = g_object_get_data(G_OBJECT(dlg), "cascara-tagedit");
  if (!ed || !ed->cover_path) return;
  MetaTagWriteResult r = meta_write_cover(ed->cover_path, NULL, 1);
  if (r == CASCARA_TAGWRITE_OK) {
    cover_write_refresh(ed);
    show_toast(ed->w, _("Cover art removed"));
  } else {
    char *detail = g_strdup(meta_write_errstr(r));
    show_alert(ed->w, _("Cover art could not be removed"), detail);
    g_free(detail);
  }
}

static gboolean on_tag_editor_key(GtkEventControllerKey *ctl, guint keyval,
                                  guint keycode, GdkModifierType state,
                                  gpointer dlg) {
  (void)ctl; (void)keycode; (void)state;
  if (keyval == GDK_KEY_Escape) {
    gtk_window_destroy(GTK_WINDOW(dlg)); /* Cancel: touch nothing */
    return TRUE;
  }
  return FALSE;
}

static void on_tag_editor_save(GtkButton *btn, gpointer user_data) {
  (void)btn;
  GtkWidget *dlg = user_data;
  TagEditor *ed = g_object_get_data(G_OBJECT(dlg), "cascara-tagedit");
  if (!ed) return;
  AppWin *w = ed->w;

  /* The fields to write: non-empty, and — against the single-track prefill —
   * changed. Empty keeps the file's own value (§2); an unchanged prefill
   * must not rewrite the file, and a prefilled track "3" must not clobber a
   * stored "3/12" whose total the reader dropped. */
  const char *vals[TAG_FIELD_COUNT];
  char *trimmed[TAG_FIELD_COUNT];
  gboolean any = FALSE;
  for (int i = 0; i < TAG_FIELD_COUNT; i++) {
    trimmed[i] = g_strstrip(g_strdup(
        gtk_editable_get_text(GTK_EDITABLE(ed->entries[i]))));
    if (!*trimmed[i] || !g_strcmp0(trimmed[i], ed->orig[i])) {
      g_free(trimmed[i]);
      trimmed[i] = NULL;
      vals[i] = NULL;
      continue;
    }
    vals[i] = trimmed[i];
    any = TRUE;
  }
  if (!any) {
    for (int i = 0; i < TAG_FIELD_COUNT; i++) g_free(trimmed[i]);
    show_toast(w, _("No changes to save"));
    gtk_window_destroy(GTK_WINDOW(dlg));
    return;
  }

  MetaTagChanges ch = {};
  ch.title = vals[TAG_TITLE];
  ch.artist = vals[TAG_ARTIST];
  ch.album = vals[TAG_ALBUM];
  ch.album_artist = vals[TAG_ALBUM_ARTIST];
  ch.track = vals[TAG_TRACK];
  ch.disc = vals[TAG_DISC];
  ch.date = vals[TAG_DATE];
  ch.genre = vals[TAG_GENRE];
  ch.comment = vals[TAG_COMMENT];

  /* One writer call per file: each is atomic on its own (§1), so a failure
   * halfway through a bulk edit leaves the earlier files tagged and the
   * rest untouched — and the report below names exactly which. */
  guint done = 0, failed = 0;
  GString *errs = g_string_new(NULL);
  for (guint i = 0; i < ed->paths->len; i++) {
    const char *path = ed->paths->pdata[i];
    MetaTagWriteResult r = meta_write_tags(path, &ch);
    if (r == CASCARA_TAGWRITE_OK) {
      done++;
      Track *t = track_for_path(w, path);
      if (t) track_refresh_tags(t);
    } else {
      failed++;
      if (failed <= 6) {
        char *base = g_path_get_basename(path);
        g_string_append_printf(errs, "%s \342\200\224 %s\n", base,
                               meta_write_errstr(r)); /* — */
        g_free(base);
      }
    }
  }
  if (failed > 6)
    g_string_append_printf(errs, "\342\200\246 and %u more\n", failed - 6);

  /* Refresh the UI for what was written (§2 DoD): a bound smart view
   * re-evaluates its rules first (an edited artist can drop a track out of
   * the live list), then the rows are rebuilt from the refreshed Track
   * structs and the now-playing labels and MPRIS metadata follow. */
  if (done > 0) {
    if (w->smart_view)
      smart_filter_view(w);
    rebuild_playlist_rows(w);
    update_now_playing(w);
  }
  for (int i = 0; i < TAG_FIELD_COUNT; i++) g_free(trimmed[i]);
  gtk_window_destroy(GTK_WINDOW(dlg));

  if (failed == 0) {
    if (done == 1)
      show_toast(w, _("Tag saved"));
    else {
      char *msg = g_strdup_printf(_("Tagged %u tracks"), done);
      show_toast(w, msg);
      g_free(msg);
    }
  } else if (done == 0) {
    show_alert(w, _("Tags could not be saved"), g_string_free(errs, TRUE));
  } else {
    char *msg = g_strdup_printf(_("Tagged %u of %u tracks"), done,
                                done + failed);
    show_alert(w, msg, g_string_free(errs, TRUE));
    g_free(msg);
  }
}

void prompt_tag_editor(AppWin *w) {
  GPtrArray *paths = tag_editor_paths(w);
  if (paths->len == 0) {
    g_ptr_array_free(paths, TRUE);
    return;
  }
  /* Same gate as the toolbar button: nothing writable, nothing to do (the
   * E key is a silent no-op here, matching the insensitive button). */
  gboolean any_writable = FALSE;
  for (guint i = 0; i < paths->len; i++)
    if (path_tag_writable(paths->pdata[i])) { any_writable = TRUE; break; }
  if (!any_writable) {
    g_ptr_array_free(paths, TRUE);
    return;
  }
  gboolean bulk = paths->len > 1;

  GtkWidget *dlg = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dlg), _("Edit tags"));
  gtk_window_set_transient_for(GTK_WINDOW(dlg), GTK_WINDOW(w->window));
  gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
  gtk_window_set_default_size(GTK_WINDOW(dlg), 560, -1);

  TagEditor *ed = g_new0(TagEditor, 1);
  ed->w = w;
  ed->paths = paths; /* the dialog owns it from here on */
  g_object_set_data_full(G_OBJECT(dlg), "cascara-tagedit", ed,
                         tag_editor_free);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_top(box, 16);
  gtk_widget_set_margin_bottom(box, 16);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);

  /* Header: what is being edited. Bulk names the count (§2); single names
   * the track so the prefill below is unambiguous. */
  char *head;
  if (bulk) {
    head = g_strdup_printf(_("Editing %u tracks"), paths->len);
  } else {
    Track *t = track_for_path(w, paths->pdata[0]);
    char *stem = file_stem(paths->pdata[0]);
    head = g_strdup(t && t->title[0] ? t->title : stem);
    g_free(stem);
  }
  GtkWidget *head_label = gtk_label_new(NULL);
  gtk_label_set_markup(GTK_LABEL(head_label),
                       g_markup_printf_escaped("<b>%s</b>", head));
  gtk_label_set_xalign(GTK_LABEL(head_label), 0.0);
  gtk_label_set_wrap(GTK_LABEL(head_label), TRUE);
  g_free(head);
  gtk_box_append(GTK_BOX(box), head_label);

  GtkWidget *hint = gtk_label_new(
      _("Leave a field empty to keep the file's current value."));
  gtk_widget_add_css_class(hint, "dim-label");
  gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
  gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
  gtk_box_append(GTK_BOX(box), hint);

  GtkWidget *grid = gtk_grid_new();
  gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
  gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
  gtk_widget_set_hexpand(grid, TRUE);

  static const char *const labels[TAG_FIELD_COUNT] = {
    N_("Title"), N_("Artist"), N_("Album"), N_("Album artist"),
    N_("Track"), N_("Disc"), N_("Date"), N_("Genre"), N_("Comment")
  };
  for (int i = 0; i < TAG_FIELD_COUNT; i++) {
    GtkWidget *lbl = gtk_label_new(_(labels[i]));
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
    GtkWidget *entry = gtk_entry_new();
    gtk_widget_set_hexpand(entry, TRUE);
    if (i == TAG_TRACK)
      gtk_entry_set_placeholder_text(GTK_ENTRY(entry), _("3 or 3/12"));
    if (i == TAG_DISC)
      gtk_entry_set_placeholder_text(GTK_ENTRY(entry), _("1 or 1/2"));
    ed->entries[i] = entry;
    /* Enter anywhere saves, like the smart editor's name field. */
    g_signal_connect(entry, "activate", G_CALLBACK(on_tag_editor_save), dlg);
    gtk_grid_attach(GTK_GRID(grid), lbl, 0, i, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), entry, 1, i, 1, 1);
  }
  gtk_box_append(GTK_BOX(box), grid);

  /* Single selection: prefill the current values, read fresh from the file
   * (the disk is what the writer will edit). Bulk starts empty: only the
   * non-empty entries are applied (§2). */
  if (!bulk) {
    MetaTags tags;
    meta_read_tags(paths->pdata[0], &tags);
    if (tags.title)
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_TITLE]), tags.title);
    if (tags.artist)
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_ARTIST]), tags.artist);
    if (tags.album)
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_ALBUM]), tags.album);
    if (tags.album_artist)
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_ALBUM_ARTIST]),
                            tags.album_artist);
    if (tags.date)
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_DATE]), tags.date);
    if (tags.genre)
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_GENRE]), tags.genre);
    if (tags.comment)
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_COMMENT]),
                            tags.comment);
    char buf[24];
    if (tags.track > 0) {
      snprintf(buf, sizeof buf, "%d", tags.track);
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_TRACK]), buf);
    }
    if (tags.disc > 0) {
      snprintf(buf, sizeof buf, "%d", tags.disc);
      gtk_editable_set_text(GTK_EDITABLE(ed->entries[TAG_DISC]), buf);
    }
    meta_tags_free(&tags);
  }
  /* The prefill doubles as the diff baseline: a field is written only when
   * its trimmed entry differs from it. */
  for (int i = 0; i < TAG_FIELD_COUNT; i++)
    ed->orig[i] = g_strdup(gtk_editable_get_text(GTK_EDITABLE(ed->entries[i])));

  /* Cover-art section (single-track only — set/remove act on one file's
   * embedded picture, and bulk mode has no single "current cover" to show;
   * RELEASE_GOALS 0.3.0 §2). */
  if (!bulk) {
    ed->cover_path = g_strdup(paths->pdata[0]);
    GtkWidget *cover_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_top(cover_box, 4);
    ed->cover_img = gtk_image_new();
    gtk_image_set_pixel_size(GTK_IMAGE(ed->cover_img), 96);
    gtk_widget_set_valign(ed->cover_img, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(cover_box), ed->cover_img);
    GtkWidget *side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_valign(side, GTK_ALIGN_CENTER);
    ed->cover_status = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(ed->cover_status), 0.0);
    gtk_box_append(GTK_BOX(side), ed->cover_status);
    GtkWidget *cbtns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *set_btn = gtk_button_new_with_label(_("Set from file…"));
    g_signal_connect(set_btn, "clicked",
                     G_CALLBACK(on_cover_set_clicked), dlg);
    ed->cover_remove = gtk_button_new_with_label(_("Remove cover"));
    g_signal_connect(ed->cover_remove, "clicked",
                     G_CALLBACK(on_cover_remove_clicked), dlg);
    gtk_box_append(GTK_BOX(cbtns), set_btn);
    gtk_box_append(GTK_BOX(cbtns), ed->cover_remove);
    gtk_box_append(GTK_BOX(side), cbtns);
    gtk_box_append(GTK_BOX(cover_box), side);
    gtk_box_append(GTK_BOX(box), cover_box);
    tag_editor_show_cover(ed); /* the disk is the source of truth */
  }

  GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(btns, GTK_ALIGN_END);
  gtk_widget_set_margin_top(btns, 6);
  GtkWidget *cancel_btn = gtk_button_new_with_label(_("Cancel"));
  g_signal_connect_swapped(cancel_btn, "clicked",
                           G_CALLBACK(gtk_window_destroy), dlg);
  GtkWidget *save_btn = gtk_button_new_with_label(_("Save"));
  gtk_widget_add_css_class(save_btn, "suggested-action");
  g_signal_connect(save_btn, "clicked", G_CALLBACK(on_tag_editor_save), dlg);
  gtk_box_append(GTK_BOX(btns), cancel_btn);
  gtk_box_append(GTK_BOX(btns), save_btn);
  gtk_box_append(GTK_BOX(box), btns);

  gtk_window_set_child(GTK_WINDOW(dlg), box);

  /* Escape closes without touching anything, before the entries see it. */
  GtkEventController *esc = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(esc, GTK_PHASE_CAPTURE);
  g_signal_connect(esc, "key-pressed", G_CALLBACK(on_tag_editor_key), dlg);
  gtk_widget_add_controller(dlg, esc);

  gtk_window_present(GTK_WINDOW(dlg));
  gtk_widget_grab_focus(ed->entries[TAG_TITLE]);
}

/* ---- Filename guessing (RELEASE_GOALS 0.3.0 §2) --------------------------
 *
 * prompt_filename_guess() collects the suggestion rows before the dialog
 * exists — pure nameguess parsing over each target's basename, the writers'
 * format gate, and a fresh read of each file's tags for the blanks-only
 * rule — so the dialog only opens when there is something to review, and
 * "Apply selected" is the single point where bytes change: one
 * meta_write_tags() per approved row, exactly like the tag editor's save.
 * Cancel, and every unchecked row, leave their files byte-identical. */

typedef struct {
  char *path;       /* owned; the file's stable identity */
  NameGuess guess;  /* owned strings; the suggestion, blanks only */
  GtkWidget *check; /* GtkCheckButton: checked = apply this row */
} GuessRow;

static void guess_row_free(gpointer p) {
  GuessRow *r = p;
  nameguess_free(&r->guess);
  g_free(r->path);
  g_free(r);
}

typedef struct {
  AppWin *w;
  GPtrArray *rows; /* GuessRow*, in target order */
} GuessDialog;

static void guess_dialog_free(gpointer p) {
  GuessDialog *gd = p;
  if (!gd)
    return;
  if (gd->rows)
    g_ptr_array_free(gd->rows, TRUE); /* frees each GuessRow */
  g_free(gd);
}

/* The files the guesser looks at: the selected rows' tracks, or — with
 * nothing selected — the whole playlist (§2: "for untagged tracks (or the
 * selection)"). Album-grouping headers contribute nothing. */
static GPtrArray *guess_target_paths(AppWin *w) {
  GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
  GList *sel = gtk_list_box_get_selected_rows(GTK_LIST_BOX(w->playlist_box));
  guint ntracks = g_list_length(w->tracks);
  if (sel) {
    for (GList *l = sel; l; l = l->next) {
      RowRef *r = row_ref(GTK_WIDGET(l->data));
      if (!r || r->header || r->track >= ntracks)
        continue;
      Track *t = g_list_nth_data(w->tracks, r->track);
      if (t)
        g_ptr_array_add(paths, g_strdup(t->path));
    }
    g_list_free(sel); /* the rows themselves are owned by the list box */
  } else {
    for (GList *l = w->tracks; l; l = l->next)
      g_ptr_array_add(paths, g_strdup(((Track *)l->data)->path));
  }
  return paths;
}

/* The reviewable rows of a target set: writable formats only (the same gate
 * the editor's button uses), each with a non-empty blanks-only suggestion.
 * Fully tagged files and pattern misses contribute nothing — §2 DoD: "a
 * folder of fixtures produces correct suggestions" and "already-tagged
 * files are never proposed an overwrite of non-empty fields". */
static GPtrArray *collect_guess_rows(GPtrArray *paths) {
  GPtrArray *rows = g_ptr_array_new_with_free_func(guess_row_free);
  for (guint i = 0; i < paths->len; i++) {
    const char *path = paths->pdata[i];
    if (!path_tag_writable(path))
      continue;
    MetaTags have;
    meta_read_tags(path, &have);
    NameGuess g;
    gboolean ok = nameguess_suggest(path, &have, &g);
    meta_tags_free(&have);
    if (!ok)
      continue;
    GuessRow *r = g_new0(GuessRow, 1);
    r->path = g_strdup(path);
    r->guess = g;
    g_ptr_array_add(rows, r);
  }
  return rows;
}

/* One review row: the check box on the left, the suggestion in bold over
 * the dim filename. Parts the pattern did not yield simply do not appear
 * ("05 - Teardrop" suggests a track and a title, no artist). */
static GtkWidget *make_guess_row(GuessRow *r) {
  char *base = g_path_get_basename(r->path);
  GString *sum = g_string_new(NULL);
  if (r->guess.artist && r->guess.title)
    g_string_append_printf(sum, "%s \342\200\224 %s", /* — */
                           r->guess.artist, r->guess.title);
  else if (r->guess.title)
    g_string_append(sum, r->guess.title);
  else if (r->guess.artist)
    g_string_append(sum, r->guess.artist);
  if (r->guess.track > 0)
    g_string_append_printf(sum, " \302\267 Track %d", r->guess.track); /* · */

  GtkWidget *check = gtk_check_button_new();
  gtk_check_button_set_active(GTK_CHECK_BUTTON(check), TRUE);
  r->check = check;

  GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  GtkWidget *sum_label = gtk_label_new(NULL);
  gtk_label_set_markup(GTK_LABEL(sum_label),
                       g_markup_printf_escaped("<b>%s</b>", sum->str));
  gtk_label_set_xalign(GTK_LABEL(sum_label), 0.0);
  gtk_label_set_wrap(GTK_LABEL(sum_label), TRUE);
  GtkWidget *file_label = gtk_label_new(base);
  gtk_widget_add_css_class(file_label, "dim-label");
  gtk_label_set_xalign(GTK_LABEL(file_label), 0.0);
  gtk_label_set_wrap(GTK_LABEL(file_label), TRUE);
  gtk_box_append(GTK_BOX(text), sum_label);
  gtk_box_append(GTK_BOX(text), file_label);
  g_string_free(sum, TRUE);
  g_free(base);

  GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_set_margin_top(row, 4);
  gtk_widget_set_margin_bottom(row, 4);
  gtk_box_append(GTK_BOX(row), check);
  gtk_widget_set_valign(check, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(row), text);
  return row;
}

static void on_guess_apply(GtkButton *btn, gpointer user_data) {
  (void)btn;
  GtkWidget *dlg = user_data;
  GuessDialog *gd = g_object_get_data(G_OBJECT(dlg), "cascara-guess");
  if (!gd)
    return;
  AppWin *w = gd->w;

  guint applied = 0, done = 0, failed = 0;
  GString *errs = g_string_new(NULL);
  for (guint i = 0; i < gd->rows->len; i++) {
    GuessRow *r = gd->rows->pdata[i];
    if (!gtk_check_button_get_active(GTK_CHECK_BUTTON(r->check)))
      continue; /* rejected row: its file stays byte-identical */
    applied++;
    MetaTagChanges ch = {};
    ch.title = r->guess.title;
    ch.artist = r->guess.artist;
    char tn[16];
    if (r->guess.track > 0) {
      snprintf(tn, sizeof tn, "%d", r->guess.track);
      ch.track = tn;
    }
    /* One writer call per file: each is atomic on its own (§1), so a
     * failure halfway leaves the approved-and-written files tagged and the
     * rest untouched — and the report below names exactly which. */
    MetaTagWriteResult res = meta_write_tags(r->path, &ch);
    if (res == CASCARA_TAGWRITE_OK) {
      done++;
      Track *t = track_for_path(w, r->path);
      if (t)
        track_refresh_tags(t);
    } else {
      failed++;
      if (failed <= 6) {
        char *base = g_path_get_basename(r->path);
        g_string_append_printf(errs, "%s \342\200\224 %s\n", base,
                               meta_write_errstr(res)); /* — */
        g_free(base);
      }
    }
  }
  if (failed > 6)
    g_string_append_printf(errs, "\342\200\246 and %u more\n", failed - 6);

  /* Same refresh as the editor's save (§2 DoD: "approving writes and the
   * rows update"): a bound smart view re-evaluates its rules first, then
   * the rows rebuild from the refreshed Track structs and the now-playing
   * labels and MPRIS metadata follow. */
  if (done > 0) {
    if (w->smart_view)
      smart_filter_view(w);
    rebuild_playlist_rows(w);
    update_now_playing(w);
  }
  gtk_window_destroy(GTK_WINDOW(dlg));

  if (applied == 0) {
    show_toast(w, _("Nothing selected — no file was written")); /* — */
    return;
  }
  if (failed == 0) {
    if (done == 1)
      show_toast(w, _("Tag saved"));
    else {
      char *msg = g_strdup_printf(_("Tagged %u tracks"), done);
      show_toast(w, msg);
      g_free(msg);
    }
  } else if (done == 0) {
    show_alert(w, _("Tags could not be saved"), g_string_free(errs, TRUE));
  } else {
    char *msg = g_strdup_printf(_("Tagged %u of %u tracks"), done,
                                done + failed);
    show_alert(w, msg, g_string_free(errs, TRUE));
    g_free(msg);
  }
}

void prompt_filename_guess(AppWin *w) {
  GPtrArray *paths = guess_target_paths(w);
  GPtrArray *rows = collect_guess_rows(paths);
  g_ptr_array_free(paths, TRUE);
  if (rows->len == 0) {
    g_ptr_array_free(rows, TRUE);
    /* Nothing to review: an empty playlist is a silent no-op (the gated
     * button says why), a playlist whose names match no pattern reports
     * so rather than opening an empty dialog. */
    if (g_list_length(w->tracks) > 0)
      show_toast(w, _("No filename patterns matched"));
    return;
  }

  GtkWidget *dlg = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dlg), _("Filename suggestions"));
  gtk_window_set_transient_for(GTK_WINDOW(dlg), GTK_WINDOW(w->window));
  gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
  gtk_window_set_default_size(GTK_WINDOW(dlg), 620, 480);

  GuessDialog *gd = g_new0(GuessDialog, 1);
  gd->w = w;
  gd->rows = rows; /* the dialog owns it from here on */
  g_object_set_data_full(G_OBJECT(dlg), "cascara-guess", gd,
                         guess_dialog_free);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_top(box, 16);
  gtk_widget_set_margin_bottom(box, 16);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);

  char *head = rows->len == 1
                   ? g_strdup(_("1 suggestion from filenames"))
                   : g_strdup_printf(_("%u suggestions from filenames"),
                                     rows->len);
  GtkWidget *head_label = gtk_label_new(NULL);
  gtk_label_set_markup(GTK_LABEL(head_label),
                       g_markup_printf_escaped("<b>%s</b>", head));
  gtk_label_set_xalign(GTK_LABEL(head_label), 0.0);
  g_free(head);
  gtk_box_append(GTK_BOX(box), head_label);

  GtkWidget *hint = gtk_label_new(_("Only empty fields are filled in — "
                                    "uncheck a row to leave that file "
                                    "untouched.")); /* — */
  gtk_widget_add_css_class(hint, "dim-label");
  gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
  gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
  gtk_box_append(GTK_BOX(box), hint);

  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                 GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  GtkWidget *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  for (guint i = 0; i < rows->len; i++)
    gtk_box_append(GTK_BOX(list), make_guess_row(rows->pdata[i]));
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
  gtk_box_append(GTK_BOX(box), scroll);

  GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(btns, GTK_ALIGN_END);
  gtk_widget_set_margin_top(btns, 6);
  GtkWidget *cancel_btn = gtk_button_new_with_label(_("Cancel"));
  g_signal_connect_swapped(cancel_btn, "clicked",
                           G_CALLBACK(gtk_window_destroy), dlg);
  GtkWidget *apply_btn = gtk_button_new_with_label(_("Apply selected"));
  gtk_widget_add_css_class(apply_btn, "suggested-action");
  g_signal_connect(apply_btn, "clicked", G_CALLBACK(on_guess_apply), dlg);
  gtk_box_append(GTK_BOX(btns), cancel_btn);
  gtk_box_append(GTK_BOX(btns), apply_btn);
  gtk_box_append(GTK_BOX(box), btns);

  gtk_window_set_child(GTK_WINDOW(dlg), box);

  /* Escape closes without touching anything, before any row sees it — the
   * editor's capture-phase handler is exactly this behaviour. */
  GtkEventController *esc = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(esc, GTK_PHASE_CAPTURE);
  g_signal_connect(esc, "key-pressed", G_CALLBACK(on_tag_editor_key), dlg);
  gtk_widget_add_controller(dlg, esc);

  gtk_window_present(GTK_WINDOW(dlg));
}

/* Gate for the "Guess tags…" button: the same writability rule as the
 * editor's, over the set the dialog would collect (the selection, else the
 * whole playlist). The tooltip says why it is insensitive; unlike the
 * editor it does not pre-check the patterns — a set of tagged files stays
 * sensitive, and clicking it reports "no patterns matched". */
void update_guess_button(AppWin *w) {
  if (!w->guess_button)
    return;
  GPtrArray *paths = guess_target_paths(w);
  gboolean writable = FALSE;
  for (guint i = 0; i < paths->len; i++)
    if (path_tag_writable(paths->pdata[i])) {
      writable = TRUE;
      break;
    }
  gtk_widget_set_sensitive(w->guess_button, writable);
  char *tip;
  if (!writable && paths->len == 0)
    tip = g_strdup(_("Add files to guess tags from their filenames"));
  else if (!writable)
    tip = g_strdup(_("Tag writing supports MP3, OGG and FLAC files"));
  else
    tip = g_strdup(_("Suggest title, artist and track from filenames "
                     "\342\200\224 review before writing")); /* — */
  gtk_widget_set_tooltip_text(w->guess_button, tip);
  g_free(tip);
  g_ptr_array_free(paths, TRUE);
}

void load_named_playlist(AppWin *w, const char *name) {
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
    show_alert(w, _("Playlist not found"),
               g_strdup_printf(_(("\342\200\234%s\342\200\235 is no longer saved "
                                  "in playlists.ini.")), name)); /* “ ” */
    return;
  }
  activate_saved_group(w, kf, name, name);
  g_key_file_free(kf);
  bind_playlist(w, name);
  save_session(w); /* the session now mirrors the loaded playlist */
}

void playlist_save_as(AppWin *w, const char *name) {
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

void playlist_rename(AppWin *w, const char *old_name, const char *new_name) {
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

void playlist_delete(AppWin *w, const char *name) {
  GKeyFile *kf = playlists_load();
  if (kf) {
    g_key_file_remove_group(kf, name, NULL);
    playlists_store(kf);
    g_key_file_free(kf);
  }
  bind_playlist(w, NULL); /* also unbinds + syncs header/picker */
}

void playlist_new(AppWin *w, const char *name) {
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

void init_named_playlists(AppWin *w) {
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

void name_prompt_free(gpointer p) {
  NamePrompt *np = p;
  g_free(np->initial);
  g_free(np);
}

void on_name_prompt_ok(GtkButton *b, gpointer user_data) {
  (void)b;
  GtkWidget *dlg = user_data;
  NamePrompt *np = g_object_get_data(G_OBJECT(dlg), "cascara-prompt");
  GtkWidget *entry = g_object_get_data(G_OBJECT(dlg), "cascara-entry");
  AppWin *w = np->w;

  char *error = NULL;
  char *name = playlist_name_normalize(
      gtk_editable_get_text(GTK_EDITABLE(entry)), &error);
  if (!name) {
    show_alert_on(dlg, _("Invalid playlist name"), error);
    return; /* the prompt stays open to fix the name */
  }
  /* "Favorites" (RELEASE_GOALS 0.2.0 §1) and "Library" (0.4.0 §2) are the
   * pinned built-in views: they cannot be renamed or deleted, and a saved
   * playlist may not take either name — otherwise the picker would show two
   * rows that look like the same thing. */
  if (!g_ascii_strcasecmp(name, "Favorites") ||
      !g_ascii_strcasecmp(name, "Library")) {
    show_alert_on(dlg, _("Name reserved"),
                  g_strdup(_(("\342\200\234Favorites\342\200\235 and \342\200\234Library\342\200\235 are the built-in "
                              "views; a playlist cannot use those names."))));
    g_free(name);
    return;
  }
  GKeyFile *kf = playlists_load();
  gboolean exists = kf && g_key_file_has_group(kf, name);
  if (kf)
    g_key_file_free(kf);
  /* Re-using the bound playlist's own name is not a clash: for rename it
   * is a no-op, for save-as/new it is exactly "overwrite it". */
  gboolean self = w->playlist_name && !g_strcmp0(name, w->playlist_name);
  if (exists && !self) {
    show_alert_on(dlg, _("Playlist already exists"),
                  g_strdup_printf(_(("A playlist named \342\200\234%s\342\200\235 "
                                     "already exists.")), name));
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

void prompt_playlist_name(AppWin *w, NamePromptMode mode,
                                 const char *initial) {
  GtkWidget *dlg = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dlg),
                       mode == PROMPT_RENAME  ? _("Rename playlist")
                       : mode == PROMPT_SAVE_AS ? _("Save playlist")
                                                : _("New playlist"));
  gtk_window_set_transient_for(GTK_WINDOW(dlg), GTK_WINDOW(w->window));
  gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
  gtk_window_set_default_size(GTK_WINDOW(dlg), 380, -1);

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_top(box, 16);
  gtk_widget_set_margin_bottom(box, 16);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);

  GtkWidget *hint = gtk_label_new(mode == PROMPT_RENAME
                                      ? _("New name for the bound playlist:")
                                  : mode == PROMPT_SAVE_AS
                                      ? _("Name for the current list:")
                                      : _("Name for the new playlist:"));
  gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
  gtk_widget_set_halign(hint, GTK_ALIGN_START);

  GtkWidget *entry = gtk_entry_new();
  if (initial && initial[0])
    gtk_editable_set_text(GTK_EDITABLE(entry), initial);

  GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(btns, GTK_ALIGN_END);
  gtk_widget_set_margin_top(btns, 4);
  GtkWidget *cancel_btn = gtk_button_new_with_label(_("Cancel"));
  g_signal_connect_swapped(cancel_btn, "clicked",
                           G_CALLBACK(gtk_window_destroy), dlg);
  GtkWidget *ok_btn = gtk_button_new_with_label(
      mode == PROMPT_RENAME ? _("Rename") : mode == PROMPT_SAVE_AS ? _("Save") : _("Create"));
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

gboolean pick_job_run(gpointer data) {
  PickJob *job = data;
  load_named_playlist(job->w, job->name);
  g_free(job->name);
  g_free(job);
  return G_SOURCE_REMOVE;
}

void on_playlist_load_chosen(GObject *dlg_obj, GAsyncResult *res,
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

void on_playlist_pick_clicked(GtkButton *b, gpointer user_data) {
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
        gtk_alert_dialog_new(_("Load playlist \342\200\234%s\342\200\235?"), name);
    gtk_alert_dialog_set_detail(
        dlg, _(("The current list is not saved to a playlist and will be "
                "replaced. Its files stay on disk.")));
    const char *buttons[] = { _("Cancel"), _("Load"), NULL };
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

void on_playlist_save_as_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  prompt_playlist_name(w, PROMPT_SAVE_AS, NULL);
}

gboolean idle_save_job_run(gpointer u) {
  AppWin *w = u;
  save_session(w);          /* dual-writes the bound group */
  refresh_playlist_menu(w); /* fresh "saved" time in the tooltips */
  return G_SOURCE_REMOVE;
}

void on_playlist_save_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  g_idle_add(idle_save_job_run, w);
}

void on_playlist_rename_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  prompt_playlist_name(w, PROMPT_RENAME, w->playlist_name);
}

void on_playlist_delete_chosen(GObject *dlg_obj, GAsyncResult *res,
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

void on_playlist_delete_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  if (!w->playlist_name)
    return;
  DeleteJob *job = g_new0(DeleteJob, 1);
  job->w = w;
  job->name = g_strdup(w->playlist_name);
  GtkAlertDialog *dlg = gtk_alert_dialog_new(_("Delete playlist?"));
  gtk_alert_dialog_set_detail(
      dlg, g_strdup_printf(_(("\342\200\234%s\342\200\235 will be removed from "
                              "playlists.ini. The audio files on disk are not "
                              "touched.")), job->name));
  const char *buttons[] = { _("Cancel"), _("Delete"), NULL };
  gtk_alert_dialog_set_buttons(dlg, buttons);
  gtk_alert_dialog_choose(dlg, GTK_WINDOW(w->window), NULL,
                          (GAsyncReadyCallback)on_playlist_delete_chosen, job);
}

void on_new_playlist_chosen(GObject *dlg_obj, GAsyncResult *res,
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

void on_playlist_new_clicked(GtkButton *b, gpointer user_data) {
  (void)b;
  AppWin *w = user_data;
  gtk_widget_set_visible(w->playlist_popover, FALSE); /* picker done */
  if (w->tracks) {
    GtkAlertDialog *dlg =
        gtk_alert_dialog_new(_("Start a new playlist?"));
    char *detail = NULL;
    if (w->playlist_name)
      detail = g_strdup_printf(
          _(("The current list will be cleared (its files stay on disk). "
             "\342\200\234%s\342\200\235 keeps its saved copy on disk "
             "until you change it.")),
          w->playlist_name);
    else
      detail = g_strdup(
          _(("The current list will be cleared (its files stay on disk). "
             "It is not bound to a playlist, so nothing saved is lost.")));
    gtk_alert_dialog_set_detail(dlg, detail);
    g_free(detail);
    const char *buttons[] = { _("Cancel"), _("New playlist"), NULL };
    gtk_alert_dialog_set_buttons(dlg, buttons);
    gtk_alert_dialog_choose(dlg, GTK_WINDOW(w->window), NULL,
                            (GAsyncReadyCallback)on_new_playlist_chosen, w);
    return;
  }
  prompt_playlist_name(w, PROMPT_NEW, NULL);
}

static void on_export_m3u_finished(GObject *obj, GAsyncResult *res,
                                   gpointer user_data);
static void on_export_m3u_clicked(GtkButton *btn, gpointer user_data);

void refresh_playlist_menu(AppWin *w) {
  if (!w->playlist_popover)
    return; /* not built yet */

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_margin_top(box, 8);
  gtk_widget_set_margin_bottom(box, 8);
  gtk_widget_set_margin_start(box, 8);
  gtk_widget_set_margin_end(box, 8);
  /* Width floor: a smart row carries its name plus Edit and Delete buttons,
   * and without this the picker's name column ellipsized to a stub. */
  gtk_widget_set_size_request(box, 360, -1);
  /* Explicit height floor: the popover's space allocation can cap its height
   * (measured: ~220px for an anchor mid-window), which squeezed the scrolled
   * list to a sliver and clipped rows. A minimum height keeps the list and
   * the action buttons at natural sizes; an over-tall popover simply overflows
   * the window edge, which it is free to draw over. */

  /* Pinned Library entry (RELEASE_GOALS 0.4.0 §2 "Library view"): the very
   * first row, above ★ Favorites — the whole store as a live, unbound view
   * with its entry count. Hidden when the store could not be opened (the
   * player never depends on it), never renamable/deletable, and "Library" is
   * a reserved name just like "Favorites" (on_name_prompt_ok). */
  if (w->lib) {
    GError *lerr = NULL;
    gint64 n_lib = library_count(w->lib, &lerr);
    if (lerr)
      g_clear_error(&lerr);
    if (n_lib < 0)
      n_lib = 0;
    char *lib_label = n_lib > 0
                          ? g_strdup_printf(_("\342\231\253 Library (%" G_GINT64_FORMAT ")"), n_lib) /* ♫ */
                          : g_strdup(_("\342\231\253 Library")); /* ♫ */
    GtkWidget *lib_btn = gtk_button_new_with_label(lib_label);
    g_free(lib_label);
    gtk_widget_add_css_class(lib_btn, "flat");
    gtk_widget_add_css_class(lib_btn, "playlist-pick");
    GtkWidget *lib_lbl = gtk_button_get_child(GTK_BUTTON(lib_btn));
    if (GTK_IS_LABEL(lib_lbl)) {
      gtk_label_set_xalign(GTK_LABEL(lib_lbl), 0.0);
      gtk_label_set_ellipsize(GTK_LABEL(lib_lbl), PANGO_ELLIPSIZE_END);
    }
    if (w->library_view)
      gtk_widget_add_css_class(lib_btn, "mode-active");
    char *lib_tip = n_lib > 0
                        ? g_strdup_printf(_(("Show all %" G_GINT64_FORMAT " indexed track%s — the "
                                             "view follows the library")),
                                          n_lib, n_lib == 1 ? "" : "s")
                        : g_strdup(_(("Nothing indexed yet — register a music folder with the "
                                      "Library button")));
    gtk_widget_set_tooltip_text(lib_btn, lib_tip);
    g_free(lib_tip);
    g_signal_connect(lib_btn, "clicked",
                     G_CALLBACK(on_library_pick_clicked), w);
    gtk_box_append(GTK_BOX(box), lib_btn);
  }

  /* Pinned Favorites entry (RELEASE_GOALS 0.2.0 §1): always the first row
   * — even with no saved playlists — with a live count, and never
   * renamable/deletable (Rename/Delete act on the bound playlist only, and
   * "Favorites" is a reserved name, see on_name_prompt_ok). */
  guint n_fav = w->favorites ? g_hash_table_size(w->favorites) : 0;
  char *fav_label = n_fav
                        ? g_strdup_printf(_("\342\230\205 Favorites (%u)"), n_fav) /* ★ */
                        : g_strdup(_("\342\230\205 Favorites"));
  GtkWidget *fav_btn = gtk_button_new_with_label(fav_label);
  g_free(fav_label);
  gtk_widget_add_css_class(fav_btn, "flat");
  gtk_widget_add_css_class(fav_btn, "playlist-pick");
  GtkWidget *fav_lbl = gtk_button_get_child(GTK_BUTTON(fav_btn));
  if (GTK_IS_LABEL(fav_lbl)) {
    gtk_label_set_xalign(GTK_LABEL(fav_lbl), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(fav_lbl), PANGO_ELLIPSIZE_END);
  }
  if (w->favorites_view)
    gtk_widget_add_css_class(fav_btn, "mode-active");
  char *fav_tip = n_fav
                      ? g_strdup_printf(_(("Show the %u starred track%s — the "
                                           "list follows the stars live")),
                                        n_fav, n_fav == 1 ? "" : "s")
                      : g_strdup(_(("No starred tracks yet — star a row with "
                                    "its ☆ button or F")));
  gtk_widget_set_tooltip_text(fav_btn, fav_tip);
  g_free(fav_tip);
  g_signal_connect(fav_btn, "clicked",
                   G_CALLBACK(on_favorites_pick_clicked), w);
  gtk_box_append(GTK_BOX(box), fav_btn);

  /* Smart playlists sit right next to Favorites (RELEASE_GOALS 0.2.0 §1):
   * the same live-view binding on the row, Delete here; editing the rules
   * is the dialog's job. */
  for (GList *sl = w->smart; sl; sl = sl->next) {
    SmartPlaylist *p = sl->data;
    guint n_match = smart_count(w, p);
    char *label = g_strdup_printf("%s (%u)", p->name, n_match);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *btn = gtk_button_new_with_label(label);
    g_free(label);
    gtk_widget_add_css_class(btn, "flat");
    gtk_widget_add_css_class(btn, "playlist-pick");
    gtk_widget_set_hexpand(btn, TRUE);
    GtkWidget *lbl = gtk_button_get_child(GTK_BUTTON(btn));
    if (GTK_IS_LABEL(lbl)) {
      gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
      gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
    }
    if (w->smart_bound && g_strcmp0(w->smart_bound, p->name) == 0)
      gtk_widget_add_css_class(btn, "mode-active");
    g_object_set_data_full(G_OBJECT(btn), "cascara-name", g_strdup(p->name),
                           g_free);
    g_signal_connect(btn, "clicked", G_CALLBACK(on_smart_pick_clicked), w);
    GtkWidget *edit = gtk_button_new_with_label(_("Edit"));
    gtk_widget_add_css_class(edit, "flat");
    gtk_widget_set_tooltip_text(edit,
                                _("Edit the rules of this smart playlist"));
    g_object_set_data_full(G_OBJECT(edit), "cascara-name", g_strdup(p->name),
                           g_free);
    g_signal_connect(edit, "clicked", G_CALLBACK(on_smart_edit_clicked), w);
    GtkWidget *del = gtk_button_new_with_label(_("Delete"));
    gtk_widget_add_css_class(del, "flat");
    g_object_set_data_full(G_OBJECT(del), "cascara-name", g_strdup(p->name),
                           g_free);
    g_signal_connect(del, "clicked", G_CALLBACK(on_smart_delete_clicked), w);
    gtk_box_append(GTK_BOX(row), btn);
    gtk_box_append(GTK_BOX(row), edit);
    gtk_box_append(GTK_BOX(row), del);
    gtk_box_append(GTK_BOX(box), row);
  }

  gtk_box_append(GTK_BOX(box),
                 gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

  GKeyFile *kf = playlists_load();
  GSList *names = playlist_names(kf);

  if (!names && !w->smart) {
    GtkWidget *hint = gtk_label_new(_("No saved playlists yet"));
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
        char *more = g_strdup_printf(_("\342\200\246and %d more"), rest);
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
            tip = g_strdup_printf(_(("Load \342\200\234%s\342\200\235 "
                                     "\342\200\224 saved %s")), name, when); /* — */
            g_free(when);
          }
          g_date_time_unref(dt);
        }
      }
      if (!tip)
        tip = g_strdup_printf(_("Load \342\200\234%s\342\200\235"), name);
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
      gtk_button_new_with_label(_("Save current list\342\200\246")); /* … */
  gtk_widget_set_halign(save_as_btn, GTK_ALIGN_FILL);
  gtk_widget_set_tooltip_text(save_as_btn,
                              _(("Save the current list under a name and bind "
                                 "the session to it")));
  g_signal_connect(save_as_btn, "clicked",
                   G_CALLBACK(on_playlist_save_as_clicked), w);
  gtk_box_append(GTK_BOX(box), save_as_btn);

  GtkWidget *save_btn = gtk_button_new_with_label(_("Save changes"));
  gtk_widget_set_halign(save_btn, GTK_ALIGN_FILL);
  gtk_widget_set_sensitive(save_btn, w->playlist_name != NULL);
  char *save_tip = w->playlist_name
                       ? g_strdup_printf(_(("Write the current list into "
                                            "\342\200\234%s\342\200\235 now")),
                                         w->playlist_name)
                       : g_strdup(_("Load or create a playlist first"));
  gtk_widget_set_tooltip_text(save_btn, save_tip);
  g_free(save_tip);
  g_signal_connect(save_btn, "clicked",
                   G_CALLBACK(on_playlist_save_clicked), w);
  gtk_box_append(GTK_BOX(box), save_btn);

  GtkWidget *export_btn =
      gtk_button_new_with_label(_("Export as M3U\342\200\246")); /* … */
  gtk_widget_set_halign(export_btn, GTK_ALIGN_FILL);
  gtk_widget_set_tooltip_text(export_btn,
                              _(("Write the current list as an M3U8 playlist "
                                 "other players can read")));
  gtk_widget_set_sensitive(export_btn, w->tracks != NULL);
  g_signal_connect(export_btn, "clicked",
                   G_CALLBACK(on_export_m3u_clicked), w);
  gtk_box_append(GTK_BOX(box), export_btn);

  GtkWidget *mgmt = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *rename_btn = gtk_button_new_with_label(_("Rename\342\200\246"));
  GtkWidget *delete_btn = gtk_button_new_with_label(_("Delete\342\200\246"));
  gtk_widget_set_hexpand(rename_btn, TRUE);
  gtk_widget_set_hexpand(delete_btn, TRUE);
  gtk_widget_set_sensitive(rename_btn, w->playlist_name != NULL);
  gtk_widget_set_sensitive(delete_btn, w->playlist_name != NULL);
  gtk_widget_set_tooltip_text(rename_btn, _("Rename the bound playlist"));
  gtk_widget_set_tooltip_text(delete_btn,
                              _(("Remove the bound playlist from playlists.ini "
                                 "(the files stay on disk)")));
  g_signal_connect(rename_btn, "clicked",
                   G_CALLBACK(on_playlist_rename_clicked), w);
  g_signal_connect(delete_btn, "clicked",
                   G_CALLBACK(on_playlist_delete_clicked), w);
  gtk_box_append(GTK_BOX(mgmt), rename_btn);
  gtk_box_append(GTK_BOX(mgmt), delete_btn);
  gtk_box_append(GTK_BOX(box), mgmt);

  gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
  GtkWidget *new_btn = gtk_button_new_with_label(_("New playlist\342\200\246"));
  gtk_widget_set_halign(new_btn, GTK_ALIGN_FILL);
  gtk_widget_set_tooltip_text(new_btn,
                              _("Start bound to an empty, named playlist"));
  g_signal_connect(new_btn, "clicked",
                   G_CALLBACK(on_playlist_new_clicked), w);
  gtk_box_append(GTK_BOX(box), new_btn);

  GtkWidget *smart_new_btn =
      gtk_button_new_with_label(_("New smart playlist\342\200\246")); /* … */
  gtk_widget_set_halign(smart_new_btn, GTK_ALIGN_FILL);
  gtk_widget_set_tooltip_text(
      smart_new_btn,
      _(("Rules over the library, evaluated live into a virtual playlist")));
  g_signal_connect(smart_new_btn, "clicked",
                   G_CALLBACK(on_smart_new_clicked), w);
  gtk_box_append(GTK_BOX(box), smart_new_btn);

  gtk_window_set_child(GTK_WINDOW(w->playlist_popover), box);
}

gboolean on_playlist_dialog_close_request(GtkWidget *win, gpointer u) {
  (void)u;
  gtk_widget_set_visible(win, FALSE);
  return TRUE;
}

/* Export the current list as M3U8 (RELEASE_GOALS 0.2.0 §1): the save
 * dialog picks the destination, m3u_write() does the rest. Titles fall
 * back to the row label (EXTINF-imported titles included), so an exported
 * list re-imports with the same display names. */
static void on_export_m3u_finished(GObject *obj, GAsyncResult *res,
                                   gpointer user_data) {
  AppWin *w = user_data;
  GFile *file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(obj), res, NULL);
  if (!file)
    return; /* cancelled */
  char *path = g_file_get_path(file);
  if (!path) {
    show_alert(w, _("Export failed"),
               g_strdup(_("The chosen location is not a local file.")));
    g_object_unref(file);
    return;
  }
  GList *entries = NULL;
  for (GList *l = w->tracks; l; l = l->next) {
    Track *t = l->data;
    M3uEntry *e = g_new0(M3uEntry, 1);
    e->path = g_strdup(t->path);
    e->title = (t->title && *t->title) ? g_strdup(t->title) : NULL;
    e->duration = t->duration;
    entries = g_list_append(entries, e);
  }
  guint n = g_list_length(entries);
  GError *e = NULL;
  gboolean ok = m3u_write(path, entries, &e);
  if (ok)
    show_alert(w, _("Playlist exported"),
               g_strdup_printf(_("Exported %u track%s to %s"), n,
                               n == 1 ? "" : "s", path));
  else
    show_alert(w, _("Export failed"),
               g_strdup(e ? e->message : _("unknown error")));
  if (e)
    g_error_free(e);
  m3u_entries_free(entries);
  g_free(path);
  g_object_unref(file);
}

static void on_export_m3u_clicked(GtkButton *btn, gpointer user_data) {
  (void)btn;
  AppWin *w = user_data;
  GtkFileDialog *dlg = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dlg, _("Export playlist as M3U"));
  gtk_file_dialog_set_accept_label(dlg, _("Export"));
  GtkFileFilter *filter = gtk_file_filter_new();
  gtk_file_filter_set_name(filter, _("M3U playlists"));
  gtk_file_filter_add_pattern(filter, "*.m3u");
  gtk_file_filter_add_pattern(filter, "*.m3u8");
  gtk_file_dialog_set_default_filter(dlg, filter);
  const char *base =
      (w->playlist_name && *w->playlist_name) ? w->playlist_name : "playlist";
  char *def = g_strdup_printf("%s.m3u8", base);
  gtk_file_dialog_set_initial_name(dlg, def);
  g_free(def);
  gtk_file_dialog_save(dlg, GTK_WINDOW(w->window), NULL,
                       on_export_m3u_finished, w);
  g_object_unref(dlg);
}

void on_playlist_picker_clicked(GtkButton *btn, gpointer user_data) {
  (void)btn;
  AppWin *w = user_data;
  refresh_playlist_menu(w);
  gtk_window_present(GTK_WINDOW(w->playlist_popover));
}

void invalidate_queue(AppWin *w) { w->queue_dirty = TRUE; }

void build_queue(AppWin *w) {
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

int pick_next(AppWin *w) {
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

void update_mode_buttons(AppWin *w) {
  const char *icon;
  switch (w->repeat_mode) {
    case REPEAT_ALL: icon = "media-playlist-repeat-symbolic"; break;
    case REPEAT_ONE: icon = "media-playlist-repeat-song-symbolic"; break;
    default:         icon = NULL; break;
  }
  /* A NULL icon name leaves the image blank: an empty button means off. */
  gtk_image_set_from_icon_name(GTK_IMAGE(w->repeat_icon), icon);
  const char *tip = w->repeat_mode == REPEAT_ALL ? _("Repeat: all (R)")
                  : w->repeat_mode == REPEAT_ONE ? _("Repeat: one (R)")
                                                 : _("Repeat: off (R)");
  gtk_widget_set_tooltip_text(w->repeat_button, tip);

  gtk_image_set_from_icon_name(GTK_IMAGE(w->shuffle_icon),
                               "media-playlist-shuffle-symbolic");
  if (w->shuffle)
    gtk_widget_add_css_class(w->shuffle_button, "mode-active");
  else
    gtk_widget_remove_css_class(w->shuffle_button, "mode-active");
  gtk_widget_set_tooltip_text(w->shuffle_button,
                              w->shuffle ? _("Shuffle: on (S)") : _("Shuffle: off (S)"));
}

void cycle_repeat(AppWin *w) {
  w->repeat_mode = (RepeatMode)((w->repeat_mode + 1) % 3);
  settings_save(w);
  update_mode_buttons(w);
  mpris_sync(w); /* LoopStatus push */
}

void toggle_shuffle(AppWin *w) {
  w->shuffle = !w->shuffle;
  invalidate_queue(w); /* on: rebuild from the current track; off: discard */
  settings_save(w);
  update_mode_buttons(w);
  mpris_sync(w); /* Shuffle push */
}

void update_group_button(AppWin *w) {
  if (w->group_by_album)
    gtk_widget_add_css_class(w->group_button, "mode-active");
  else
    gtk_widget_remove_css_class(w->group_button, "mode-active");
  gtk_widget_set_tooltip_text(w->group_button,
                              w->group_by_album
                                  ? _("Group by album: on (G)")
                                  : _("Group by album: off (G)"));
  update_playlist_header(w);
}

void toggle_group_by_album(AppWin *w) {
  w->group_by_album = !w->group_by_album;
  reorder_flag_trace(w, "toggle_group_by_album");
  settings_save(w);
  update_group_button(w);
  rebuild_playlist_rows(w); /* also re-marks the current track */
}

void update_mute_button(AppWin *w) {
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
                              w->muted ? _("Unmute (M)") : _("Mute (M)"));
}

void toggle_mute(AppWin *w) {
  w->muted = !w->muted;
  if (w->player.volume)
    g_object_set(w->player.volume, "mute", w->muted, NULL);
  update_mute_button(w);
  settings_save(w);
}

void update_loudnorm_button(AppWin *w) {
  if (w->loudnorm && rgvolume_available)
    gtk_widget_add_css_class(w->loudnorm_button, "mode-active");
  else
    gtk_widget_remove_css_class(w->loudnorm_button, "mode-active");
  const char *tip =
      !rgvolume_available
          ? _("Loudness normalization: unavailable (rgvolume plugin missing)")
          : w->loudnorm
              ? _("Loudness normalization: on (L) — ReplayGain/RVA2 tags applied, peak-guarded")
              : _("Loudness normalization: off (L)");
  gtk_widget_set_tooltip_text(w->loudnorm_button, tip);
}

void toggle_loudnorm(AppWin *w) {
  if (!rgvolume_available) return;
  w->loudnorm = !w->loudnorm;
  settings_save(w);
  update_loudnorm_button(w);
}
