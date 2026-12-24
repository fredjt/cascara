#ifndef CASCARA_H
#define CASCARA_H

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

/* X11 window geometry (RELEASE_GOALS §2; audited for 0.2.0 §3 Wayland
 * verification): position save/restore lives in ui.c and is X11-only — on
 * Wayland the position is compositor-controlled and deliberately not fought.
 * Size restoration is backend-agnostic: build_window seeds
 * gtk_window_set_default_size from the saved size on every backend. This is
 * the only live gdkx.h include — the copies once kept in main.c,
 * player.c and playlist.c were dead (no gtk included before their guards,
 * so GDK_WINDOWING_X11 was never defined there) and were removed. */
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
/* The persistent track index (RELEASE_GOALS 0.4.0 §1): pure GLib + SQLite,
 * no GTK — AppWin carries the handle. */
#include "library.h"
#include "browser.h" /* library-browser aggregation (0.4.0 §2) */

#ifndef G_FUNC
#define G_FUNC(f) ((void (*)(void))(f))
#endif

#include "mpris.h"
#include "meta_c.h"

/* Shared macros hoisted from the moved sections. */
#define PREWARM_MARGIN 5.0
#define SEEK_DEADBAND_S   1.5  /* slider moves <= this are not user seeks */
#define SEEK_TOLERANCE_S  1.0  /* "at target": query this close to target */
#define SEEK_STABLE_POLLS 2    /* consecutive matching polls to confirm */
#define SEEK_DEADLINE_MS  2000 /* accept the query result after this long */
#define ALBUM_COLUMN_CHARS 22
#define ARTIST_COLUMN_CHARS 20
#define DURATION_COLUMN_CHARS 8 /* fits "12:34:56"; tabular numerals keep it steady */
#define COVER_SIZE 96 /* tile edge in px */
#define SESSION_SAVE_MS 10000

/* Shared types (typedef blocks hoisted from main.c, dependency-ordered). */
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

/* Time the audio: when the first buffer of a track passes `vol` and when the
 * last one leaves it. The last sample's wall time is the reference point for
 * the gap to the next track. */
typedef struct {
  _Atomic gint64 first_us; /* wall µs of first buffer, -1 until seen */
  _Atomic gint64 last_end_us; /* wall µs the current track's audio ends */
  /* Play-count note (RELEASE_GOALS 0.4.0 §3 "Play counts & last played"):
   * the path of the track whose audible start this trace is waiting for.
   * player_attach() parks it (from the pipeline's filesrc location); the
   * main-loop tick (ui.c on_tick) consumes it once first_us is set and the
   * player is PLAYING — the moment the track becomes actually audible.
   * Main-thread only: the streaming-thread probe writes the atomics above,
   * never this field. NULL when no note is pending; trace_reset(),
   * player_destroy() and the next attach free it. */
  char *note_path;
} AudioTrace;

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

  /* Crossfade (RELEASE_GOALS 0.3.0 §4): while a fade window runs, the
   * incoming track's pipeline plays alongside the outgoing one. p->pipeline
   * and p->bus stay on the OUTGOING track until its EOS hands over
   * (crossfade_finish in ui.c), so the EOS branch in player.c can tell the
   * two cases apart. xfade_pipe is owned; xfade_vol is borrowed from it
   * (same convention as src/volume); xfade_tick is the ramp timer's source
   * id (0 = none). The ramp is driven by the outgoing track's position, so
   * pausing freezes it and a seek unwinds/replays it smoothly. */
  GstElement *xfade_pipe;  /* owned; the incoming pipeline, NULL when idle */
  GstElement *xfade_vol;   /* borrowed: its "vol" element */
  guint xfade_index;       /* track index of xfade_pipe */
  guint xfade_tick;        /* GSource id of the ramp timer, 0 = none */
  double xfade_start_pos;  /* outgoing position where the fade began */
  double xfade_span;       /* ramp length (s): outgoing's remaining at trigger */
  gboolean xfade_active;
} Player;

