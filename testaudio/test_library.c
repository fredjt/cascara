/* Library store tests (RELEASE_GOALS 0.4.0 §1 "Track index store"). Plain
 * C, no framework: same style as the favorites and m3u suites; run via
 * CTest from the source directory (see CMakeLists.txt). The --bench mode
 * (separate CTest entry) inserts and queries 10k entries and prints the
 * timings the 0.4.0 DoD asks to have measured and documented. */
#include "src/library.h"

#include <assert.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h> /* stat: the scan fingerprint (0.4.0 §1) */
#include <sys/wait.h>
#include <unistd.h>

/* ---- scratch helpers -------------------------------------------------- */

/* A fresh per-run directory: mkdtemp means a crashed previous run can never
 * poison this one (the house "unlink first" rule, for directories).
 * mkdtemp rewrites the template in place and returns that same pointer, so
 * the success path hands the caller the buffer it allocated — freeing it
 * here would leave the result dangling. */
static char *scratch(const char *tag) {
  char *tpl = g_strdup_printf("/tmp/cascara-lib-%s-XXXXXX", tag);
  char *dir = mkdtemp(tpl);
  if (!dir)
    g_free(tpl); /* failure: we still own the template */
  assert(dir != NULL);
  return dir;
}

static void rm_rf(const char *path) {
  if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
    GDir *d = g_dir_open(path, 0, NULL);
    if (d) {
      const char *n;
      while ((n = g_dir_read_name(d)) != NULL) {
        char *child = g_build_filename(path, n, NULL);
        rm_rf(child);
        g_free(child);
      }
      g_dir_close(d);
    }
    rmdir(path);
  } else if (g_file_test(path, G_FILE_TEST_EXISTS)) {
    unlink(path);
  }
}

static void write_file(const char *path, const char *contents) {
  assert(g_file_set_contents(path, contents, -1, NULL));
}

static LibraryMeta meta_sample(void) {
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  m.title = "晞é ☃ snowman";
  m.artist = "Æther";
  m.album = "Album 23";
  m.album_artist = "Various Artists";
  m.date = "2026-11-30";
  m.genre = "Électro";
  m.track = 7;
  m.disc = 2;
  m.rg_gain_db = -6.25; /* exactly representable: compare without slack */
  m.duration = 245.5;
  m.mtime_us = 1764500000123456LL;
  m.size = 12345678;
  return m;
}

/* ---- tests ------------------------------------------------------------- */

static void test_default_path(void) {
  g_setenv("XDG_DATA_HOME", "/tmp/cascara-lib-xdg", TRUE);
  char *p = library_default_path();
  assert(g_strcmp0(p, "/tmp/cascara-lib-xdg/cascara/library.db") == 0);
  g_free(p);
  g_unsetenv("XDG_DATA_HOME");
  p = library_default_path();
  assert(g_str_has_suffix(p, "/cascara/library.db"));
  assert(g_str_has_prefix(p, g_get_user_data_dir()));
  g_free(p);
  printf("default path ok\n");
}

static void test_open_creates(void) {
  char *dir = scratch("open");
  char *db = g_build_filename(dir, "deep", "nested", "store.db", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib != NULL);
  assert(err == NULL);
  assert(g_file_test(db, G_FILE_TEST_EXISTS));
  gint64 n = library_count(lib, &err);
  assert(n == 0);
  library_close(lib);
  /* Reopening an existing store is a no-op schema-wise. */
  lib = library_open(db, &err);
  assert(lib != NULL);
  assert(library_count(lib, &err) == 0);
  library_close(lib);
  g_free(db);
  rm_rf(dir);
  g_free(dir);
  printf("open creates ok\n");
}

static void test_roundtrip(void) {
  char *dir = scratch("roundtrip");
  char *canon = library_normalize_path(dir);
  char *path = g_build_filename(canon, "track one.flac", NULL);
  char *db = g_build_filename(canon, "library.db", NULL);
  LibraryMeta m = meta_sample();
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  assert(library_upsert(lib, path, &m, &err));
  library_close(lib);

  /* Every field survives close + reopen, byte for byte. */
  lib = library_open(db, &err);
  assert(lib);
  LibraryTrack *t = NULL;
  assert(library_get(lib, path, &t, &err));
  assert(g_strcmp0(t->path, path) == 0);
  assert(g_strcmp0(t->title, m.title) == 0);
  assert(g_strcmp0(t->artist, m.artist) == 0);
  assert(g_strcmp0(t->album, m.album) == 0);
  assert(g_strcmp0(t->album_artist, m.album_artist) == 0);
  assert(g_strcmp0(t->date, m.date) == 0);
  assert(g_strcmp0(t->genre, m.genre) == 0);
  assert(t->track == 7 && t->disc == 2);
  assert(t->rg_gain_db == -6.25);
  assert(t->duration == 245.5);
  assert(t->mtime_us == 1764500000123456LL);
  assert(t->size == 12345678);
  assert(!t->missing && !t->star);
  assert(t->play_count == 0 && t->last_played == 0);
  assert(t->date_added > 0);
  library_track_free(t);

  /* NULL text fields land as "" (Track semantics), not NULL. */
  LibraryMeta empty;
  memset(&empty, 0, sizeof empty);
  char *path2 = g_build_filename(canon, "empty.mp3", NULL);
  assert(library_upsert(lib, path2, &empty, &err));
  LibraryTrack *t2 = NULL;
  assert(library_get(lib, path2, &t2, &err));
  assert(g_strcmp0(t2->title, "") == 0);
  assert(g_strcmp0(t2->artist, "") == 0);
  assert(g_strcmp0(t2->album, "") == 0);
  assert(t2->duration == 0);
  library_track_free(t2);

  library_close(lib);
  g_free(path2);
  g_free(path);
  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("roundtrip ok\n");
}

static void test_state_preserved(void) {
  char *dir = scratch("state");
  char *canon = library_normalize_path(dir);
  char *path = g_build_filename(canon, "t.mp3", NULL);
  char *db = g_build_filename(canon, "library.db", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);

  LibraryMeta m = meta_sample();
  m.title = "old title";
  m.mtime_us = 100;
  m.size = 200;
  assert(library_upsert(lib, path, &m, &err));
  gint64 when1 = g_get_real_time() - 5000;
  gint64 when2 = g_get_real_time() - 1000;
  assert(library_mark_played(lib, path, when1, &err));
  assert(library_mark_played(lib, path, when2, &err));
  assert(library_set_star(lib, path, TRUE, &err));
  assert(library_set_missing(lib, path, TRUE, &err));
  LibraryTrack *t0 = NULL;
  assert(library_get(lib, path, &t0, &err));
  gint64 date_added = t0->date_added;
  library_track_free(t0);

  /* Re-upsert after an external tag edit + file change: metadata and
   * fingerprint refresh, the missing flag clears (the file is here now),
   * and every state column survives untouched. */
  m.title = "new title";
  m.mtime_us = 300;
  m.size = 400;
  assert(library_upsert(lib, path, &m, &err));
  LibraryTrack *t = NULL;
  assert(library_get(lib, path, &t, &err));
  assert(g_strcmp0(t->title, "new title") == 0);
  assert(t->mtime_us == 300 && t->size == 400);
  assert(!t->missing);
  assert(t->star);
  assert(t->play_count == 2);
  assert(t->last_played == when2);
  assert(t->date_added == date_added);
  library_track_free(t);

  library_close(lib);
  g_free(path);
  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("state preserved ok\n");
}

