// Cascara — the persistent track index (RELEASE_GOALS 0.4.0 §1).
// The contract lives in library.h; this file is the SQLite half.

#include "library.h"

#include <errno.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>

struct Library {
  sqlite3 *db;
  char *path;
};

/* Private error codes for the cascara-library-error quark. Callers only
 * need to know "an error was set"; the codes exist for debuggability. */
enum {
  CASCARA_LIBRARY_ERR_ARG = 1, /* bad argument (non-absolute folder, …) */
  CASCARA_LIBRARY_ERR_OPEN,    /* cannot create/open the file; refused store */
  CASCARA_LIBRARY_ERR_SQL,     /* statement failed on an open store */
};

GQuark cascara_library_error_quark(void) {
  static GQuark q = 0; /* single-threaded module (library.h: threading) */
  if (!q)
    q = g_quark_from_static_string("cascara-library-error");
  return q;
}

static void set_sql_error(GError **error, sqlite3 *db, const char *what) {
  g_set_error(error, cascara_library_error_quark(), CASCARA_LIBRARY_ERR_SQL,
              "%s: %s", what, sqlite3_errmsg(db));
}

char *library_normalize_path(const char *path) {
  /* The ui.c path_key() rule: realpath when resolvable, the path as given
   * otherwise (nonexistent files keep their spelling — the scan stats the
   * file before upserting it, so keys converge on the canonical form). */
  char *r = realpath(path, NULL);
  return r ? r : g_strdup(path);
}

