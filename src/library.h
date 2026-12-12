#ifndef CASCARA_LIBRARY_H
#define CASCARA_LIBRARY_H

// Cascara — the persistent track index (RELEASE_GOALS 0.4.0 §1 "Track index
// store").
//
// The permanent record of every track Cascara has ever seen: one SQLite
// database, one entry per normalized absolute path, holding all Track
// fields plus a file fingerprint (mtime + size) for change detection and
// the per-track state (date_added, play_count, last_played, star). Pure
// GLib + SQLite — no GTK, no GStreamer — so the ctest suite links it on its
// own, exactly like m3u.c / smart.c / nameguess.c / favorites.c. The AppWin
// wiring (Library view, folder registration, scanning) lands with the §2
// bullets; this module is the store underneath them.
//
// Keys: entries are keyed by the normalized absolute path — the same
// canonicalization ui.c's path_key() applies to playlist rows (realpath,
// falling back to the path as given when it cannot be resolved), so store
// keys, playlist keys and favorites keys all speak one path language.
// library_normalize_path() is that rule, exposed for callers.
//
// Durability (0.4.0 scope note): WAL journal mode, busy_timeout, and
// synchronous=NORMAL. A process killed mid-write leaves the previously
// committed store intact — SQLite's journal does the work, and the test
// suite proves it with forked writers that die mid-transaction.
//
// Threading: not thread-safe by construction — one handle, one thread. The
// §2 scan worker hands finished metadata to the main loop (the app's
// existing worker→main handoff) rather than sharing a handle.

#include <glib.h>

G_BEGIN_DECLS

/* The opaque store handle (a sqlite3 connection + its path). */
typedef struct Library Library;

/* Error domain for every library_* failure. */
GQuark cascara_library_error_quark(void);

/* Metadata for one upsert: the Track fields the store keeps plus the file
 * fingerprint. Borrowed; NULL text fields are stored as "" (Track
 * semantics: owned, may be empty). duration is seconds with -1 = unknown;
 * track/disc are 0 = unknown; mtime_us is the file mtime in µs since the
 * epoch and size the file size in bytes — together the change-detection
 * fingerprint (§1 "Incremental scan"). */
typedef struct {
  const char *title;
  const char *artist;
  const char *album;
  const char *album_artist;
  const char *date;
  const char *genre;
  int track;
  int disc;
  double rg_gain_db;
  double duration;
  gint64 mtime_us;
  gint64 size;
} LibraryMeta;

/* One stored entry, as returned by the queries. Owned strings and memory;
 * free with library_track_free(). Text fields are "" when empty, never
 * NULL. Timestamps (date_added, last_played, mtime_us) are µs since the
 * epoch; 0 means "never"/"unknown". */
typedef struct {
  char *path; /* the key: normalized absolute path */
  char *title;
  char *artist;
  char *album;
  char *album_artist;
  char *date;
  char *genre;
  int track;
  int disc;
  double rg_gain_db;
  double duration; /* seconds; -1 = unknown */
  gint64 mtime_us; /* fingerprint: file mtime, µs epoch */
  gint64 size;     /* fingerprint: file size, bytes */
  gboolean missing;/* flagged: the file was absent at the last scan */
  gint64 date_added;
  gint64 play_count;
  gint64 last_played; /* µs epoch; 0 = never played */
  gboolean star;
} LibraryTrack;

/* One row of a browse aggregation: the pair (col_a value, col_b value) and
 * how many tracks fall in it. Owned; free with library_group_count_free(). */
typedef struct {
  char *key_a;
  char *key_b;
  gint64 count;
} LibraryGroupCount;

/* The store's default location: $XDG_DATA_HOME/cascara/library.db (or the
 * user-data fallback), mirroring favorites_path()'s XDG handling. Caller
 * frees. */
char *library_default_path(void);

/* The canonical path key rule (ui.c path_key()): realpath when resolvable,
 * the path as given otherwise. Caller frees. */
char *library_normalize_path(const char *path);

void library_track_free(LibraryTrack *t);
void library_group_count_free(LibraryGroupCount *g);

/* Open (creating if needed, including parent directories) the store at
 * `path`; sets up WAL + busy_timeout + synchronous=NORMAL and the schema
 * (idempotent). A corrupt or foreign file, or a database written by a newer
 * schema version, is refused with a GError — never silently reset. Returns
 * NULL on failure. */
Library *library_open(const char *path, GError **error);

/* Close the store (checkpointing the WAL first, best effort). NULL-safe. */
void library_close(Library *lib);