typedef struct {
  char *path;     /* owned */
  char *title;    /* owned, may be empty */
  char *artist;   /* owned, may be empty */
  char *album;        /* owned, may be empty (RELEASE_GOALS §2) */
  char *album_artist; /* owned, may be empty */
  char *date;         /* owned, may be empty */
  char *genre;     /* owned, may be empty (RELEASE_GOALS 0.3.0 §1 "Genre
                    * field"): ID3v1 numeric TCON references already resolved
                    * to names by the reader, Vorbis GENRE verbatim */
  int track;      /* track number, 0 when unknown */
  int disc;       /* disc number, 0 when unknown */
  double rg_gain_db; /* ReplayGain gain to bake into the pipeline, dB; 0 = no
                      * usable tag or the peak guard capped it to nothing
                      * (RELEASE_GOALS 0.2.0 §2) */
  double duration;/* seconds, -1 if unknown */
  /* Missing flag (RELEASE_GOALS 0.4.0 §2 "Library view"): the store says the
   * file was gone at the last scan. Rows draw dimmed with a tooltip, and a
   * play attempt toasts and skips instead of failing hard. FALSE for every
   * track built from disk (g_new0 default); library_show() sets it from the
   * store, and a completed scan mirrors flag changes onto live rows. */
  gboolean missing;
  /* Per-track play state (RELEASE_GOALS 0.4.0 §3 "Play counts & last
   * played"): how often the track became actually audible, and when
   * (µs epoch, 0 = never). Populated from the store wherever a row is
   * built from it — ingest (add_tracks_ext) and the store-backed views
   * (row_from_library) — and kept current live by the audible-start note
   * (playlist.c play_note_audible). Drives the row tooltip and the smart
   * play_count rule; last_played stays UI-only in 0.4.0 (no rule field —
   * epoch-day semantics are awkward; noted for later). */
  gint64 play_count;
  gint64 last_played;
} Track;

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
  GtkWidget *xfade_spin;    /* crossfade seconds 0-10 (RELEASE_GOALS 0.3.0 §4) */
  GtkWidget *xfade_button;  /* menu button opening the crossfade popover */
  GtkWidget *mute_button;
  GtkWidget *mute_icon;      /* image inside mute_button */
  GtkWidget *loudnorm_button; /* loudness normalization toggle (RELEASE_GOALS §1) */
  GtkWidget *notify_button;   /* track-change notifications toggle (RELEASE_GOALS 0.2.0 §3) */
  GtkWidget *group_button;    /* "group by album" view toggle (RELEASE_GOALS §2) */
  GtkWidget *tagedit_button;  /* "Edit tags…" toolbar button (RELEASE_GOALS
                               * 0.3.0 §2); sensitivity and tooltip track the
                               * selection's formats (update_tagedit_button) */
  GtkWidget *guess_button;    /* "Guess tags…" toolbar button (RELEASE_GOALS
                               * 0.3.0 §2 "Filename guessing"); the same
                               * writability gate, over the selection or the
                               * whole playlist (update_guess_button) */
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

  /* Favorites (RELEASE_GOALS 0.2.0 §1, store-backed since 0.4.0 §3): per-
   * path star state, seeded from the library store's star column at launch
   * (favorites.kf was migrated into it and retired) and written back to
   * the store on every toggle. The kf remains the home only in degraded
   * mode (the store was refused at launch). Keys are the canonical
   * (realpath) Track paths — the same spelling add_tracks stores and the
   * session writes. favorites_view is TRUE while the live list is the
   * Favorites view: a scratch, unbound list of the starred tracks that
   * follows the stars live (un-starring a row removes it). */
  GHashTable *favorites;    /* path -> GINT_TO_POINTER(1); owned, never NULL after favorites_init */
  gboolean favorites_view;
  /* Library view (RELEASE_GOALS 0.4.0 §2): TRUE while the live list is the
   * store rendered as a scratch, unbound view — every indexed track, the
   * missing-flagged ones included. Re-clicking the picker's pinned "♫ Library"
   * entry re-reads the store, so the view is a live reflection of it; it is
   * never saved into a playlist, renamed or deleted (the Favorites rules). */
  gboolean library_view;
  /* Library browser (RELEASE_GOALS 0.4.0 §2): the side-pane tree over the
   * store (Artists → Albums, Genres, Years; browser.c is the pure
   * aggregation). browser_panel/box live in the window's split, hidden
   * until the toolbar's "Browser" toggle shows them; browser_tree builds
   * lazily on first show and refreshes after every scan or store change.
   * browser_view is TRUE while the live list is one node's tracks — a
   * scratch, unbound view like the Library view's; browser_desc names the
   * bound node in the playlist header, and browser_bound is the borrowed
   * node it was bound from (cleared when the tree rebuilds or the view is
   * left, the same way clear_live_playlist drops the other view flags). */
  GtkWidget *browser_panel;
  GtkWidget *browser_box;
  GtkWidget *browser_toggle;
  BrowserTree *browser_tree; /* owned; NULL until first built */
  gboolean browser_view;
  char *browser_desc;               /* owned; header label of the bound node */
  const BrowserNode *browser_bound; /* borrowed; NULL when no node view */
  /* Smart playlists (RELEASE_GOALS 0.2.0 §1): saved rule sets (smart.h)
   * evaluated into a live view the way the Favorites view follows the
   * stars. smart_bound names the bound playlist while the view is live. */
  gboolean smart_view;
  char *smart_bound; /* owned; NULL when no smart view is bound */
  GList *smart;      /* SmartPlaylist* from smart.h, loaded by smart_init */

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
  gboolean notify_tracks;     /* track-change notifications (RELEASE_GOALS
                               * 0.2.0 §3): GNotification now-playing announce;
                               * persisted, ON by default */
  double volume;              /* user's volume level, persisted in settings */
  double crossfade_s;         /* crossfade overlap 0-10 s, 0 = off (default);
                               * persisted in settings (RELEASE_GOALS 0.3.0 §4) */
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

  /* Library store (RELEASE_GOALS 0.4.0 §1): the persistent track index and
   * the registered-folders list ($XDG_DATA_HOME/cascara/library.db). NULL
   * when the store could not be opened — every library call site tolerates
   * that and the player behaves exactly as before 0.4.0 (the library is
   * additive, never load-bearing). Main-thread only (library.h). */
  Library *lib;
  GtkWidget *lib_dialog;   /* the Library dialog, NULL when closed — the
                            * background-scan progress targets it (ui.c) */
} AppWin;