char *library_default_path(void) {
  const char *xdg = g_getenv("XDG_DATA_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "library.db", NULL);
  return g_build_filename(g_get_user_data_dir(), "cascara", "library.db",
                          NULL);
}

/* Schema version 1 (PRAGMA user_version). Idempotent: IF NOT EXISTS lets an
 * existing store reopen untouched and a fresh file materialize whole. The
 * secondary indexes back the §2 browse aggregations (Artists → Albums,
 * Genres); the PRIMARY KEY index serves by-path and folder-prefix lookups. */
#define LIBRARY_SCHEMA_VERSION 1
static const char *SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS tracks ("
    "  path         TEXT PRIMARY KEY NOT NULL,"
    "  title        TEXT NOT NULL DEFAULT '',"
    "  artist       TEXT NOT NULL DEFAULT '',"
    "  album        TEXT NOT NULL DEFAULT '',"
    "  album_artist TEXT NOT NULL DEFAULT '',"
    "  date         TEXT NOT NULL DEFAULT '',"
    "  genre        TEXT NOT NULL DEFAULT '',"
    "  trackno      INTEGER NOT NULL DEFAULT 0,"
    "  discno       INTEGER NOT NULL DEFAULT 0,"
    "  rg_gain_db   REAL NOT NULL DEFAULT 0,"
    "  duration     REAL NOT NULL DEFAULT -1,"
    "  mtime_us     INTEGER NOT NULL DEFAULT 0,"
    "  size         INTEGER NOT NULL DEFAULT 0,"
    "  missing      INTEGER NOT NULL DEFAULT 0,"
    "  date_added   INTEGER NOT NULL DEFAULT 0,"
    "  play_count   INTEGER NOT NULL DEFAULT 0,"
    "  last_played  INTEGER NOT NULL DEFAULT 0,"
    "  star         INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS tracks_artist_album ON tracks(artist, album);"
    "CREATE INDEX IF NOT EXISTS tracks_album ON tracks(album);"
    "CREATE INDEX IF NOT EXISTS tracks_genre ON tracks(genre);"
    /* Folder registration (0.4.0 §1): the persisted list of library
     * folders. Additive at the same schema version — a store written
     * before this bullet picks the table up on reopen (IF NOT EXISTS),
     * so no migration and no version bump are needed.
     * last_scan (0.4.0 §2 "Library manager": the per-folder last-scan
     * time) is NOT additive this way — IF NOT EXISTS never touches an
     * existing table — so old stores get the column through the
     * column-presence check in ensure_folder_last_scan() below, still at
     * the same schema version. */
    "CREATE TABLE IF NOT EXISTS folders ("
    "  path       TEXT PRIMARY KEY NOT NULL,"
    "  date_added INTEGER NOT NULL DEFAULT 0,"
    "  last_scan  INTEGER NOT NULL DEFAULT 0"
    ");";

static gboolean exec_sql(Library *lib, const char *sql, const char *what,
                         GError **error) {
  char *msg = NULL;
  int rc = sqlite3_exec(lib->db, sql, NULL, NULL, &msg);
  if (msg)
    sqlite3_free(msg);
  if (rc != SQLITE_OK) {
    set_sql_error(error, lib->db, what);
    return FALSE;
  }
  return TRUE;
}

static void discard(Library *lib) {
  sqlite3_close_v2(lib->db);
  g_free(lib->path);
  g_free(lib);
}

/* Column-presence migration (additive, same schema version): stores
 * written before folders grew last_scan (0.4.0 §2 "Library manager")
 * keep their registration rows and pick the column up here —
 * CREATE TABLE IF NOT EXISTS never alters an existing table, so the
 * check is explicit. A store whose folders table predates last_scan is
 * still a version-1 store: nothing is lost, the stamp simply starts at
 * "never scanned". */
static gboolean ensure_folder_last_scan(Library *lib, GError **error) {
  sqlite3_stmt *st = NULL;
  gboolean has = FALSE;
  if (sqlite3_prepare_v2(lib->db, "PRAGMA table_info(folders)", -1, &st,
                         NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "folders table_info");
    return FALSE;
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    const char *name = (const char *)sqlite3_column_text(st, 1);
    if (name && g_strcmp0(name, "last_scan") == 0) {
      has = TRUE;
      break;
    }
  }
  sqlite3_finalize(st);
  if (has)
    return TRUE;
  return exec_sql(lib,
                  "ALTER TABLE folders ADD COLUMN last_scan INTEGER"
                  " NOT NULL DEFAULT 0",
                  "adding folders.last_scan", error);
}

Library *library_open(const char *path, GError **error) {
  g_return_val_if_fail(path != NULL && path[0] != '\0', NULL);

  char *dir = g_path_get_dirname(path);
  if (g_mkdir_with_parents(dir, 0755) < 0 &&
      !g_file_test(path, G_FILE_TEST_EXISTS)) {
    g_set_error(error, cascara_library_error_quark(),
                CASCARA_LIBRARY_ERR_OPEN, "cannot create %s: %s", dir,
                g_strerror(errno));
    g_free(dir);
    return NULL;
  }
  g_free(dir);

  Library *lib = g_new0(Library, 1);
  lib->path = g_strdup(path);
  int rc = sqlite3_open_v2(path, &lib->db,
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
  if (rc != SQLITE_OK) {
    g_set_error(error, cascara_library_error_quark(),
                CASCARA_LIBRARY_ERR_OPEN, "cannot open %s: %s", path,
                sqlite3_errmsg(lib->db));
    discard(lib);
    return NULL;
  }

  /* First real access: forces the header parse, so a corrupt or foreign
   * file is refused here (SQLITE_NOTADB) instead of misbehaving later —
   * the §2 manager's "corrupt store" path wants a clean error to report. */
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(lib->db, "SELECT count(*) FROM sqlite_master", -1,
                         &st, NULL) != SQLITE_OK ||
      sqlite3_step(st) != SQLITE_ROW) {
    g_set_error(error, cascara_library_error_quark(), CASCARA_LIBRARY_ERR_OPEN,
                "%s is not a usable Cascara library database (corrupt or "
                "foreign file): %s",
                path, sqlite3_errmsg(lib->db));
    if (st)
      sqlite3_finalize(st);
    discard(lib);
    return NULL;
  }
  sqlite3_finalize(st);

  /* Durability setup (0.4.0 scope note): WAL so readers never block the
   * writer, busy_timeout so a second opener waits instead of failing, and
   * synchronous=NORMAL — with WAL that is still crash-safe (only the last
   * checkpoints' worth of durability window widens, which the kill tests
   * below exercise). */
  if (!exec_sql(lib, "PRAGMA journal_mode=WAL", "enabling WAL mode", error) ||
      !exec_sql(lib, "PRAGMA busy_timeout=5000", "setting busy_timeout",
                error) ||
      !exec_sql(lib, "PRAGMA synchronous=NORMAL", "setting synchronous",
                error) ||
      !exec_sql(lib, SCHEMA_SQL, "creating schema", error) ||
      !ensure_folder_last_scan(lib, error)) {
    discard(lib);
    return NULL;
  }

  /* Schema-version guard: refuse a store written by a newer Cascara rather
   * than guessing at its layout; stamp fresh stores. */
  gint64 ver = 0;
  if (sqlite3_prepare_v2(lib->db, "PRAGMA user_version", -1, &st, NULL) ==
      SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW)
      ver = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  if (ver > LIBRARY_SCHEMA_VERSION) {
    g_set_error(error, cascara_library_error_quark(),
                CASCARA_LIBRARY_ERR_OPEN,
                "%s was written by a newer Cascara (schema version %" G_GINT64_FORMAT
                "); refusing to touch it",
                path, ver);
    discard(lib);
    return NULL;
  }
  if (ver < LIBRARY_SCHEMA_VERSION &&
      !exec_sql(lib, "PRAGMA user_version=" G_STRINGIFY(LIBRARY_SCHEMA_VERSION),
                "stamping schema version", error)) {
    discard(lib);
    return NULL;
  }
  return lib;
}

void library_close(Library *lib) {
  if (!lib)
    return;
  /* Best effort: fold the WAL back in so the .db file is self-contained
   * for backups and copies. The store works even if this fails. */
  sqlite3_exec(lib->db, "PRAGMA wal_checkpoint(TRUNCATE)", NULL, NULL, NULL);
  discard(lib);
}

void library_track_free(LibraryTrack *t) {
  if (!t)
    return;
  g_free(t->path);
  g_free(t->title);
  g_free(t->artist);
  g_free(t->album);
  g_free(t->album_artist);
  g_free(t->date);
  g_free(t->genre);
  g_free(t);
}

void library_group_count_free(LibraryGroupCount *g) {
  if (!g)
    return;
  g_free(g->key_a);
  g_free(g->key_b);
  g_free(g);
}

/* The upsert body against an ALREADY-normalized key. library_upsert()
 * normalizes first; library_apply_scan() feeds the scan's normalized
 * paths straight in (no per-row realpath). */
static gboolean upsert_key(Library *lib, const char *key,
                           const LibraryMeta *meta, GError **error) {
  /* One statement: insert-or-update is atomic by itself, and the DO UPDATE
   * arm deliberately never touches the state columns — date_added, star,
   * play_count and last_played survive a metadata refresh. missing=0: an
   * upsert means the file is present right now, so the flag clears (§1
   * "Incremental scan": reappearing files unflag on the next scan). */
  static const char *SQL =
      "INSERT INTO tracks (path, title, artist, album, album_artist, date,"
      "                    genre, trackno, discno, rg_gain_db, duration,"
      "                    mtime_us, size, missing, date_added)"
      " VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,0,?14)"
      " ON CONFLICT(path) DO UPDATE SET"
      "   title=excluded.title, artist=excluded.artist,"
      "   album=excluded.album, album_artist=excluded.album_artist,"
      "   date=excluded.date, genre=excluded.genre,"
      "   trackno=excluded.trackno, discno=excluded.discno,"
      "   rg_gain_db=excluded.rg_gain_db, duration=excluded.duration,"
      "   mtime_us=excluded.mtime_us, size=excluded.size, missing=0";
  sqlite3_stmt *st = NULL;
  gboolean ok = FALSE;
  if (sqlite3_prepare_v2(lib->db, SQL, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "upsert");
    return FALSE;
  }
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, meta->title ? meta->title : "", -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3, meta->artist ? meta->artist : "", -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 4, meta->album ? meta->album : "", -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 5, meta->album_artist ? meta->album_artist : "",
                    -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 6, meta->date ? meta->date : "", -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 7, meta->genre ? meta->genre : "", -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 8, meta->track);
  sqlite3_bind_int(st, 9, meta->disc);
  sqlite3_bind_double(st, 10, meta->rg_gain_db);
  sqlite3_bind_double(st, 11, meta->duration);
  sqlite3_bind_int64(st, 12, meta->mtime_us);
  sqlite3_bind_int64(st, 13, meta->size);
  sqlite3_bind_int64(st, 14, g_get_real_time()); /* date_added on insert */
  int rc = sqlite3_step(st);
  if (rc == SQLITE_DONE) {
    ok = TRUE;
  } else {
    set_sql_error(error, lib->db, "upsert");
  }
  sqlite3_finalize(st);
  return ok;
}

gboolean library_upsert(Library *lib, const char *path,
                        const LibraryMeta *meta, GError **error) {
  g_return_val_if_fail(lib != NULL && path != NULL && meta != NULL, FALSE);
  char *key = library_normalize_path(path);
  gboolean ok = upsert_key(lib, key, meta, error);
  g_free(key);
  return ok;
}

/* remove / set_missing / set_star: one-row updates keyed by path; TRUE only
 * when a row was actually affected (a path outside the store is not an
 * error, just nothing to do). */
static gboolean one_row_update(Library *lib, const char *sql,
                               const char *path, gint64 flag, GError **error,
                               const char *what) {
  g_return_val_if_fail(lib != NULL && path != NULL, FALSE);
  char *key = library_normalize_path(path);
  sqlite3_stmt *st = NULL;
  gboolean ok = FALSE;
  if (sqlite3_prepare_v2(lib->db, sql, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, what);
    g_free(key);
    return FALSE;
  }
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, flag);
  int rc = sqlite3_step(st);
  if (rc == SQLITE_DONE) {
    ok = sqlite3_changes(lib->db) > 0;
  } else {
    set_sql_error(error, lib->db, what);
  }
  sqlite3_finalize(st);
  g_free(key);
  return ok;
}