static void test_remove_and_flags(void) {
  char *dir = scratch("remove");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *path = g_build_filename(canon, "gone.wav", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  assert(library_upsert(lib, path, &m, &err));
  assert(library_remove(lib, path, &err) == TRUE);
  LibraryTrack *t = NULL;
  assert(library_get(lib, path, &t, &err) == FALSE);
  assert(t == NULL);
  /* Removing (or flagging) a path outside the store: not an error. */
  assert(library_remove(lib, path, &err) == FALSE);
  assert(err == NULL);
  assert(library_set_missing(lib, path, TRUE, &err) == FALSE);
  assert(library_mark_played(lib, path, 1, &err) == FALSE);
  assert(library_set_star(lib, path, TRUE, &err) == FALSE);
  assert(library_count(lib, &err) == 0);
  library_close(lib);
  g_free(path);
  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("remove and flags ok\n");
}

static void test_list_prefix(void) {
  char *dir = scratch("prefix");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  /* A folder tree plus a sibling whose name merely starts the same way —
   * the prefix boundary — and a directory with glob metacharacters. */
  const char *subs[] = {"Folder/x.mp3",   "Folder/sub/y.mp3",
                        "Folder2/z.mp3",  "[weird]*name/w.mp3"};
  for (guint i = 0; i < G_N_ELEMENTS(subs); i++) {
    char *p = g_build_filename(canon, subs[i], NULL);
    char *d = g_path_get_dirname(p);
    assert(g_mkdir_with_parents(d, 0755) == 0);
    write_file(p, "x");
    assert(library_upsert(lib, p, &m, &err));
    g_free(d);
    g_free(p);
  }
  assert(library_count(lib, &err) == 4);

  char *folder = g_build_filename(canon, "Folder", NULL);
  char *folder2 = g_build_filename(canon, "Folder2", NULL);
  char *weird = g_build_filename(canon, "[weird]*name", NULL);
  GPtrArray *a = library_list_prefix(lib, folder, &err);
  assert(a && a->len == 2); /* x.mp3 + sub/y.mp3, not Folder2 */
  /* A trailing slash on the folder is trimmed, not doubled. */
  char *folder_slash = g_strconcat(folder, "/", NULL);
  GPtrArray *b = library_list_prefix(lib, folder_slash, &err);
  assert(b && b->len == a->len);
  for (guint i = 0; i < a->len; i++) {
    LibraryTrack *ta = g_ptr_array_index(a, i);
    LibraryTrack *tb = g_ptr_array_index(b, i);
    assert(g_strcmp0(ta->path, tb->path) == 0);
  }
  g_ptr_array_free(b, TRUE);
  g_free(folder_slash);
  g_ptr_array_free(a, TRUE);
  a = library_list_prefix(lib, folder2, &err);
  assert(a && a->len == 1);
  g_ptr_array_free(a, TRUE);
  /* Glob metacharacters in the folder name match literally. */
  a = library_list_prefix(lib, weird, &err);
  assert(a && a->len == 1);
  g_ptr_array_free(a, TRUE);
  /* A near-miss prefix matches nothing (boundary: '/Folder' vs '/Fold'). */
  char *near = g_strconcat(folder, NULL);
  near[strlen(folder) - 1] = '\0'; /* '/…/Fold' */
  assert(library_count_prefix(lib, near, &err) == 0);
  g_free(near);
  /* The whole scratch tree. */
  assert(library_count_prefix(lib, canon, &err) == 4);
  GPtrArray *tmp = library_list_all(lib, &err);
  assert(tmp && tmp->len == 4);
  g_ptr_array_free(tmp, TRUE);
  /* Relative or empty folders are refused, not silently wrong. */
  assert(library_list_prefix(lib, "relative/dir", &err) == NULL);
  assert(err);
  g_clear_error(&err);
  err = NULL;
  GPtrArray *whole = library_list_prefix(lib, canon, &err);
  assert(whole && whole->len == 4);
  g_ptr_array_free(whole, TRUE);
  library_close(lib);
  g_free(folder);
  g_free(folder2);
  g_free(weird);
  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("list prefix ok\n");
}

static void test_list_starred(void) {
  /* The favorites state's read side (0.4.0 §3): sorted starred paths,
   * empty-when-none, and un-star removes from the list. */
  char *dir = scratch("starred");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  LibraryMeta m = meta_sample();
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  char *paths[5];
  for (int i = 0; i < 5; i++) {
    paths[i] = g_strdup_printf("%s/t%d.flac", canon, i);
    assert(library_upsert(lib, paths[i], &m, &err));
  }
  g_clear_error(&err);

  /* Nothing starred: an empty array, never NULL. */
  GPtrArray *st = library_list_starred(lib, &err);
  assert(st && st->len == 0);
  g_ptr_array_free(st, TRUE);

  /* Star t3 then t0 (out of order): the list comes back sorted. */
  assert(library_set_star(lib, paths[3], TRUE, &err));
  assert(library_set_star(lib, paths[0], TRUE, &err));
  g_clear_error(&err);
  st = library_list_starred(lib, &err);
  assert(st && st->len == 2);
  assert(g_strcmp0(st->pdata[0], paths[0]) == 0);
  assert(g_strcmp0(st->pdata[1], paths[3]) == 0);
  g_ptr_array_free(st, TRUE);

  /* Un-star: the path leaves the list. */
  assert(library_set_star(lib, paths[0], FALSE, &err));
  g_clear_error(&err);
  st = library_list_starred(lib, &err);
  assert(st && st->len == 1);
  assert(g_strcmp0(st->pdata[0], paths[3]) == 0);
  g_ptr_array_free(st, TRUE);

  library_close(lib);
  for (int i = 0; i < 5; i++)
    g_free(paths[i]);
  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("list starred ok\n");
}

static void test_group_counts(void) {
  char *dir = scratch("group");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  struct { const char *artist, *album, *genre; } rows[] = {
      {"A", "X", "rock"}, {"A", "X", "rock"}, {"B", "Y", "jazz"},
  };
  for (guint i = 0; i < G_N_ELEMENTS(rows); i++) {
    char *p = g_strdup_printf("%s/t%u.mp3", canon, i);
    LibraryMeta m;
    memset(&m, 0, sizeof m);
    m.artist = rows[i].artist;
    m.album = rows[i].album;
    m.genre = rows[i].genre;
    assert(library_upsert(lib, p, &m, &err));
    g_free(p);
  }
  GPtrArray *g = library_group_counts(lib, "artist", "album", &err);
  assert(g && g->len == 2);
  LibraryGroupCount *g0 = g_ptr_array_index(g, 0);
  LibraryGroupCount *g1 = g_ptr_array_index(g, 1);
  assert(g_strcmp0(g0->key_a, "A") == 0 && g_strcmp0(g0->key_b, "X") == 0);
  assert(g0->count == 2);
  assert(g_strcmp0(g1->key_a, "B") == 0 && g_strcmp0(g1->key_b, "Y") == 0);
  assert(g1->count == 1);
  g_ptr_array_free(g, TRUE);
  /* The whitelist refuses anything else — column names are interpolated. */
  assert(library_group_counts(lib, "path", "artist", &err) == NULL);
  assert(err);
  g_clear_error(&err);
  assert(library_group_counts(lib, "nonexistent", "artist", &err) == NULL);
  assert(err);
  g_clear_error(&err);
  library_close(lib);
  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("group counts ok\n");
}

static void test_normalize_and_symlinks(void) {
  char *dir = scratch("normalize");
  char *canon = library_normalize_path(dir);
  char *sub = g_build_filename(canon, "norm", NULL);
  assert(g_mkdir_with_parents(sub, 0755) == 0);
  char *f = g_build_filename(sub, "f.mp3", NULL);
  write_file(f, "x");
  char *db = g_build_filename(canon, "library.db", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);

  /* Dot-segments collapse to one canonical key (norm/../norm/./ f.mp3 —
   * note the .. must stay *inside* the scratch dir, or it would resolve
   * above canon to a path that does not exist). */
  char *messy = g_strdup_printf("%s/norm/../norm/./f.mp3", canon);
  char *norm = library_normalize_path(messy);
  assert(g_strcmp0(norm, f) == 0);
  g_free(messy);
  g_free(norm);

  /* A symlink upserts under its target's key: one file, one entry. */
  char *link = g_build_filename(sub, "link.mp3", NULL);
  assert(symlink(f, link) == 0);
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  m.title = "via link";
  assert(library_upsert(lib, link, &m, &err));
  LibraryTrack *t = NULL;
  assert(library_get(lib, f, &t, &err));
  assert(g_strcmp0(t->title, "via link") == 0);
  library_track_free(t);
  assert(library_get(lib, link, &t, &err));
  assert(g_strcmp0(t->path, f) == 0); /* stored under the canonical key */
  library_track_free(t);
  assert(library_count(lib, &err) == 1);

  library_close(lib);
  g_free(link);
  g_free(f);
  g_free(sub);
  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("normalize and symlinks ok\n");
}

static void test_corrupt_refused(void) {
  char *dir = scratch("corrupt");
  char *canon = library_normalize_path(dir);
  GError *err = NULL;

  /* Garbage where a database should be: a clean refusal, never a crash
   * and never a silent reset (the §2 manager reports and rebuilds). */
  char *bad = g_build_filename(canon, "garbage.db", NULL);
  write_file(bad, "this is definitely not a sqlite database\n\0\1\2");
  Library *lib = library_open(bad, &err);
  assert(lib == NULL);
  assert(err != NULL);
  g_clear_error(&err);
  err = NULL;

  /* A truncated-to-zeros header: same clean refusal. */
  char *zeros = g_build_filename(canon, "zeros.db", NULL);
  char *blob = g_malloc0(512);
  assert(g_file_set_contents(zeros, blob, 512, NULL));
  g_free(blob);
  lib = library_open(zeros, &err);
  assert(lib == NULL);
  assert(err != NULL);
  g_clear_error(&err);

  g_free(zeros);
  g_free(bad);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("corrupt refused ok\n");
}

static void test_future_version_refused(void) {
  char *dir = scratch("future");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  char *a = g_build_filename(canon, "a.mp3", NULL);
  assert(library_upsert(lib, a, &m, &err));
  g_free(a);
  library_close(lib);

  /* Stamp a schema version from "the future" and confirm the store is
   * refused rather than touched. */
  sqlite3 *raw = NULL;
  assert(sqlite3_open(db, &raw) == SQLITE_OK);
  assert(sqlite3_exec(raw, "PRAGMA user_version=99", NULL, NULL, NULL) ==
         SQLITE_OK);
  sqlite3_close(raw);
  lib = library_open(db, &err);
  assert(lib == NULL);
  assert(err != NULL);
  g_clear_error(&err);

  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("future version refused ok\n");
}

static gboolean integrity_ok(const char *db) {
  sqlite3 *raw = NULL;
  if (sqlite3_open(db, &raw) != SQLITE_OK)
    return FALSE;
  sqlite3_stmt *st = NULL;
  gboolean ok = FALSE;
  if (sqlite3_prepare_v2(raw, "PRAGMA integrity_check", -1, &st, NULL) ==
      SQLITE_OK) {
    ok = sqlite3_step(st) == SQLITE_ROW &&
         g_strcmp0((const char *)sqlite3_column_text(st, 0), "ok") == 0;
    sqlite3_finalize(st);
  }
  sqlite3_close(raw);
  return ok;
}

static void test_kill_mid_transaction(void) {
  char *dir = scratch("killtxn");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *seeded = g_build_filename(canon, "seeded.mp3", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  m.title = "committed before the kill";
  assert(library_upsert(lib, seeded, &m, &err));
  library_close(lib);

  /* A writer that dies (SIGKILL-style, via _exit) inside an open
   * transaction: the uncommitted row must never be visible, and the
   * previously committed store must be intact after recovery. */
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    sqlite3 *raw = NULL;
    if (sqlite3_open(db, &raw) == SQLITE_OK) {
      sqlite3_exec(raw, "BEGIN IMMEDIATE", NULL, NULL, NULL);
      sqlite3_exec(
          raw,
          "INSERT INTO tracks (path, title) VALUES ('/ghost-track', 'ghost')",
          NULL, NULL, NULL);
      /* No commit — die mid-write, like the 0.3.0 failure injection. */
    }
    _exit(137);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);

  lib = library_open(db, &err);
  assert(lib != NULL); /* recovery, not refusal */
  assert(err == NULL);
  LibraryTrack *t = NULL;
  assert(library_get(lib, seeded, &t, &err));
  assert(g_strcmp0(t->title, "committed before the kill") == 0);
  library_track_free(t);
  assert(library_get(lib, "/ghost-track", &t, &err) == FALSE);
  assert(library_count(lib, &err) == 1);
  library_close(lib);
  assert(integrity_ok(db));

  g_free(seeded);
  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("kill mid-transaction ok\n");
}

static void test_kill_between_writes(void) {
  char *dir = scratch("killbatch");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  GError *err = NULL;
  LibraryMeta m;
  memset(&m, 0, sizeof m);

  /* The previous store: five committed entries. */
  Library *lib = library_open(db, &err);
  assert(lib);
  for (int i = 0; i < 5; i++) {
    char *p = g_strdup_printf("%s/old%d.mp3", canon, i);
    m.title = "old";
    assert(library_upsert(lib, p, &m, &err));
    g_free(p);
  }
  library_close(lib);

  /* A batch saver (the §2 scan pattern) killed halfway through: every
   * completed upsert is durable, the rest never happened, and the five
   * pre-existing entries are untouched. */
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    GError *cerr = NULL;
    Library *clib = library_open(db, &cerr);
    if (clib) {
      for (int i = 0; i < 50; i++) {
        char *p = g_strdup_printf("%s/batch%d.mp3", canon, i);
        LibraryMeta bm = m;
        char *bt = g_strdup_printf("batch-%d", i);
        bm.title = bt;
        library_upsert(clib, p, &bm, &cerr);
        g_free(bt);
        g_free(p);
        if (i == 24)
          _exit(137); /* killed mid-save, after 25 committed upserts */
      }
      _exit(0);
    }
    _exit(1);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);

  lib = library_open(db, &err);
  assert(lib != NULL);
  assert(library_count(lib, &err) == 30); /* 5 old + batch-0..24 */
  for (int i = 0; i < 5; i++) {
    char *p = g_strdup_printf("%s/old%d.mp3", canon, i);
    LibraryTrack *t = NULL;
    assert(library_get(lib, p, &t, &err));
    assert(g_strcmp0(t->title, "old") == 0);
    library_track_free(t);
    g_free(p);
  }
  for (int i = 0; i < 25; i++) {
    char *p = g_strdup_printf("%s/batch%d.mp3", canon, i);
    char *want = g_strdup_printf("batch-%d", i);
    LibraryTrack *t = NULL;
    assert(library_get(lib, p, &t, &err)); /* complete, not half-written */
    assert(g_strcmp0(t->title, want) == 0);
    library_track_free(t);
    g_free(want);
    g_free(p);
  }
  char *p = g_strdup_printf("%s/batch25.mp3", canon);
  LibraryTrack *t = NULL;
  assert(library_get(lib, p, &t, &err) == FALSE);
  g_free(p);
  library_close(lib);
  assert(integrity_ok(db));

  g_free(db);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("kill between writes ok\n");
}