typedef struct {
  AppWin *w;
  char *path;
  int gen;
  gboolean loudnorm;    /* snapshot of the toggle at request time */
  double rg_gain_db;    /* snapshot of the track's ReplayGain gain (0.2.0 §2) */
} PrewarmJob;

typedef struct {
  gboolean header;  /* album header row instead of a track row */
  guint track;      /* index into w->tracks (unused when header) */
  guint group;      /* index into w->groups */
  GtkWidget *artist; /* the row's artist label; hidden while the view is grouped */
  GtkWidget *album; /* the row's album label; hidden while the view is grouped */
  GtkWidget *star;  /* the row's favorite star button (RELEASE_GOALS 0.2.0 §1);
                     * NULL on header rows */
} RowRef;

typedef struct {
  char *key;   /* normalized grouping key (album artist + album title) */
  char *album; /* album title; NULL for the synthetic "(no album)" group */
  char *artist;/* album artist when tagged, else the first track artist */
  gboolean artist_is_album_artist; /* upgrade rule, see compute_view() */
  char *date;  /* first non-empty date in the group; NULL when there is none */
  GArray *entries; /* GroupEntry, sorted into display order */
} AlbumGroup;

typedef struct {
  guint index;
  int disc;
  int track;
  int pos; /* -1 while no column sort is active */
} GroupEntry;

typedef struct {
  guint index;
  char *key; /* owned; NULL for the length column */
  double num;
} SortKey;

typedef enum { PROMPT_SAVE_AS, PROMPT_RENAME, PROMPT_NEW } NamePromptMode;

typedef struct {
  AppWin *w;
  NamePromptMode mode;
  char *initial; /* pre-filled text (rename), or "" */
} NamePrompt;

typedef struct {
  AppWin *w;
  char *name;
} PickJob;

typedef struct {
  AppWin *w;
  char *name;
} DeleteJob;


/* Shared state (was the 'Window / app state' section of main.c). */
/* Window / app state                                                  */
/* ------------------------------------------------------------------ */


/* Sortable playlist columns (RELEASE_GOALS §2 "Column headers + sortable
 * playlist"). SORT_NONE is the natural order: insertion order in the flat
 * view, disc/track order inside album groups when the view is grouped. */