gboolean library_remove(Library *lib, const char *path, GError **error) {
  return one_row_update(lib, "DELETE FROM tracks WHERE path=?1", path, 0,
                        error, "remove");
}

gboolean library_set_missing(Library *lib, const char *path, gboolean missing,
                             GError **error) {
  return one_row_update(lib,
                        "UPDATE tracks SET missing=?2 WHERE path=?1", path,
                        missing ? 1 : 0, error, "set missing flag");
}

gboolean library_set_star(Library *lib, const char *path, gboolean star,
                          GError **error) {
  return one_row_update(lib,
                        "UPDATE tracks SET star=?2 WHERE path=?1", path,
                        star ? 1 : 0, error, "set star");
}

gboolean library_mark_played(Library *lib, const char *path, gint64 when_us,
                             GError **error) {
  return one_row_update(
      lib,
      "UPDATE tracks SET play_count=play_count+1, last_played=?2 "
      "WHERE path=?1",
      path, when_us, error, "mark played");
}

static const char *SELECT_ALL =
    "SELECT path, title, artist, album, album_artist, date, genre, trackno,"
    " discno, rg_gain_db, duration, mtime_us, size, missing, date_added,"
    " play_count, last_played, star FROM tracks";

static LibraryTrack *row_to_track(sqlite3_stmt *st) {
  LibraryTrack *t = g_new0(LibraryTrack, 1);
  t->path = g_strdup((const char *)sqlite3_column_text(st, 0));
  t->title = g_strdup((const char *)sqlite3_column_text(st, 1));
  t->artist = g_strdup((const char *)sqlite3_column_text(st, 2));
  t->album = g_strdup((const char *)sqlite3_column_text(st, 3));
  t->album_artist = g_strdup((const char *)sqlite3_column_text(st, 4));
  t->date = g_strdup((const char *)sqlite3_column_text(st, 5));
  t->genre = g_strdup((const char *)sqlite3_column_text(st, 6));
  t->track = sqlite3_column_int(st, 7);
  t->disc = sqlite3_column_int(st, 8);
  t->rg_gain_db = sqlite3_column_double(st, 9);
  t->duration = sqlite3_column_double(st, 10);
  t->mtime_us = sqlite3_column_int64(st, 11);
  t->size = sqlite3_column_int64(st, 12);
  t->missing = sqlite3_column_int(st, 13) != 0;
  t->date_added = sqlite3_column_int64(st, 14);
  t->play_count = sqlite3_column_int64(st, 15);
  t->last_played = sqlite3_column_int64(st, 16);
  t->star = sqlite3_column_int(st, 17) != 0;
  return t;
}