/* ---- benchmark (CTest entry `library_bench`) ---------------------------- */

static int bench(void) {
  const int N = 10000;
  char *dir = scratch("bench");
  char *canon = library_normalize_path(dir);
  char *tdir = g_build_filename(canon, "tracks", NULL);
  assert(g_mkdir_with_parents(tdir, 0755) == 0);
  char *db = g_build_filename(canon, "library.db", NULL);

  /* Real files, so the upsert path exercises realpath like a scan does. */
  for (int i = 0; i < N; i++) {
    char *p = g_strdup_printf("%s/t%05d.mp3", tdir, i);
    int fd = open(p, O_CREAT | O_WRONLY, 0644);
    assert(fd >= 0);
    close(fd);
    g_free(p);
  }

  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  GTimer *timer = g_timer_new();
  g_timer_start(timer);
  for (int i = 0; i < N; i++) {
    char *p = g_strdup_printf("%s/t%05d.mp3", tdir, i);
    /* LibraryMeta's text fields are borrowed const char*; keep the owned
     * strings in locals so the frees below stay qualifier-clean. */
    char *title = g_strdup_printf("Track %d ☃", i);
    char *artist = g_strdup_printf("Artist %d", i % 50);
    char *album = g_strdup_printf("Album %d", i % 37);
    LibraryMeta m;
    memset(&m, 0, sizeof m);
    m.title = title;
    m.artist = artist;
    m.album = album;
    m.duration = 180.0 + i;
    m.mtime_us = 1764500000000000LL + i;
    m.size = 1000000 + i;
    assert(library_upsert(lib, p, &m, &err));
    g_free(title);
    g_free(artist);
    g_free(album);
    g_free(p);
  }
  g_timer_stop(timer);
  double ins_s = g_timer_elapsed(timer, NULL);

  GPtrArray *all = library_list_all(lib, &err);
  assert(all && (int)all->len == N);
  g_timer_start(timer);
  g_ptr_array_free(all, TRUE);
  all = library_list_all(lib, &err);
  g_timer_stop(timer);
  double list_s = g_timer_elapsed(timer, NULL);
  assert(all && (int)all->len == N);
  g_ptr_array_free(all, TRUE);

  g_timer_start(timer);
  for (int i = 0; i < 1000; i++) {
    char *p = g_strdup_printf("%s/t%05d.mp3", tdir, (i * 7) % N);
    LibraryTrack *t = NULL;
    assert(library_get(lib, p, &t, &err));
    library_track_free(t);
    g_free(p);
  }
  g_timer_stop(timer);
  double get_s = g_timer_elapsed(timer, NULL);

  g_timer_start(timer);
  GPtrArray *g = library_group_counts(lib, "artist", "album", &err);
  g_timer_stop(timer);
  double group_s = g_timer_elapsed(timer, NULL);
  assert(g != NULL && g->len > 0);
  g_ptr_array_free(g, TRUE);

  gdouble total_s = library_count(lib, &err) == N ? 0 : -1;
  assert(total_s == 0);

  printf("BENCH %d upserts: %.0f ms (%.0f/s)\n", N, ins_s * 1e3,
         N / ins_s);
  printf("BENCH list_all %d rows: %.1f ms\n", N, list_s * 1e3);
  printf("BENCH 1000 gets: %.1f ms\n", get_s * 1e3);
  printf("BENCH group_counts(artist, album): %.1f ms\n", group_s * 1e3);

  g_timer_destroy(timer);
  library_close(lib);
  g_free(db);
  g_free(tdir);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  return 0;
}