extern const char *TRACK_CSS_CURRENT;

void seek_cancel(AppWin *w);

/* ------------------------------------------------------------------ */

/* Forward declarations shared across modules. */
void auto_advance(AppWin *w);
void silent_reflip_schedule(AppWin *w);
void save_session(AppWin *w);
void restore_session(AppWin *w);
void free_track(gpointer p);
void clear_live_playlist(AppWin *w);
void update_playlist_header(AppWin *w);
void refresh_playlist_menu(AppWin *w);
GKeyFile *playlists_load(void);

/* Favorites (RELEASE_GOALS 0.2.0 §1, store-backed since 0.4.0 §3): star
 * wiring over the store's star column (favorites.c remains the pure kf
 * reader — the migration's source and the degraded-mode fallback).
 * favorites_init seeds the hash (idempotent; must run before the first
 * rows are built); favorites_toggle_path flips one track's star, writes
 * the store, re-draws the row and — while the Favorites view is showing —
 * removes an un-starred track from the live list; favorites_show loads the
 * starred tracks into the list as a scratch, unbound view. */
void favorites_init(AppWin *w);
gboolean favorites_is_starred(AppWin *w, const char *path);
void favorites_toggle_path(AppWin *w, const char *path);
void favorites_toggle_selected(AppWin *w);
void favorites_show(AppWin *w);
/* Library view (RELEASE_GOALS 0.4.0 §2): bind the whole store into the live
 * list as a scratch, unbound view — the picker's pinned "♫ Library" entry.
 * Rows come from the store (not a disk re-read), so missing-flagged tracks
 * are listed with their stored metadata, dimmed. A no-op toast when the
 * store could not be opened. */
void library_show(AppWin *w);
/* Bind one Library-browser node's tracks (0.4.0 §2) as a scratch, unbound
 * live view — the library_show machinery scoped to a browser.c tree node.
 * `node` is borrowed from w->browser_tree; the view's rows are copies and
 * outlive a tree rebuild. */
void browser_bind_node(AppWin *w, const BrowserNode *node);
/* Tag editor dialog (RELEASE_GOALS 0.3.0 §2 "Edit Tags dialog"): edits the
 * tags of the selected tracks (the list box is multi-select; Ctrl+click adds
 * rows) or of the current track when nothing is selected. A no-op when the
 * target set holds no writable format — the same gate that keeps the toolbar
 * button insensitive. update_tagedit_button() maintains that gate wherever
 * the selection or the track list changes. */
void prompt_tag_editor(AppWin *w);
void update_tagedit_button(AppWin *w);
/* Filename guessing (RELEASE_GOALS 0.3.0 §2 "Filename guessing
 * (review-first)"): suggestions parsed from "Artist - Title"-style
 * filenames for the selected tracks — or, with nothing selected, the whole
 * playlist — reviewed row by row in a modal dialog. Only approved rows are
 * written, through the §1 writers, and only into fields the file leaves
 * blank; Cancel and every unchecked row leave their files byte-identical.
 * update_guess_button() maintains the toolbar gate wherever the selection
 * or the track list changes, exactly like the tag editor's. */
void prompt_filename_guess(AppWin *w);
void update_guess_button(AppWin *w);
void on_favorites_pick_clicked(GtkButton *btn, gpointer user_data);
void on_library_pick_clicked(GtkButton *btn, gpointer user_data);
void smart_init(AppWin *w);
void smart_show(AppWin *w, const char *name);
void smart_filter_view(AppWin *w);
void smart_persist(AppWin *w);
void playlists_store(GKeyFile *kf);
void player_watch_bus(gpointer w, Player *p);
int pick_next(AppWin *w);
void update_now_playing(AppWin *w);
void invalidate_cover(AppWin *w);           /* force the tile to reload next update */
void cover_cache_refresh(const char *path); /* re-mirror a file's art for MPRIS */
char *art_cache_uri(const char *path);      /* cached art's file:// URI, or NULL */
gboolean reorder_draggable(AppWin *w);
void reorder_flag_trace(AppWin *w, const char *where);
void attach_drag_source(GtkWidget *row, AppWin *w, const char *path);
void invalidate_queue(AppWin *w);
void mpris_sync(AppWin *w);
void invalidate_queue(AppWin *w);
int pick_next(AppWin *w);
gboolean gap_prewarm_ready(AppWin *w);
gboolean on_window_close_request(GtkWidget *win, gpointer user_data);