/* Insert or refresh the entry for `path` (normalized internally). Metadata
 * and fingerprint are overwritten; the file is by definition present now,
 * so a missing flag is cleared; the state columns (date_added, play_count,
 * last_played, star) are never touched — date_added is stamped on insert
 * only. TRUE unless the SQL itself failed. */
gboolean library_upsert(Library *lib, const char *path,
                        const LibraryMeta *meta, GError **error);

/* Delete the entry. TRUE when a row was removed, FALSE when `path` was not
 * in the store (not an error). */
gboolean library_remove(Library *lib, const char *path, GError **error);

/* Set/clear the missing flag (the vanished-file bookkeeping of §1
 * "Incremental scan"). FALSE when the path is not stored. */
gboolean library_set_missing(Library *lib, const char *path,
                             gboolean missing, GError **error);

/* Record a play: play_count += 1, last_played = `when_us` (µs epoch).
 * FALSE when the path is not stored. */
gboolean library_mark_played(Library *lib, const char *path, gint64 when_us,
                             GError **error);

/* Set/clear the star (the favorites state, migrated in §3). FALSE when the
 * path is not stored. */
gboolean library_set_star(Library *lib, const char *path, gboolean star,
                          GError **error);

/* Fetch one entry by path. TRUE with *out filled (free with
 * library_track_free) when found; FALSE — no error — when not. */
gboolean library_get(Library *lib, const char *path, LibraryTrack **out,
                     GError **error);

/* Total number of entries; -1 on error (GError set). */
gint64 library_count(Library *lib, GError **error);

/* Entries whose path is under `folder` (a directory, recursive: the entry
 * path starts with folder + '/'; trailing slashes trimmed, glob metacharacters
 * in the folder name are matched literally). NULL + GError on failure or a
 * non-absolute folder; otherwise a GPtrArray of LibraryTrack* sorted by path
 * (empty when none), freed with g_ptr_array_free(arr, TRUE). */
GPtrArray *library_list_all(Library *lib, GError **error);
GPtrArray *library_list_prefix(Library *lib, const char *folder,
                               GError **error);
gint64 library_count_prefix(Library *lib, const char *folder,
                            GError **error);

/* Browse aggregation (§1 "queries"): counts of tracks per (col_a, col_b)
 * pair, sorted by both keys. Both columns must be one of artist, album,
 * album_artist, genre, date — anything else is a GError. NULL on failure;
 * otherwise a GPtrArray of LibraryGroupCount*, freed with
 * g_ptr_array_free(arr, TRUE). */
GPtrArray *library_group_counts(Library *lib, const char *col_a,
                                const char *col_b, GError **error);

/* Folder registration (0.4.0 §1 "Folder registration"): the persisted list
 * of library folders, kept in the same store (the `folders` table) keyed by
 * the normalized absolute path — the path_key() rule again, so a folder
 * registered through a symlinked path still matches the realpath'd track
 * keys under it. Registration survives restarts independently of
 * session.ini; the app rescans registered folders at launch and on demand,
 * and anything it is shown (added files, imports, drops, CLI opens) is
 * upserted into the store regardless of registration.
 *
 * Unregistration is a store-only operation: it removes the folder's
 * registration and its tracks (recursively) from the library, and never
 * touches playlists, which are path lists by design — a playlist keeps its
 * rows and stays playable after its folder is unregistered (documented
 * behavior, not a bug). */

/* Register `folder` (normalized internally; must be absolute, like the
 * prefix queries). Idempotent: registering an already-registered folder is
 * a no-op success. FALSE + GError only on a bad argument or SQL failure. */
gboolean library_register_folder(Library *lib, const char *folder,
                                 GError **error);

/* Unregister `folder`: atomically removes the registration and every track
 * under it (the same recursive prefix rule as library_list_prefix, glob
 * metacharacters matched literally). Tracks of other folders and all
 * per-track state stay untouched. FALSE — no error — when the folder was
 * not registered (nothing to undo); FALSE + GError on a bad argument or
 * SQL failure. */
gboolean library_unregister_folder(Library *lib, const char *folder,
                                   GError **error);

/* All registered folders, sorted by path. NULL + GError on failure;
 * otherwise a GPtrArray of owned strings, freed with
 * g_ptr_array_free(arr, TRUE). */
GPtrArray *library_list_folders(Library *lib, GError **error);

G_END_DECLS

#endif /* CASCARA_LIBRARY_H */