/* ---- folder registration (RELEASE_GOALS 0.4.0 §1) -------------------- */

static void test_folders(void) {
  char *dir = scratch("folders");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *fa = g_build_filename(canon, "a", NULL);
  char *fb = g_build_filename(canon, "b", NULL);
  assert(g_mkdir_with_parents(fa, 0755) == 0);
  assert(g_mkdir_with_parents(fb, 0755) == 0);

  Library *lib = library_open(db, NULL);
  assert(lib);
  /* Register both, then re-register 'a' and its trailing-slash spelling:
   * normalization folds them onto one key, so the list stays at two. */
  assert(library_register_folder(lib, fa, NULL));
  assert(library_register_folder(lib, fb, NULL));
  assert(library_register_folder(lib, fa, NULL));
  char *fa_slash = g_strdup_printf("%s/", fa);
  assert(library_register_folder(lib, fa_slash, NULL));
  g_free(fa_slash);
  /* A relative path is refused with a GError and changes nothing. */
  GError *err = NULL;
  assert(!library_register_folder(lib, "relative/folder", &err));
  assert(err);
  g_error_free(err);

  GPtrArray *f = library_list_folders(lib, NULL);
  assert(f && f->len == 2);
  assert(g_strcmp0(f->pdata[0], fa) == 0);
  assert(g_strcmp0(f->pdata[1], fb) == 0);
  g_ptr_array_free(f, TRUE);

  /* The registration list round-trips through save/reload: a restart with
   * no session around sees exactly the same folders. */
  library_close(lib);
  lib = library_open(db, NULL);
  assert(lib);
  f = library_list_folders(lib, NULL);
  assert(f && f->len == 2);
  assert(g_strcmp0(f->pdata[0], fa) == 0);
  assert(g_strcmp0(f->pdata[1], fb) == 0);
  g_ptr_array_free(f, TRUE);

  /* Unregistering something never registered: FALSE, no error. */
  err = NULL;
  assert(!library_unregister_folder(lib, "/nowhere/special", &err));
  assert(!err);
  assert(!library_unregister_folder(lib, "rel", &err));
  assert(err);
  g_error_free(err);

  library_close(lib);
  rm_rf(dir);
  g_free(db);
  g_free(fa);
  g_free(fb);
  g_free(canon);
  g_free(dir);
  printf("folders ok\n");
}