/* Cross-module functions. */
gboolean gap_debug(void);
void trace_reset(AudioTrace *t);
/* Consume one audible start (RELEASE_GOALS 0.4.0 §3): the store increments
 * the track's play_count and stamps last_played, the live rows of that path
 * refresh in place, and the Track structs the smart-playlist rules evaluate
 * keep current counts. Called by on_tick() with the note player_attach()
 * parked in the trace; playlist.c owns the implementation. */
void play_note_audible(AppWin *w, const char *path);
void player_detach_bus(Player *p);
void player_destroy(Player *p);
void fmt_time(double seconds, char *out, size_t n);
char *file_stem(const char *path);
void show_alert_on(GtkWidget *parent, const char *message, char *detail );
void show_alert(AppWin *w, const char *message, char *detail );
void show_toast(AppWin *w, const char *message);

/* §4 "Corrupt-store resilience": TRUE when this launch's library_open()
 * was refused and a fresh store was built in its place. The registered-
 * folders mirror (library-folders.ini) carries the folder list across the
 * store's death; on_activate replays it and the launch rescan re-indexes. */
gboolean store_recovered_flag(void);
void player_watch_bus(gpointer w, Player *p);
void player_attach(AppWin *w, GstElement *pipe, AudioTrace *trace);
void prewarm_start(AppWin *w);
GstElement *gap_claim_prewarm(AppWin *w, guint index);
gboolean gap_prewarm_ready(AppWin *w);
void player_load(AppWin *w, Track *t);
void player_play(AppWin *w);
void player_pause(AppWin *w);
void player_seek(AppWin *w, double seconds);
double player_position(AppWin *w);
double player_duration(AppWin *w);
void seek_cancel(AppWin *w);
void seek_begin(AppWin *w, double target);
void seek_poll(AppWin *w);
RowRef *row_ref(GtkWidget *row);
void attach_row_ref(GtkWidget *row, gboolean header, guint track, guint group, GtkWidget *artist, GtkWidget *album, GtkWidget *star);
void select_current_row(AppWin *w);
gboolean track_matches_filter(const Track *t, const char *needle_lc);
void update_search_count(AppWin *w);
const char *sort_column_name(SortColumn c);
const char *sort_column_ini(SortColumn c);
SortColumn parse_sort_column(const char *name);
void update_sort_headers(AppWin *w);
void rebuild_playlist_rows(AppWin *w);
void refresh_playlist_marks(AppWin *w);
void reorder_flag_trace(AppWin *w, const char *where);
GdkDragAction on_reorder_motion(GtkDropTarget *target, double x, double y, gpointer user_data);
void on_reorder_leave(GtkDropTarget *target, gpointer user_data);
gboolean on_reorder_drop(GtkDropTarget *target, GValue *value, double x, double y, gpointer user_data);
void move_selected_track(AppWin *w, gboolean down);
void update_now_playing(AppWin *w);
void add_tracks(AppWin *w, GList *paths , gboolean play_first, gboolean announce_dupes  );

/* Route a mixed batch of paths (drag-and-drop, GApplication ::open, the
 * add dialog): .m3u/.m3u8 files are parsed and their entries added
 * alongside regular files and folders, in the order given
 * (RELEASE_GOALS 0.2.0 §1 "M3U import"). */
void add_paths_or_playlists(AppWin *w, GList *paths, gboolean play_first,
                            gboolean announce_dupes);
void select_and_play(AppWin *w, guint index);
void advance(AppWin *w, int delta);
void auto_advance(AppWin *w);
void toggle_play_pause(AppWin *w);
char *settings_path(void);