gboolean library_get(Library *lib, const char *path, LibraryTrack **out,
                     GError **error) {
  g_return_val_if_fail(lib != NULL && path != NULL && out != NULL, FALSE);
  *out = NULL;
  char *key = library_normalize_path(path);
  char *sql = g_strdup_printf("%s WHERE path=?1", SELECT_ALL);
  sqlite3_stmt *st = NULL;
  gboolean found = FALSE;
  if (sqlite3_prepare_v2(lib->db, sql, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "get");
  } else {
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
      *out = row_to_track(st);
      found = TRUE;
    }
    /* SQLITE_DONE: simply not in the store — not an error. */
  }
  if (st)
    sqlite3_finalize(st);
  g_free(sql);
  g_free(key);
  return found;
}

gint64 library_count(Library *lib, GError **error) {
  g_return_val_if_fail(lib != NULL, -1);
  sqlite3_stmt *st = NULL;
  gint64 n = -1;
  if (sqlite3_prepare_v2(lib->db, "SELECT count(*) FROM tracks", -1, &st,
                         NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "count");
  } else if (sqlite3_step(st) == SQLITE_ROW) {
    n = sqlite3_column_int64(st, 0);
  } else {
    set_sql_error(error, lib->db, "count");
  }
  if (st)
    sqlite3_finalize(st);
  return n;
}

/* GLOB escaping: GLOB's wildcards are * ? [ ]; a backslash is literal in
 * GLOB, so only those four need bracket-quoting. (LIKE would be wrong here:
 * it is case-insensitive for ASCII and paths are not.) */
static char *glob_escape(const char *s) {
  GString *g = g_string_sized_new(strlen(s) + 8);
  for (; *s; s++) {
    switch (*s) {
    case '[':
      g_string_append(g, "[[]");
      break;
    case ']':
      g_string_append(g, "[]]");
      break;
    case '*':
      g_string_append(g, "[*]");
      break;
    case '?':
      g_string_append(g, "[?]");
      break;
    default:
      g_string_append_c(g, *s);
    }
  }
  return g_string_free(g, FALSE);
}

/* "folder/*" with folder validated (absolute, non-empty) and trimmed of
 * trailing slashes; the root maps to "/*". NULL + GError when unusable. */
static char *prefix_pattern(const char *folder, GError **error) {
  if (!folder || folder[0] != '/') {
    g_set_error(error, cascara_library_error_quark(), CASCARA_LIBRARY_ERR_ARG,
                "folder '%s' is not an absolute path", folder ? folder : "");
    return NULL;
  }
  char *trimmed = g_strdup(folder);
  gsize len = strlen(trimmed);
  while (len > 1 && trimmed[len - 1] == '/')
    trimmed[--len] = '\0';
  char *pat;
  if (g_str_equal(trimmed, "/")) {
    pat = g_strdup("/*");
  } else {
    char *esc = glob_escape(trimmed);
    pat = g_strdup_printf("%s/*", esc);
    g_free(esc);
  }
  g_free(trimmed);
  return pat;
}

static GPtrArray *list_with_pattern(Library *lib, const char *pattern,
                                    GError **error) {
  char *sql = g_strdup_printf("%s WHERE path GLOB ?1 ORDER BY path",
                              SELECT_ALL);
  sqlite3_stmt *st = NULL;
  GPtrArray *arr = NULL;
  if (sqlite3_prepare_v2(lib->db, sql, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "list");
    g_free(sql);
    return NULL;
  }
  g_free(sql);
  sqlite3_bind_text(st, 1, pattern, -1, SQLITE_TRANSIENT);
  arr = g_ptr_array_new_with_free_func((GDestroyNotify)library_track_free);
  for (;;) {
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
      g_ptr_array_add(arr, row_to_track(st));
      continue;
    }
    if (rc == SQLITE_DONE)
      break;
    set_sql_error(error, lib->db, "list");
    g_ptr_array_free(arr, TRUE);
    sqlite3_finalize(st);
    return NULL;
  }
  sqlite3_finalize(st);
  return arr;
}

GPtrArray *library_list_all(Library *lib, GError **error) {
  g_return_val_if_fail(lib != NULL, NULL);
  char *sql = g_strdup_printf("%s ORDER BY path", SELECT_ALL);
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(lib->db, sql, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "list all");
    g_free(sql);
    return NULL;
  }
  g_free(sql);
  GPtrArray *arr =
      g_ptr_array_new_with_free_func((GDestroyNotify)library_track_free);
  for (;;) {
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
      g_ptr_array_add(arr, row_to_track(st));
      continue;
    }
    if (rc == SQLITE_DONE)
      break;
    set_sql_error(error, lib->db, "list all");
    g_ptr_array_free(arr, TRUE);
    sqlite3_finalize(st);
    return NULL;
  }
  sqlite3_finalize(st);
  return arr;
}

