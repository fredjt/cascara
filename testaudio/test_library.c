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

int main(int argc, char **argv) {
  if (argc > 1 && g_strcmp0(argv[1], "--bench") == 0)
    return bench();
  test_default_path();
  test_open_creates();
  test_roundtrip();
  test_state_preserved();
  test_remove_and_flags();
  test_list_prefix();
  test_group_counts();
  test_normalize_and_symlinks();
  test_folders();
  test_unregister_semantics();
  test_corrupt_refused();
  test_future_version_refused();
  test_kill_mid_transaction();
  test_kill_between_writes();
  printf("library store ok\n");
  return 0;
}