/* The registered-folders mirror (RELEASE_GOALS 0.4.0 §4 "Corrupt-store
 * resilience"): cascara/library-folders.ini beside settings.ini, rewritten
 * whenever a registration changes. settings_save() rewrites settings.ini
 * from scratch, so the mirror lives in its own file and survives both
 * that rewrite and the store's death. main.c reads it when a store was
 * refused and rebuilt, and replays the registrations. save takes a
 * GPtrArray of paths (borrowed, not freed); load owns its array (free
 * with g_ptr_array_free(arr, TRUE)) and returns NULL when the mirror is
 * absent or unreadable, which callers treat as "nothing mirrored". */
void library_mirror_save(GPtrArray *folders);
GPtrArray *library_mirror_load(void);
void settings_load(AppWin *w);
void settings_save(AppWin *w);
void save_session(AppWin *w);
void restore_session(AppWin *w);
void init_named_playlists(AppWin *w);
void refresh_playlist_menu(AppWin *w);
gboolean on_playlist_dialog_close_request(GtkWidget *win, gpointer u);
void on_playlist_picker_clicked(GtkButton *btn, gpointer user_data);
void invalidate_queue(AppWin *w);
int pick_next(AppWin *w);
void update_mode_buttons(AppWin *w);
void cycle_repeat(AppWin *w);
void toggle_shuffle(AppWin *w);
void update_group_button(AppWin *w);
void toggle_group_by_album(AppWin *w);

/* Ctrl+? overlay listing every shortcut (RELEASE_GOALS 0.2.0 §4). */
void show_shortcut_help(AppWin *w);
void update_mute_button(AppWin *w);
void toggle_mute(AppWin *w);
void update_loudnorm_button(AppWin *w);
void toggle_loudnorm(AppWin *w);

/* Track-change notifications (RELEASE_GOALS 0.2.0 §3): announce each track
 * that starts through GNotification; silent unless w->notify_tracks. */
void notify_track_changed(AppWin *w);
void update_notify_button(AppWin *w);
void toggle_notify(AppWin *w);

/* Crossfade (RELEASE_GOALS 0.3.0 §4): engine in ui.c, pure rules in
 * crossfade.c. crossfade_begin() runs from on_tick once the outgoing track
 * enters the fade window and claims the prewarmed incoming pipeline; the
 * ramp timer then fades both "vol" elements linearly. crossfade_finish() is
 * called from the outgoing track's EOS (player.c's bus watch) and hands the
 * player over to the incoming track. */
void crossfade_begin(AppWin *w);
void crossfade_finish(AppWin *w);
gboolean on_tick(gpointer user_data);
void free_track(gpointer p);
void clear_live_playlist(AppWin *w);
void on_volume_changed(GtkRange *range, gpointer user_data);
void build_window(AppWin *w);
/* Library (RELEASE_GOALS 0.4.0 §1 "Folder registration"): schedule the
 * one-shot launch rescan of every registered folder (store-only; the
 * playlist is untouched). Scans run on background workers with a batched
 * store save (§1 "Incremental scan"); no-op when the store is
 * unavailable. */
void library_rescan_schedule(AppWin *w);
/* Library (§1 "Folder registration"): upsert one freshly-read track into
 * the store (ui.c). The fingerprint comes from a stat; a vanished file is
 * simply not indexed. The state columns are never touched, and the call is
 * a no-op when the store is unavailable. Shared with the favorites star
 * write (§3), which indexes the row before starring a path the store has
 * not seen yet. */
void library_index_track(AppWin *w, Track *t);
/* Library (§1 "Incremental scan"): stop background folder scans at
 * shutdown — cancel, wait (bounded) for the running worker, flush its
 * completed results to the store, free queued jobs and the progress
 * timer. Call before library_close(); safe with nothing running. */
void library_scan_shutdown(void);
/* Library (§1 "Live folder monitoring"): drop every inotify watch and any
 * owed monitor-driven rescan retry at shutdown. Call before
 * library_scan_shutdown() so no watch dispatches a change callback at a
 * half-shutdown AppWin. Safe with nothing watched. */
void library_monitor_shutdown(void);
extern gboolean sort_cmp_desc;

/* Cross-module file-scope variables (defined once, in their module). */
extern AudioTrace trace_cur;
extern gboolean rgvolume_available;
extern gint64 session_last_save_us;
extern gboolean session_saving_paused;
extern int reorder_debug_on;
extern const char ROW_REF_KEY[];
extern const char *AUDIO_EXTS[];

#endif /* CASCARA_H */
