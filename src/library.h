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

/* All starred paths (the favorites state, RELEASE_GOALS 0.4.0 §3
 * "Favorites migration"), sorted by path. NULL + GError on failure;
 * otherwise a GPtrArray of owned strings, freed with
 * g_ptr_array_free(arr, TRUE) — empty when nothing is starred, never
 * NULL-with-success. favorites_init() seeds its live hash from this. */
GPtrArray *library_list_starred(Library *lib, GError **error);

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

/* ------------------------------------------------------------------ */
/* The Library manager (0.4.0 §2 "Library manager")                   */
/* ------------------------------------------------------------------ */
/*
 * The manager dialog shows, per registered folder, its track count and
 * last-scan time, plus library-wide totals and the store's own location
 * and size. Everything below is read-only bookkeeping or the one manual
 * deletion scans deliberately do NOT do (the §1 rule: vanished files are
 * flagged, deletion stays a manual action) — remove_missing is that
 * action, and the only bulk delete in the store besides unregistration. */

/* Whole-store totals for the manager: count = every entry; duration =
 * the sum of KNOWN durations in seconds (entries with duration -1 —
 * unknown — contribute 0, so the total never goes negative); missing =
 * entries carrying the missing flag. Any out field may be NULL (skip it).
 * TRUE unless the SQL itself failed. */
typedef struct {
  gint64 count;
  double duration;
  gint64 missing;
} LibraryStats;

gboolean library_stats(Library *lib, LibraryStats *out, GError **error);

/* Delete every missing-flagged entry — the manager's "Remove missing
 * entries" cleanup. Returns the number of rows removed (0 when nothing
 * is flagged); -1 on failure (GError set). Entries without the flag are
 * never touched, and playlists live in other files: both keep their rows
 * (the documented unregister semantics apply here too). */
gint64 library_remove_missing(Library *lib, GError **error);

/* Stamp `folder`'s last-scan time (µs epoch) after a scan of it completed
 * — the manager shows when each folder was last seen. FALSE — no error —
 * when the folder is not registered (nothing to stamp); FALSE + GError on
 * a bad argument or SQL failure. Re-scanning overwrites the stamp. */
gboolean library_note_scan(Library *lib, const char *folder, gint64 when_us,
                           GError **error);

/* The last-scan time (µs epoch) recorded for `folder`; 0 when never
 * scanned (or not registered), -1 on failure. */
gint64 library_last_scan(Library *lib, const char *folder, GError **error);

/* The open store's file path — the manager's "store location" line for
 * supportability (size is the caller's stat() of it). Borrowed. */
const char *library_path(Library *lib);

/* ------------------------------------------------------------------ */
/* Incremental scan (0.4.0 §1 "Incremental scan & change detection")  */
/* ------------------------------------------------------------------ */
/*
 * A folder scan diffs what is on disk against what the store holds for
 * that folder, then applies the difference in one batched transaction.
 * The diff is pure set logic over two hashes and lives here (no GTK,
 * no store handle) so the ctest suite can cover it on fixture
 * directories; the app runs it on a background worker against a
 * snapshot taken on the main thread (library.h: the store handle is
 * main-thread-only).
 *
 * Fingerprint: mtime µs + size — the same pair library_upsert stores.
 * A file whose fingerprint moved gets its metadata re-read (picking up
 * external tag edits); a vanished file is FLAGGED MISSING, never
 * deleted (§1: deletion stays a manual action in the manager); a
 * flagged file that reappears is unflagged.
 */

/* One file in a scan's two sets. Both sides are keyed by the normalized
 * absolute path (the store-key rule). The `missing` field is meaningful
 * on the STORED side only (the snapshot's flag); the found-on-disk side
 * leaves it FALSE. */
typedef struct {
  gint64 mtime_us; /* fingerprint: file mtime, µs epoch */
  gint64 size;     /* fingerprint: file size, bytes */
  gboolean missing;
} LibraryScanEntry;

/* One entry of a plan's index list: a file to (re)index — read its
 * metadata, then upsert with this fingerprint. Owned; freed with
 * library_scan_found_free(). */
typedef struct {
  char *path;          /* normalized absolute path */
  LibraryScanEntry fp; /* fingerprint as found on disk */
} LibraryScanFound;

void library_scan_found_free(LibraryScanFound *f);

/* The result of diffing one folder's scan. All lists hold owned strings
 * (index holds LibraryScanFound*), sorted by path; free with
 * library_scan_plan_free(). */
typedef struct {
  GPtrArray *index;  /* LibraryScanFound*: new, or fingerprint changed
                      * (this also covers a flagged-missing file that
                      * reappeared with a new fingerprint — the upsert
                      * clears the flag) */
  GPtrArray *unflag; /* char*: flagged missing, back on disk with the
                      * stored fingerprint — just clear the flag */
  GPtrArray *flag;   /* char*: vanished from disk (and not already
                      * flagged) — set the missing flag; never deleted */
} LibraryScanPlan;

void library_scan_plan_free(LibraryScanPlan *p);

/* Snapshot side of a scan: one LibraryScanEntry per stored track under
 * `folder` (the library_list_prefix rule: recursive, trailing slashes
 * trimmed, glob metacharacters literal), keyed by path. The app builds
 * this on the main thread before starting the worker; ctest builds it
 * from a seeded store. NULL + GError on failure (bad folder, SQL);
 * otherwise a GHashTable (char* key → LibraryScanEntry* value, both
 * freed) the caller destroys when done. Never NULL-with-success for an
 * empty folder: that yields an empty table. */
GHashTable *library_scan_snapshot(Library *lib, const char *folder,
                                  GError **error);

/* The diff itself — pure, total, no failure mode. `stored` is the
 * snapshot (library_scan_snapshot's output shape); `found` maps
 * normalized paths to the fingerprints stat'd off disk (same value
 * type; `missing` ignored). Either may be NULL and is treated as the
 * empty set — note the safety direction: a NULL `found` (a failed
 * enumeration) yields an EMPTY plan, never a mass-flag of the folder.
 * Owned; free with library_scan_plan_free(). */
LibraryScanPlan *library_scan_plan(GHashTable *stored, GHashTable *found);

/* One upsert a scan produces: an owned normalized path plus owned
 * metadata (the LibraryMeta strings are g_strdup'd copies — free with
 * library_scan_rec_free(); NULL strings are stored as ""). */
typedef struct {
  char *path;
  LibraryMeta meta;
} LibraryScanRec;

void library_scan_rec_free(LibraryScanRec *r);

/* Apply a scan's results as ONE batched transaction (§1: "store saves
 * are batched … so a 1k-file scan is not 1k writes"): upsert every rec,
 * clear missing on every unflag path, set missing on every flag path.
 * All-or-nothing — any failure rolls the whole batch back and reports
 * via GError (the store keeps its previous contents, the durability
 * discipline of §1 "Track index store"). Per-row ops are the ordinary
 * ones: upserts refresh metadata + fingerprint and clear missing, and
 * never touch date_added/play_count/last_played/star; unflag/flag for a
 * path outside the store are harmless no-ops, not errors. Paths must
 * already be normalized (the scan normalizes; this does not re-run
 * realpath per row). TRUE on success. */
gboolean library_apply_scan(Library *lib, GPtrArray *recs /* LibraryScanRec* */,
                            GPtrArray *unflag /* char* */, GPtrArray *flag,
                            GError **error);

G_END_DECLS

#endif /* CASCARA_LIBRARY_H */