static void test_unregister_semantics(void) {
  char *dir = scratch("unreg");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *fa = g_build_filename(canon, "a", NULL);
  char *fb = g_build_filename(canon, "b", NULL);
  char *fa10 = g_build_filename(canon, "a10", NULL);
  assert(g_mkdir_with_parents(fa, 0755) == 0);
  assert(g_mkdir_with_parents(fb, 0755) == 0);
  assert(g_mkdir_with_parents(fa10, 0755) == 0);

  LibraryMeta m = meta_sample();
  Library *lib = library_open(db, NULL);
  assert(lib);
  char *p1 = g_build_filename(fa, "1.mp3", NULL);
  char *p2 = g_build_filename(fa, "sub", "2.mp3", NULL); /* nested deep */
  char *p3 = g_build_filename(fb, "3.mp3", NULL);
  char *p4 = g_build_filename(fa10, "4.mp3", NULL); /* prefix boundary */
  assert(library_upsert(lib, p1, &m, NULL));
  assert(library_upsert(lib, p2, &m, NULL));
  assert(library_upsert(lib, p3, &m, NULL));
  assert(library_upsert(lib, p4, &m, NULL));
  assert(library_register_folder(lib, fa, NULL));
  assert(library_register_folder(lib, fb, NULL));

  /* Unregister 'a': the nested track goes with it; the a10 boundary track
   * and everything under 'b' stay; the registration is gone. */
  assert(library_unregister_folder(lib, fa, NULL));
  assert(library_count_prefix(lib, fa, NULL) == 0);
  assert(library_count_prefix(lib, fa10, NULL) == 1);
  assert(library_count_prefix(lib, fb, NULL) == 1);
  assert(library_count(lib, NULL) == 2);
  LibraryTrack *t = NULL;
  assert(!library_get(lib, p1, &t, NULL));
  assert(!library_get(lib, p2, &t, NULL));
  assert(library_get(lib, p4, &t, NULL));
  library_track_free(t);
  t = NULL;
  GPtrArray *f = library_list_folders(lib, NULL);
  assert(f && f->len == 1 && g_strcmp0(f->pdata[0], fb) == 0);
  g_ptr_array_free(f, TRUE);
  /* A second unregister: FALSE, no error, nothing lost. */
  GError *err = NULL;
  assert(!library_unregister_folder(lib, fa, &err));
  assert(!err);

  /* Glob metacharacters in a folder name match literally: unregistering
   * "[weird]*name" removes its own track but not the near-miss one. */
  char *weird = g_build_filename(canon, "[weird]*name", NULL);
  char *near = g_build_filename(canon, "weirdXname", NULL);
  assert(g_mkdir_with_parents(weird, 0755) == 0);
  assert(g_mkdir_with_parents(near, 0755) == 0);
  char *wp = g_build_filename(weird, "w.mp3", NULL);
  char *np = g_build_filename(near, "n.mp3", NULL);
  assert(library_upsert(lib, wp, &m, NULL));
  assert(library_upsert(lib, np, &m, NULL));
  assert(library_register_folder(lib, weird, NULL));
  assert(library_unregister_folder(lib, weird, NULL));
  assert(!library_get(lib, wp, &t, NULL));
  assert(library_get(lib, np, &t, NULL)); /* escaped: stays */
  library_track_free(t);

  library_close(lib);
  rm_rf(dir);
  g_free(db);
  g_free(canon);
  g_free(fa);
  g_free(fb);
  g_free(fa10);
  g_free(p1);
  g_free(p2);
  g_free(p3);
  g_free(p4);
  g_free(weird);
  g_free(near);
  g_free(wp);
  g_free(np);
  g_free(dir);
  printf("unregister semantics ok\n");
}

/* ---- incremental scan (0.4.0 §1 "Incremental scan & change") ---------- */

/* stat a real fixture file into a scan entry (fingerprint = mtime µs +
 * size — the same pair the store keeps). */
static LibraryScanEntry *stat_entry(const char *path) {
  struct stat st;
  assert(stat(path, &st) == 0);
  LibraryScanEntry *e = g_new0(LibraryScanEntry, 1);
  e->mtime_us =
      (gint64)st.st_mtim.tv_sec * 1000000LL + st.st_mtim.tv_nsec / 1000;
  e->size = st.st_size;
  return e;
}

/* Seed the store for a path with `mtime`/`size` as the fingerprint, and
 * optionally the missing flag. */
static void seed_store(Library *lib, const char *path, const char *title,
                       gint64 mtime_us, gint64 size, gboolean missing) {
  LibraryMeta m = meta_sample();
  m.title = title;
  m.mtime_us = mtime_us;
  m.size = size;
  GError *err = NULL;
  assert(library_upsert(lib, path, &m, &err));
  g_clear_error(&err);
  if (missing) {
    assert(library_set_missing(lib, path, TRUE, &err));
    g_clear_error(&err);
  }
}

/* One scan plan over a fixture directory: every branch of the diff at
 * once — unchanged, changed (fingerprint moved), new, vanished (flag),
 * vanished-and-already-flagged (nothing), flagged-and-reappeared with
 * the same fingerprint (unflag), flagged-and-reappeared with a new
 * fingerprint (index, not unflag), and a folder-scoped outsider that
 * the plan must never see. */