GPtrArray *library_list_starred(Library *lib, GError **error) {
  g_return_val_if_fail(lib != NULL, NULL);
  /* The favorites state's read side (RELEASE_GOALS 0.4.0 §3): every
   * starred path, sorted, as owned strings. */
  static const char sql[] = "SELECT path FROM tracks WHERE star=1 ORDER BY path";
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(lib->db, sql, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "list starred");
    return NULL;
  }
  GPtrArray *arr = g_ptr_array_new_with_free_func(g_free);
  for (;;) {
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
      const char *p = (const char *)sqlite3_column_text(st, 0);
      g_ptr_array_add(arr, g_strdup(p ? p : ""));
      continue;
    }
    if (rc == SQLITE_DONE)
      break;
    set_sql_error(error, lib->db, "list starred");
    g_ptr_array_free(arr, TRUE);
    sqlite3_finalize(st);
    return NULL;
  }
  sqlite3_finalize(st);
  return arr;
}

GPtrArray *library_list_prefix(Library *lib, const char *folder,
                               GError **error) {
  g_return_val_if_fail(lib != NULL, NULL);
  char *pat = prefix_pattern(folder, error);
  if (!pat)
    return NULL;
  GPtrArray *arr = list_with_pattern(lib, pat, error);
  g_free(pat);
  return arr;
}

/* ------------------------------------------------------------------ */
/* Incremental scan (0.4.0 §1 "Incremental scan & change detection")  */
/* ------------------------------------------------------------------ */

void library_scan_found_free(LibraryScanFound *f) {
  if (!f)
    return;
  g_free(f->path);
  g_free(f);
}

void library_scan_plan_free(LibraryScanPlan *p) {
  if (!p)
    return;
  /* NULL-tolerant: a worker may steal unflag/flag (setting them to NULL)
   * before freeing the rest of the plan. */
  if (p->index)
    g_ptr_array_free(p->index, TRUE); /* frees LibraryScanFound* */
  if (p->unflag)
    g_ptr_array_free(p->unflag, TRUE); /* frees char* */
  if (p->flag)
    g_ptr_array_free(p->flag, TRUE); /* frees char* */
  g_free(p);
}

void library_scan_rec_free(LibraryScanRec *r) {
  if (!r)
    return;
  g_free(r->path);
  /* LibraryMeta's strings are const char* (borrowed in library_upsert's
   * view) — in a rec they are owned g_strdup copies, hence the casts. */
  g_free((char *)r->meta.title);
  g_free((char *)r->meta.artist);
  g_free((char *)r->meta.album);
  g_free((char *)r->meta.album_artist);
  g_free((char *)r->meta.date);
  g_free((char *)r->meta.genre);
  g_free(r);
}

GHashTable *library_scan_snapshot(Library *lib, const char *folder,
                                  GError **error) {
  g_return_val_if_fail(lib != NULL, NULL);
  GPtrArray *tracks = library_list_prefix(lib, folder, error);
  if (!tracks)
    return NULL;
  GHashTable *h =
      g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  for (guint i = 0; i < tracks->len; i++) {
    LibraryTrack *t = tracks->pdata[i];
    LibraryScanEntry *e = g_new0(LibraryScanEntry, 1);
    e->mtime_us = t->mtime_us;
    e->size = t->size;
    e->missing = t->missing;
    g_hash_table_replace(h, g_strdup(t->path), e);
  }
  g_ptr_array_free(tracks, TRUE);
  return h;
}

/* Sorting the plan's arrays goes through libc qsort over the GPtrArray's
 * pdata buffer, NOT g_ptr_array_sort: the GLib 2.90 on the dev box hands
 * g_ptr_array_sort's comparator &pdata[i] (the slot address) instead of the
 * element value — verified empirically (a path-keyed comparator then sorts
 * by address, i.e. no-op) — while C's qsort semantics (comparator gets
 * pointers to elements; dereferencing a gpointer slot yields the element)
 * are stable everywhere. Do not "simplify" these back to g_ptr_array_sort. */
static gint cmp_found_path(gconstpointer a, gconstpointer b) {
  const LibraryScanFound *fa = *(LibraryScanFound *const *)a;
  const LibraryScanFound *fb = *(LibraryScanFound *const *)b;
  return g_strcmp0(fa->path, fb->path);
}

static gint cmp_cstr(gconstpointer a, gconstpointer b) {
  return g_strcmp0(*(char *const *)a, *(char *const *)b);
}