static void test_scan_plan(void) {
  char *dir = scratch("scanplan");
  char *music = g_build_filename(dir, "music", NULL);
  char *sub = g_build_filename(music, "sub", NULL);
  char *other = g_build_filename(dir, "other", NULL);
  assert(g_mkdir_with_parents(music, 0755) == 0);
  assert(g_mkdir_with_parents(sub, 0755) == 0);
  assert(g_mkdir_with_parents(other, 0755) == 0);

  char *f_a = g_build_filename(music, "a.mp3", NULL);      /* unchanged */
  char *f_b = g_build_filename(sub, "b.mp3", NULL);        /* changed */
  char *f_c = g_build_filename(music, "c.mp3", NULL);      /* new */
  char *f_ret = g_build_filename(music, "ret.mp3", NULL);  /* unflag */
  char *f_ret2 = g_build_filename(music, "ret2.mp3", NULL);/* reindex */
  char *f_out = g_build_filename(other, "x.mp3", NULL);    /* outsider */
  write_file(f_a, "aaa");
  write_file(f_b, "bbbb");
  write_file(f_c, "ccc");
  write_file(f_ret, "rrr");
  write_file(f_ret2, "rr2");
  write_file(f_out, "xxx");
  /* gone.mp3 / gone2.mp3 are stored but never written to disk. */

  char *db = g_build_filename(dir, "library.db", NULL);
  Library *lib = library_open(db, NULL);
  assert(lib);

  LibraryScanEntry *e;
  e = stat_entry(f_a);
  seed_store(lib, f_a, "A", e->mtime_us, e->size, FALSE);
  g_free(e);
  e = stat_entry(f_b);
  seed_store(lib, f_b, "B", e->mtime_us - 1000000, e->size, FALSE); /* stale */
  g_free(e);
  e = stat_entry(f_ret);
  seed_store(lib, f_ret, "Ret", e->mtime_us, e->size, TRUE); /* flagged */
  g_free(e);
  e = stat_entry(f_ret2);
  seed_store(lib, f_ret2, "Ret2", e->mtime_us - 1000000, e->size, TRUE);
  g_free(e);
  /* seed_store borrows its path — own it here, free after (LSan). */
  char *g_gone = g_build_filename(music, "gone.mp3", NULL);
  char *g_gone2 = g_build_filename(music, "gone2.mp3", NULL);
  seed_store(lib, g_gone, "Gone", 111, 1, FALSE);
  seed_store(lib, g_gone2, "Gone2", 222, 2, TRUE); /* already flagged, still gone → silent */
  g_free(g_gone);
  g_free(g_gone2);
  seed_store(lib, f_out, "Out", 333, 3, FALSE);

  /* The stored side: the app's main-thread snapshot of the folder. */
  GHashTable *stored = library_scan_snapshot(lib, music, NULL);
  assert(stored);
  assert(g_hash_table_size(stored) == 6); /* a, b, ret, ret2, gone, gone2 */

  /* The disk side: the real fixture files, stat'd for real. */
  GHashTable *found =
      g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  const char *disk_files[] = {f_a, f_b, f_c, f_ret, f_ret2};
  for (guint i = 0; i < G_N_ELEMENTS(disk_files); i++) {
    char *key = library_normalize_path(disk_files[i]);
    g_hash_table_replace(found, key, stat_entry(disk_files[i]));
  }

  LibraryScanPlan *plan = library_scan_plan(stored, found);
  assert(plan);
  /* index (sorted by path): c.mp3 (new), ret2.mp3 (stale+flagged),
   * sub/b.mp3 (fingerprint moved). */
  assert(plan->index->len == 3);
  /* Owned expected keys: normalizing inline inside an assert leaks the
   * realpath buffer (LSan, CI sanitizers job). The (void) casts keep the
   * NDEBUG release build's unused-variable warnings away. */
  char *k_c = library_normalize_path(f_c);
  char *k_ret2 = library_normalize_path(f_ret2);
  char *k_b = library_normalize_path(f_b);
  assert(!g_strcmp0(((LibraryScanFound *)plan->index->pdata[0])->path, k_c));
  assert(!g_strcmp0(((LibraryScanFound *)plan->index->pdata[1])->path, k_ret2));
  assert(!g_strcmp0(((LibraryScanFound *)plan->index->pdata[2])->path, k_b));
  g_free(k_c);
  g_free(k_ret2);
  g_free(k_b);
  (void)k_c;
  (void)k_ret2;
  (void)k_b;
  /* The found fingerprint rides along for the upsert. */
  {
    LibraryScanFound *fc = plan->index->pdata[0];
    LibraryScanEntry *real = stat_entry(f_c);
    assert(fc->fp.mtime_us == real->mtime_us && fc->fp.size == real->size);
    g_free(real);
  }
  /* unflag: ret.mp3 only (ret2.mp3's fingerprint moved → index). */
  assert(plan->unflag->len == 1);
  char *k_ret = library_normalize_path(f_ret);
  assert(!g_strcmp0(plan->unflag->pdata[0], k_ret));
  g_free(k_ret);
  (void)k_ret;
  /* flag: gone.mp3 only (gone2.mp3 is already flagged → silent). */
  assert(plan->flag->len == 1);
  char *s_gone = g_build_filename(music, "gone.mp3", NULL);
  char *k_gone = library_normalize_path(s_gone);
  g_free(s_gone); /* normalize does not take ownership of its argument */
  assert(!g_strcmp0(plan->flag->pdata[0], k_gone));
  g_free(k_gone);
  (void)k_gone;
  /* a.mp3 is in none of the lists; the outsider never enters the plan. */
  library_scan_plan_free(plan);

  /* Safety direction: a failed enumeration (NULL found) yields an EMPTY
   * plan — never a mass-flag of the folder. */
  plan = library_scan_plan(stored, NULL);
  assert(plan && plan->index->len == 0 && plan->unflag->len == 0 &&
         plan->flag->len == 0);
  library_scan_plan_free(plan);

  /* NULL stored: every found file is new, nothing flagged. */
  plan = library_scan_plan(NULL, found);
  assert(plan && plan->index->len == 5 && plan->unflag->len == 0 &&
         plan->flag->len == 0);
  library_scan_plan_free(plan);

  g_hash_table_destroy(found);
  g_hash_table_destroy(stored);
  library_close(lib);
  rm_rf(dir);
  g_free(dir);
  g_free(f_a);
  g_free(f_b);
  g_free(f_c);
  g_free(f_ret);
  g_free(f_ret2);
  g_free(f_out);
  g_free(music);
  g_free(sub);
  g_free(other);
  g_free(db);
}

/* The snapshot is folder-scoped and speaks the prefix rule: trailing
 * slashes and glob metacharacters behave exactly like library_list_prefix
 * (a folder literally named "mus[ic" matches itself, not the glob). */
static void test_scan_snapshot(void) {
  char *dir = scratch("scansnap");
  char *music = g_build_filename(dir, "mus", NULL);
  char *brack = g_build_filename(dir, "mus[ic", NULL);
  assert(g_mkdir_with_parents(music, 0755) == 0);
  assert(g_mkdir_with_parents(brack, 0755) == 0);
  char *f1 = g_build_filename(music, "one.mp3", NULL);
  char *f2 = g_build_filename(brack, "two.mp3", NULL);
  write_file(f1, "1");
  write_file(f2, "2");

  char *db = g_build_filename(dir, "library.db", NULL);
  Library *lib = library_open(db, NULL);
  assert(lib);
  seed_store(lib, f1, "One", 1, 1, FALSE);
  seed_store(lib, f2, "Two", 2, 2, FALSE);

  GHashTable *h = library_scan_snapshot(lib, music, NULL);
  assert(h && g_hash_table_size(h) == 1);
  g_hash_table_destroy(h);
  /* Trailing slashes are trimmed by the prefix rule. */
  char *slash = g_strdup_printf("%s/", music);
  h = library_scan_snapshot(lib, slash, NULL);
  assert(h && g_hash_table_size(h) == 1);
  g_hash_table_destroy(h);
  g_free(slash);
  /* The glob metacharacter stays literal. */
  h = library_scan_snapshot(lib, brack, NULL);
  assert(h && g_hash_table_size(h) == 1);
  g_hash_table_destroy(h);
  /* A relative folder is refused, not silently empty. */
  GError *err = NULL;
  h = library_scan_snapshot(lib, "relative", &err);
  assert(!h && err);
  g_clear_error(&err);

  library_close(lib);
  rm_rf(dir);
  g_free(dir);
  g_free(f1);
  g_free(f2);
  g_free(music);
  g_free(brack);
  g_free(db);
}

/* The batched apply: one transaction of upserts + flag updates. State
 * columns survive the refresh, NULL metadata strings land as "", the
 * upsert clears a missing flag, and a flag/unflag path outside the store
 * is a no-op — not a failure. */