LibraryScanPlan *library_scan_plan(GHashTable *stored, GHashTable *found) {
  LibraryScanPlan *p = g_new0(LibraryScanPlan, 1);
  p->index =
      g_ptr_array_new_with_free_func((GDestroyNotify)library_scan_found_free);
  p->unflag = g_ptr_array_new_with_free_func(g_free);
  p->flag = g_ptr_array_new_with_free_func(g_free);

  /* A NULL found set means the disk side is unknown (the enumeration
   * failed): plan nothing rather than flag the whole store missing.
   * Callers must never turn an unreadable folder into mass deletions. */
  if (!found)
    return p;

  /* Disk side: every found file is new (not in the store), or its
   * fingerprint moved (re-read metadata; the upsert also clears a
   * missing flag), or it is unchanged and flagged (just unflag), or
   * unchanged and present (nothing). */
  GHashTableIter it;
  gpointer key, val;
  g_hash_table_iter_init(&it, found);
  while (g_hash_table_iter_next(&it, &key, &val)) {
    const LibraryScanEntry *fp = val;
    const LibraryScanEntry *st =
        stored ? g_hash_table_lookup(stored, key) : NULL;
    if (!st || st->mtime_us != fp->mtime_us || st->size != fp->size) {
      LibraryScanFound *f = g_new0(LibraryScanFound, 1);
      f->path = g_strdup(key);
      f->fp.mtime_us = fp->mtime_us;
      f->fp.size = fp->size;
      g_ptr_array_add(p->index, f);
    } else if (st->missing) {
      g_ptr_array_add(p->unflag, g_strdup(key));
    }
  }

  /* Store side: entries whose file is gone. Already-flagged ones stay
   * flagged silently; unflagged ones get flagged — never deleted (§1:
   * deletion stays a manual action). */
  if (stored) {
    g_hash_table_iter_init(&it, stored);
    while (g_hash_table_iter_next(&it, &key, &val)) {
      const LibraryScanEntry *st = val;
      if (st->missing)
        continue;
      if (g_hash_table_contains(found, key))
        continue;
      g_ptr_array_add(p->flag, g_strdup(key));
    }
  }

  /* Deterministic order: stable status messages and scan output. */
  if (p->index->len > 1)
    qsort(p->index->pdata, p->index->len, sizeof(gpointer), cmp_found_path);
  if (p->unflag->len > 1)
    qsort(p->unflag->pdata, p->unflag->len, sizeof(gpointer), cmp_cstr);
  if (p->flag->len > 1)
    qsort(p->flag->pdata, p->flag->len, sizeof(gpointer), cmp_cstr);
  return p;
}

gboolean library_apply_scan(Library *lib, GPtrArray *recs, GPtrArray *unflag,
                            GPtrArray *flag, GError **error) {
  g_return_val_if_fail(lib != NULL, FALSE);
  if (!exec_sql(lib, "BEGIN IMMEDIATE", "scan batch begin", error))
    return FALSE;

  gboolean ok = TRUE;
  if (recs) {
    for (guint i = 0; i < recs->len; i++) {
      LibraryScanRec *r = recs->pdata[i];
      if (!upsert_key(lib, r->path, &r->meta, error)) {
        ok = FALSE;
        break;
      }
    }
  }

  /* Flag updates: the paths arrive normalized, so unlike
   * library_set_missing() this skips the per-row realpath. A path
   * outside the store affects no row — a harmless no-op, not an error
   * (the scan may have raced an unregister). */
  static const char *const FLAG_SQL[2] = {
      "UPDATE tracks SET missing=0 WHERE path=?1",
      "UPDATE tracks SET missing=1 WHERE path=?1",
  };
  GPtrArray *const ARRAYS[2] = {unflag, flag};
  for (int j = 0; j < 2 && ok; j++) {
    GPtrArray *arr = ARRAYS[j];
    if (!arr)
      continue;
    for (guint i = 0; i < arr->len; i++) {
      sqlite3_stmt *st = NULL;
      if (sqlite3_prepare_v2(lib->db, FLAG_SQL[j], -1, &st, NULL) !=
          SQLITE_OK) {
        set_sql_error(error, lib->db, "scan flag update");
        ok = FALSE;
        break;
      }
      sqlite3_bind_text(st, 1, arr->pdata[i], -1, SQLITE_TRANSIENT);
      int rc = sqlite3_step(st);
      sqlite3_finalize(st);
      if (rc != SQLITE_DONE) {
        set_sql_error(error, lib->db, "scan flag update");
        ok = FALSE;
        break;
      }
    }
  }

  if (!ok || !exec_sql(lib, "COMMIT", "scan batch commit", error)) {
    /* Roll the whole batch back: the store keeps its previous contents
     * (§1 durability discipline — an aborted scan changes nothing). */
    exec_sql(lib, "ROLLBACK", "scan batch rollback", NULL);
    return FALSE;
  }
  return TRUE;
}

gint64 library_count_prefix(Library *lib, const char *folder,
                            GError **error) {
  g_return_val_if_fail(lib != NULL, -1);
  char *pat = prefix_pattern(folder, error);
  if (!pat)
    return -1;
  sqlite3_stmt *st = NULL;
  gint64 n = -1;
  if (sqlite3_prepare_v2(lib->db,
                         "SELECT count(*) FROM tracks WHERE path GLOB ?1",
                         -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "count prefix");
  } else {
    sqlite3_bind_text(st, 1, pat, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW)
      n = sqlite3_column_int64(st, 0);
    else
      set_sql_error(error, lib->db, "count prefix");
  }
  if (st)
    sqlite3_finalize(st);
  g_free(pat);
  return n;
}

static const char *const GROUPABLE[] = {"artist", "album", "album_artist",
                                        "genre",  "date",  NULL};

static gboolean groupable(const char *col) {
  for (int i = 0; GROUPABLE[i]; i++)
    if (g_strcmp0(col, GROUPABLE[i]) == 0)
      return TRUE;
  return FALSE;
}