static void test_apply_scan(void) {
  char *dir = scratch("applyscan");
  char *db = g_build_filename(dir, "library.db", NULL);
  Library *lib = library_open(db, NULL);
  assert(lib);

  char *p_exist = g_build_filename(dir, "exist.mp3", NULL);
  char *p_flag = g_build_filename(dir, "flagged.mp3", NULL);
  char *p_unflag = g_build_filename(dir, "unflagged.mp3", NULL);
  char *p_new = g_build_filename(dir, "new.mp3", NULL);
  char *p_vanish = g_build_filename(dir, "vanish.mp3", NULL);
  seed_store(lib, p_exist, "Old title", 100, 100, FALSE);
  seed_store(lib, p_flag, "Flagged", 200, 200, TRUE);
  seed_store(lib, p_unflag, "Unflagged", 300, 300, TRUE);
  seed_store(lib, p_vanish, "Vanish", 500, 500, FALSE);
  {
    GError *err = NULL;
    assert(library_set_star(lib, p_exist, TRUE, &err));
    assert(library_mark_played(lib, p_exist, 12345, &err));
    g_clear_error(&err);
  }
  LibraryTrack *t0 = NULL;
  assert(library_get(lib, p_exist, &t0, NULL));
  gint64 date_added0 = t0->date_added;
  library_track_free(t0);

  /* The recs a worker would hand over: owned paths + owned metadata. */
  GPtrArray *recs =
      g_ptr_array_new_with_free_func((GDestroyNotify)library_scan_rec_free);
  LibraryScanRec *r = g_new0(LibraryScanRec, 1);
  r->path = library_normalize_path(p_exist);
  r->meta.title = g_strdup("New title"); /* the external tag edit */
  r->meta.artist = NULL;                 /* NULL strings land as "" */
  r->meta.mtime_us = 101;
  r->meta.size = 101;
  g_ptr_array_add(recs, r);
  r = g_new0(LibraryScanRec, 1);
  r->path = library_normalize_path(p_flag);
  r->meta.title = g_strdup("Flagged, back");
  r->meta.mtime_us = 201;
  r->meta.size = 201;
  g_ptr_array_add(recs, r);
  r = g_new0(LibraryScanRec, 1);
  r->path = library_normalize_path(p_new);
  r->meta.mtime_us = 400;
  r->meta.size = 400;
  g_ptr_array_add(recs, r);

  GPtrArray *unflag = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_add(unflag, library_normalize_path(p_unflag));
  GPtrArray *flag = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_add(flag, library_normalize_path(p_vanish));
  g_ptr_array_add(flag, g_strdup("/nonexistent/outside-store.mp3")); /* no-op */

  GError *err = NULL;
  assert(library_apply_scan(lib, recs, unflag, flag, &err));
  g_clear_error(&err);

  LibraryTrack *t = NULL;
  assert(library_get(lib, p_exist, &t, NULL));
  assert(!g_strcmp0(t->title, "New title"));
  assert(!g_strcmp0(t->artist, ""));
  assert(t->mtime_us == 101 && t->size == 101);
  assert(t->star);                      /* state columns survive */
  assert(t->play_count == 1 && t->last_played == 12345);
  assert(t->date_added == date_added0);
  assert(!t->missing);
  library_track_free(t);

  assert(library_get(lib, p_flag, &t, NULL));
  assert(!t->missing); /* the upsert cleared the flag */
  assert(!g_strcmp0(t->title, "Flagged, back"));
  library_track_free(t);

  assert(library_get(lib, p_unflag, &t, NULL));
  assert(!t->missing);
  library_track_free(t);

  assert(library_get(lib, p_vanish, &t, NULL));
  assert(t->missing); /* flagged, never deleted */
  library_track_free(t);

  assert(library_get(lib, p_new, &t, NULL));
  assert(!g_strcmp0(t->title, ""));
  library_track_free(t);

  assert(!library_get(lib, "/nonexistent/outside-store.mp3", &t, NULL));

  g_ptr_array_free(recs, TRUE);
  g_ptr_array_free(unflag, TRUE);
  g_ptr_array_free(flag, TRUE);
  library_close(lib);
  rm_rf(dir);
  g_free(dir);
  g_free(p_exist);
  g_free(p_flag);
  g_free(p_unflag);
  g_free(p_new);
  g_free(p_vanish);
  g_free(db);
}

/* ---- The Library manager (0.4.0 §2 "Library manager") ---------------- */

static void test_manager_stats(void) {
  char *dir = scratch("mstats");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *pa = g_build_filename(canon, "a.wav", NULL);
  char *pb = g_build_filename(canon, "b.wav", NULL);
  char *pc = g_build_filename(canon, "c.wav", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);

  /* Empty store: all zeros, no error. */
  LibraryStats st;
  assert(library_stats(lib, &st, &err));
  assert(st.count == 0 && st.duration == 0 && st.missing == 0);

  LibraryMeta m = meta_sample(); /* duration 245.5 */
  assert(library_upsert(lib, pa, &m, &err));
  m.duration = 100.0;
  assert(library_upsert(lib, pb, &m, &err));
  m.duration = -1; /* unknown: contributes 0, never subtracts */
  assert(library_upsert(lib, pc, &m, &err));
  assert(library_set_missing(lib, pc, TRUE, &err));

  /* The DoD: totals match the store's own counts. Cross-checked here
   * against the independent primitives (library_count) and the exact
   * expected sums — the dialog reads the same query, so agreement here
   * is agreement there. */
  assert(library_stats(lib, &st, &err));
  assert(st.count == 3);
  assert(st.count == library_count(lib, &err));
  assert(st.missing == 1);
  assert(st.duration == 345.5); /* 245.5 + 100.0 + 0 (-1 skipped) */

  /* Unknown-only store: the duration total stays 0, never negative. */
  char *pd = g_build_filename(canon, "d.wav", NULL);
  m.duration = -1;
  assert(library_upsert(lib, pd, &m, &err));
  assert(library_stats(lib, &st, &err));
  assert(st.duration == 345.5 && st.count == 4);
  g_free(pd);

  /* The numbers are queries, but confirm they survive a reopen. */
  library_close(lib);
  lib = library_open(db, &err);
  assert(lib);
  assert(library_stats(lib, &st, &err));
  assert(st.count == 4 && st.missing == 1 && st.duration == 345.5);

  /* Out fields may be NULL (skipped) — still a success. */
  assert(library_stats(lib, NULL, &err));
  library_close(lib);
  g_free(pa);
  g_free(pb);
  g_free(pc);
  g_free(db);
  g_free(canon);
  g_free(dir);
  printf("manager stats ok\n");
}