GPtrArray *library_group_counts(Library *lib, const char *col_a,
                                const char *col_b, GError **error) {
  g_return_val_if_fail(lib != NULL, NULL);
  if (!groupable(col_a) || !groupable(col_b)) {
    g_set_error(error, cascara_library_error_quark(),
                CASCARA_LIBRARY_ERR_ARG,
                "cannot group by '%s' / '%s' (allowed: artist, album, "
                "album_artist, genre, date)",
                col_a ? col_a : "", col_b ? col_b : "");
    return NULL;
  }
  /* Both names come from the whitelist above, so interpolation is safe. */
  char *sql = g_strdup_printf(
      "SELECT %s, %s, COUNT(*) FROM tracks GROUP BY %s, %s ORDER BY %s, %s",
      col_a, col_b, col_a, col_b, col_a, col_b);
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(lib->db, sql, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "group counts");
    g_free(sql);
    return NULL;
  }
  g_free(sql);
  GPtrArray *arr =
      g_ptr_array_new_with_free_func((GDestroyNotify)library_group_count_free);
  for (;;) {
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
      LibraryGroupCount *g = g_new0(LibraryGroupCount, 1);
      g->key_a = g_strdup((const char *)sqlite3_column_text(st, 0));
      g->key_b = g_strdup((const char *)sqlite3_column_text(st, 1));
      g->count = sqlite3_column_int64(st, 2);
      g_ptr_array_add(arr, g);
      continue;
    }
    if (rc == SQLITE_DONE)
      break;
    set_sql_error(error, lib->db, "group counts");
    g_ptr_array_free(arr, TRUE);
    sqlite3_finalize(st);
    return NULL;
  }
  sqlite3_finalize(st);
  return arr;
}

/* ------------------------------------------------------------------ */
/* Folder registration (0.4.0 §1 "Folder registration")               */
/* ------------------------------------------------------------------ */

/* Validate + normalize a folder for registration and prefix operations:
 * absolute (the prefix_pattern rule), stored and compared in normalized
 * form so a folder chosen through a symlink matches the realpath'd track
 * keys under it. Caller frees; NULL + GError when unusable. */
static char *folder_key(const char *folder, GError **error) {
  if (!folder || folder[0] != '/') {
    g_set_error(error, cascara_library_error_quark(), CASCARA_LIBRARY_ERR_ARG,
                "folder '%s' is not an absolute path", folder ? folder : "");
    return NULL;
  }
  return library_normalize_path(folder);
}

gboolean library_register_folder(Library *lib, const char *folder,
                                 GError **error) {
  g_return_val_if_fail(lib != NULL, FALSE);
  char *key = folder_key(folder, error);
  if (!key)
    return FALSE;
  /* INSERT OR IGNORE shape: re-registering is a no-op success, and the
   * original date_added survives. */
  static const char *SQL =
      "INSERT INTO folders (path, date_added) VALUES (?1, ?2)"
      " ON CONFLICT(path) DO NOTHING";
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(lib->db, SQL, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "register folder");
    g_free(key);
    return FALSE;
  }
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, g_get_real_time());
  gboolean ok = sqlite3_step(st) == SQLITE_DONE;
  if (!ok)
    set_sql_error(error, lib->db, "register folder");
  sqlite3_finalize(st);
  g_free(key);
  return ok;
}

gboolean library_unregister_folder(Library *lib, const char *folder,
                                   GError **error) {
  g_return_val_if_fail(lib != NULL, FALSE);
  char *key = folder_key(folder, error);
  if (!key)
    return FALSE;
  /* Registered? If not, there is nothing to undo — the same "FALSE, no
   * error" semantics library_remove has for a path outside the store.
   * (Tracks can exist under an unregistered folder — everything added is
   * indexed — and they stay: unregister only acts on registrations.) */
  sqlite3_stmt *st = NULL;
  gboolean registered = FALSE;
  if (sqlite3_prepare_v2(lib->db, "SELECT 1 FROM folders WHERE path=?1", -1,
                         &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "unregister folder lookup");
    g_free(key);
    return FALSE;
  }
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  if (sqlite3_step(st) == SQLITE_ROW)
    registered = TRUE;
  sqlite3_finalize(st);
  if (!registered) {
    g_free(key);
    return FALSE;
  }
  /* One transaction: the folder row and every track under it disappear
   * together — a crash mid-way leaves either both or neither (the
   * failure-injection discipline of §1 "Track index store"). Playlists
   * live in other files and are never touched here: a playlist keeps its
   * rows and stays playable after its folder is unregistered, by design. */
  char *pattern = prefix_pattern(key, error);
  if (!pattern) {
    g_free(key);
    return FALSE;
  }
  gboolean ok = exec_sql(lib, "BEGIN IMMEDIATE", "unregister begin", error);
  if (ok) {
    sqlite3_stmt *del = NULL;
    if (sqlite3_prepare_v2(lib->db,
                           "DELETE FROM tracks WHERE path GLOB ?1", -1, &del,
                           NULL) != SQLITE_OK) {
      set_sql_error(error, lib->db, "unregister tracks");
      ok = FALSE;
    } else {
      sqlite3_bind_text(del, 1, pattern, -1, SQLITE_TRANSIENT);
      if (sqlite3_step(del) != SQLITE_DONE) {
        set_sql_error(error, lib->db, "unregister tracks");
        ok = FALSE;
      }
      sqlite3_finalize(del);
    }
    if (ok) {
      if (sqlite3_prepare_v2(lib->db, "DELETE FROM folders WHERE path=?1", -1,
                             &del, NULL) != SQLITE_OK) {
        set_sql_error(error, lib->db, "unregister folder");
        ok = FALSE;
      } else {
        sqlite3_bind_text(del, 1, key, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(del) != SQLITE_DONE) {
          set_sql_error(error, lib->db, "unregister folder");
          ok = FALSE;
        }
        sqlite3_finalize(del);
      }
    }
    exec_sql(lib, ok ? "COMMIT" : "ROLLBACK", "unregister end", NULL);
  }
  g_free(pattern);
  g_free(key);
  return ok;
}