static void test_remove_missing(void) {
  char *dir = scratch("mremove");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *fa = g_build_filename(canon, "a", NULL);
  char *pa = g_build_filename(canon, "a.wav", NULL);
  char *pb = g_build_filename(canon, "b", "b.wav", NULL);
  char *pc = g_build_filename(canon, "c.wav", NULL);
  char *pd = g_build_filename(canon, "d.wav", NULL);
  GError *err = NULL;
  char *da = g_build_filename(canon, "a", NULL);
  char *db_ = g_build_filename(canon, "b", NULL);
  assert(g_mkdir_with_parents(da, 0755) == 0);
  assert(g_mkdir_with_parents(db_, 0755) == 0);
  g_free(da);
  g_free(db_);
  Library *lib = library_open(db, &err);
  assert(lib);
  /* Register the folders so the store looks like a real library: the
   * cleanup is folder-agnostic, but the fixtures should read true. */
  char *fb = g_path_get_dirname(pb);
  assert(library_register_folder(lib, fa, NULL));
  assert(library_register_folder(lib, fb, NULL));
  g_free(fb);

  LibraryMeta m = meta_sample();
  assert(library_upsert(lib, pa, &m, &err));
  assert(library_upsert(lib, pb, &m, &err));
  assert(library_upsert(lib, pc, &m, &err));
  assert(library_upsert(lib, pd, &m, &err));
  /* Two of four vanish: flagged, never deleted (the §1 rule). */
  assert(library_set_missing(lib, pa, TRUE, &err));
  assert(library_set_missing(lib, pd, TRUE, &err));

  /* The manager's manual action: purge exactly the flagged entries. */
  assert(library_remove_missing(lib, &err) == 2);
  GPtrArray *all = library_list_all(lib, &err);
  assert(all && all->len == 2);
  assert(g_strcmp0(((LibraryTrack *)all->pdata[0])->path, pb) == 0);
  assert(g_strcmp0(((LibraryTrack *)all->pdata[1])->path, pc) == 0);
  g_ptr_array_free(all, TRUE);
  LibraryStats st;
  assert(library_stats(lib, &st, &err));
  assert(st.count == 2 && st.missing == 0);

  /* Nothing left to remove: 0, no error (the button's "nothing to
   * remove" report). */
  assert(library_remove_missing(lib, &err) == 0);
  assert(err == NULL);

  /* Registrations survive the cleanup — it touches tracks only. */
  GPtrArray *f = library_list_folders(lib, &err);
  assert(f && f->len == 2);
  g_ptr_array_free(f, TRUE);

  library_close(lib);
  g_free(pa);
  g_free(pb);
  g_free(pc);
  g_free(pd);
  g_free(fa);
  g_free(db);
  g_free(canon);
  g_free(dir);
  printf("remove missing ok\n");
}

static void test_last_scan(void) {
  char *dir = scratch("mlast");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *fa = g_build_filename(canon, "a", NULL);
  char *fb = g_build_filename(canon, "b", NULL);
  assert(g_mkdir_with_parents(fa, 0755) == 0);
  assert(g_mkdir_with_parents(fb, 0755) == 0);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  assert(library_register_folder(lib, fa, NULL));
  assert(library_register_folder(lib, fb, NULL));

  /* Never scanned: 0, no error. */
  assert(library_last_scan(lib, fa, &err) == 0);
  assert(err == NULL);

  /* The scan completion stamp (§2): note → read back → overwrite. */
  gint64 when = 1765000000000000LL;
  assert(library_note_scan(lib, fa, when, &err));
  assert(library_last_scan(lib, fa, &err) == when);
  assert(library_note_scan(lib, fa, when + 1, &err));
  assert(library_last_scan(lib, fa, &err) == when + 1);
  /* One folder's scan never touches another's stamp. */
  assert(library_last_scan(lib, fb, &err) == 0);

  /* Unregistered folder: FALSE, no error (nothing to stamp); reads 0. */
  assert(!library_note_scan(lib, "/nowhere/here", 5, &err));
  assert(!err);
  assert(library_last_scan(lib, "/nowhere/here", &err) == 0);
  /* Relative path: refused with a GError, like every folder call.
   * (g_error_free does not NULL the pointer — clearing it here keeps
   * the next call's error slot clean, or g_set_error warns over a
   * dangling GError.) */
  assert(!library_note_scan(lib, "rel/folder", when, &err));
  assert(err);
  g_error_free(err);
  err = NULL;
  assert(library_last_scan(lib, "rel/folder", &err) == -1);
  assert(err);
  g_error_free(err);
  err = NULL;

  /* The stamp persists across restarts — that is the point of storing it. */
  library_close(lib);
  lib = library_open(db, &err);
  assert(lib);
  assert(library_last_scan(lib, fa, &err) == when + 1);

  /* Unregistering takes the stamp with it (the row is gone). */
  assert(library_unregister_folder(lib, fa, &err));
  assert(library_last_scan(lib, fa, &err) == 0);
  library_close(lib);
  g_free(fa);
  g_free(fb);
  g_free(db);
  g_free(canon);
  g_free(dir);
  printf("last scan ok\n");
}

static void test_last_scan_migration(void) {
  /* A store written before folders grew last_scan (the §1-era shape):
   * reopening must add the column additively — same schema version,
   * registration rows kept — and stamping works from there on. This is
   * the manager's only schema dependency, and it has to survive every
   * store the earlier bullets shipped. */
  char *dir = scratch("mig");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *fa = g_build_filename(canon, "a", NULL);
  assert(g_mkdir_with_parents(fa, 0755) == 0);

  sqlite3 *raw = NULL;
  assert(sqlite3_open(db, &raw) == SQLITE_OK);
  assert(sqlite3_exec(
      raw,
      "CREATE TABLE folders (path TEXT PRIMARY KEY NOT NULL,"
      " date_added INTEGER NOT NULL DEFAULT 0);",
      NULL, NULL, NULL) == SQLITE_OK);
  sqlite3_stmt *st = NULL;
  assert(sqlite3_prepare_v2(raw,
                            "INSERT INTO folders (path, date_added)"
                            " VALUES (?1, ?2)",-1, &st, NULL) == SQLITE_OK);
  sqlite3_bind_text(st, 1, fa, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, 123);
  assert(sqlite3_step(st) == SQLITE_DONE);
  sqlite3_finalize(st);
  assert(sqlite3_close(raw) == SQLITE_OK);

  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  /* The registration survived the migration untouched. */
  GPtrArray *f = library_list_folders(lib, &err);
  assert(f && f->len == 1 && g_strcmp0(f->pdata[0], fa) == 0);
  g_ptr_array_free(f, TRUE);
  /* Old world never stamped it: reads "never scanned", then works. */
  assert(library_last_scan(lib, fa, &err) == 0);
  assert(library_note_scan(lib, fa, 999, &err));
  assert(library_last_scan(lib, fa, &err) == 999);
  /* One-time: a second reopen sees the column and keeps the stamp. */
  library_close(lib);
  lib = library_open(db, &err);
  assert(lib);
  assert(library_last_scan(lib, fa, &err) == 999);
  library_close(lib);
  g_free(fa);
  g_free(db);
  g_free(canon);
  g_free(dir);
  printf("last-scan migration ok\n");
}

int main(int argc, char **argv) {
  if (argc > 1 && g_strcmp0(argv[1], "--bench") == 0)
    return bench();
  test_default_path();
  test_open_creates();
  test_roundtrip();
  test_state_preserved();
  test_remove_and_flags();
  test_list_prefix();
  test_list_starred();
  test_group_counts();
  test_normalize_and_symlinks();
  test_folders();
  test_unregister_semantics();
  test_corrupt_refused();
  test_future_version_refused();
  test_scan_plan();
  test_scan_snapshot();
  test_apply_scan();
  test_manager_stats();
  test_remove_missing();
  test_last_scan();
  test_last_scan_migration();
  test_kill_mid_transaction();
  test_kill_between_writes();
  printf("library store ok\n");
  return 0;
}