GPtrArray *library_list_folders(Library *lib, GError **error) {
  g_return_val_if_fail(lib != NULL, NULL);
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(lib->db,
                         "SELECT path FROM folders ORDER BY path", -1, &st,
                         NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "list folders");
    return NULL;
  }
  GPtrArray *arr = g_ptr_array_new_with_free_func(g_free);
  for (;;) {
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
      const char *p = (const char *)sqlite3_column_text(st, 0);
      g_ptr_array_add(arr, g_strdup(p ? p : ""));
      continue;
    }
    if (rc == SQLITE_DONE)
      break;
    set_sql_error(error, lib->db, "list folders");
    g_ptr_array_free(arr, TRUE);
    sqlite3_finalize(st);
    return NULL;
  }
  sqlite3_finalize(st);
  return arr;
}

/* ------------------------------------------------------------------ */
/* The Library manager (0.4.0 §2 "Library manager")                    */
/* ------------------------------------------------------------------ */

const char *library_path(Library *lib) {
  g_return_val_if_fail(lib != NULL, NULL);
  return lib->path ? lib->path : NULL;
}

gboolean library_stats(Library *lib, LibraryStats *out, GError **error) {
  g_return_val_if_fail(lib != NULL, FALSE);
  if (out)
    memset(out, 0, sizeof *out);
  /* The duration sum skips unknowns (-1) rather than counting them: the
   * manager shows a total, and a total that goes negative for untagged
   * rips would be a lie. SUM over an empty table is NULL — COALESCE
   * keeps the out fields at 0. */
  static const char *SQL =
      "SELECT COUNT(*),"
      " COALESCE(SUM(CASE WHEN duration >= 0 THEN duration END), 0),"
      " COALESCE(SUM(missing), 0)"
      " FROM tracks";
  sqlite3_stmt *st = NULL;
  gboolean ok = FALSE;
  if (sqlite3_prepare_v2(lib->db, SQL, -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "library stats");
  } else if (sqlite3_step(st) == SQLITE_ROW) {
    if (out) {
      out->count = sqlite3_column_int64(st, 0);
      out->duration = sqlite3_column_double(st, 1);
      out->missing = sqlite3_column_int64(st, 2);
    }
    ok = TRUE;
  } else {
    set_sql_error(error, lib->db, "library stats");
  }
  if (st)
    sqlite3_finalize(st);
  return ok;
}

gint64 library_remove_missing(Library *lib, GError **error) {
  g_return_val_if_fail(lib != NULL, -1);
  sqlite3_stmt *st = NULL;
  gint64 n = -1;
  if (sqlite3_prepare_v2(lib->db, "DELETE FROM tracks WHERE missing=1", -1,
                         &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "remove missing");
  } else if (sqlite3_step(st) == SQLITE_DONE) {
    /* changes() after the step: the exact number of purged rows, which
     * the DoD checks against the fixture's flagged set. */
    n = sqlite3_changes64(lib->db);
  } else {
    set_sql_error(error, lib->db, "remove missing");
  }
  if (st)
    sqlite3_finalize(st);
  return n;
}

gboolean library_note_scan(Library *lib, const char *folder, gint64 when_us,
                           GError **error) {
  g_return_val_if_fail(lib != NULL, FALSE);
  char *key = folder_key(folder, error);
  if (!key)
    return FALSE;
  sqlite3_stmt *st = NULL;
  gboolean ok = FALSE;
  if (sqlite3_prepare_v2(lib->db,
                         "UPDATE folders SET last_scan=?2 WHERE path=?1", -1,
                         &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "note scan");
  } else {
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, when_us);
    ok = sqlite3_step(st) == SQLITE_DONE;
    if (!ok)
      set_sql_error(error, lib->db, "note scan");
    /* Unregistered folder: no row to stamp — the same "FALSE, no error"
     * semantics library_unregister_folder has for an unknown folder. */
    if (ok && sqlite3_changes64(lib->db) == 0) {
      ok = FALSE;
      g_clear_error(error);
    }
  }
  if (st)
    sqlite3_finalize(st);
  g_free(key);
  return ok;
}

gint64 library_last_scan(Library *lib, const char *folder, GError **error) {
  g_return_val_if_fail(lib != NULL, -1);
  char *key = folder_key(folder, error);
  if (!key)
    return -1;
  sqlite3_stmt *st = NULL;
  gint64 when = -1;
  if (sqlite3_prepare_v2(lib->db, "SELECT last_scan FROM folders WHERE path=?1",
                         -1, &st, NULL) != SQLITE_OK) {
    set_sql_error(error, lib->db, "last scan");
  } else {
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW)
      when = sqlite3_column_int64(st, 0);
    else if (rc == SQLITE_DONE)
      when = 0; /* not registered: reads as "never scanned" */
    else
      set_sql_error(error, lib->db, "last scan");
  }
  if (st)
    sqlite3_finalize(st);
  g_free(key);
  return when;
}
