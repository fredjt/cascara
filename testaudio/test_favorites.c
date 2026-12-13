/* Favorites store tests (RELEASE_GOALS 0.2.0 §1). Plain C, no framework:
 * same style as the metadata and m3u suites; run via CTest from the source
 * directory (see CMakeLists.txt). */
#include "src/favorites.h" /* pulls library.h in: the §3 migration needs it */

#include <assert.h>
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void test_missing_file(void) {
  char *tmp = g_strdup_printf("/tmp/cascara-fav-missing-%d.kf", (int)getpid());
  unlink(tmp); /* a previous crashed run must not poison this test */
  GHashTable *h = favorites_load(tmp);
  assert(h); /* never NULL: "no stars yet" is an empty hash */
  assert(g_hash_table_size(h) == 0);
  g_hash_table_destroy(h);
  g_free(tmp);
  printf("missing file -> empty ok\n");
}

static void test_toggle(void) {
  GHashTable *h = favorites_load("/tmp/cascara-fav-toggle-does-not-exist.kf");
  assert(h);
  assert(!favorites_has(h, "/x"));
  assert(favorites_toggle(h, "/x") == TRUE);
  assert(favorites_has(h, "/x"));
  assert(favorites_toggle(h, "/x") == FALSE);
  assert(!favorites_has(h, "/x"));
  assert(g_hash_table_size(h) == 0);
  g_hash_table_destroy(h);
  printf("toggle ok\n");
}

static void test_roundtrip(void) {
  char *tmp = g_strdup_printf("/tmp/cascara-fav-roundtrip-%d.kf", (int)getpid());
  unlink(tmp);
  /* Awkward-but-legal paths: spaces, '=' (a keyfile key character — inert
   * as a value), a '#', UTF-8 accents. None of these may corrupt the
   * path0..N layout. */
  static const char *paths[] = {
      "/tmp/cascara fav/track one.wav",
      "/tmp/cascara fav/=weird=name.flac",
      "/tmp/cascara fav/#hash.mp3",
      /* Two full UTF-8 runes (é, 晞) and nothing else: a stray
       * continuation byte would make the value invalid UTF-8, and
       * GKeyFile's parser drops such a line whole — taking every key
       * after it with it (the load loop stops at the first gap). */
      "/tmp/cascara fav/\303\251t\303\251 \346\233\274.flac",
  };
  GHashTable *h = favorites_load(tmp);
  assert(h);
  for (guint i = 0; i < G_N_ELEMENTS(paths); i++)
    assert(favorites_toggle(h, paths[i]));
  favorites_store(tmp, h);
  gboolean exists = g_file_test(tmp, G_FILE_TEST_EXISTS);
  assert(exists);

  GHashTable *h2 = favorites_load(tmp);
  assert(g_hash_table_size(h2) == G_N_ELEMENTS(paths));
  for (guint i = 0; i < G_N_ELEMENTS(paths); i++)
    assert(favorites_has(h2, paths[i]));

  /* Determinism: storing the same state twice yields byte-identical files
   * (keys are sorted on write). */
  char *a = NULL, *b = NULL;
  gsize la = 0, lb = 0;
  gboolean ra = g_file_get_contents(tmp, &a, &la, NULL);
  assert(ra);
  favorites_store(tmp, h2);
  gboolean rb = g_file_get_contents(tmp, &b, &lb, NULL);
  assert(rb);
  assert(la == lb && memcmp(a, b, la) == 0);
  g_free(a);
  g_free(b);

  g_hash_table_destroy(h);
  g_hash_table_destroy(h2);
  unlink(tmp);
  g_free(tmp);
  printf("roundtrip ok\n");
}

static void test_corrupt(void) {
  char *tmp = g_strdup_printf("/tmp/cascara-fav-corrupt-%d.kf", (int)getpid());
  static const char junk[] = "\x00\x01not a keyfile \xff\n\xfe\x7f";
  gboolean wok = g_file_set_contents(tmp, junk, (gssize)strlen(junk), NULL);
  assert(wok);
  GHashTable *h = favorites_load(tmp);
  assert(h);
  /* Junk with no group/key structure parses to nothing: an empty store,
   * not a crash. (No side effects inside assert(): see test_m3u.c.) */
  assert(g_hash_table_size(h) == 0);
  g_hash_table_destroy(h);
  unlink(tmp);
  g_free(tmp);
  printf("corrupt ok\n");
}

static void test_path_xdg(void) {
  setenv("XDG_CONFIG_HOME", "/tmp/cascara-fav-xdg", 1);
  char *p = favorites_path();
  assert(p);
  assert(g_str_has_prefix(p, "/tmp/cascara-fav-xdg"));
  assert(g_str_has_suffix(p, "cascara/favorites.kf"));
  g_free(p);
  unsetenv("XDG_CONFIG_HOME");
  p = favorites_path();
  assert(p);
  assert(!g_str_has_prefix(p, "/tmp/cascara-fav-xdg"));
  assert(g_str_has_suffix(p, "cascara/favorites.kf"));
  g_free(p);
  printf("xdg path ok\n");
}

/* ---- 0.4.0 §3: the favorites.kf -> store migration ------------------- */

/* A fresh per-run directory: mkdtemp means a crashed previous run can
 * never poison this one (the house rule test_library.c's scratch shares).
 * mkdtemp rewrites the template in place and returns that same pointer,
 * so the success path hands the caller the buffer it allocated. */
static char *scratch(const char *tag) {
  char *tpl = g_strdup_printf("/tmp/cascara-fav-%s-XXXXXX", tag);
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

static void test_migrate_missing_kf(void) {
  char *dir = scratch("mig-none");
  char *canon = library_normalize_path(dir);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *kf = g_build_filename(canon, "favorites.kf", NULL); /* absent */
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  gint64 n = favorites_migrate(lib, kf, &err);
  assert(n == 0); /* no file: nothing to migrate, not an error */
  assert(!err);
  library_close(lib);
  g_free(db);
  g_free(kf);
  rm_rf(canon);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("migrate missing kf ok\n");
}

static void test_migrate(void) {
  char *dir = scratch("mig");
  char *canon = library_normalize_path(dir);
  char *t1 = g_build_filename(canon, "one.flac", NULL);
  char *t2 = g_build_filename(canon, "two.flac", NULL);
  char *t4 = g_build_filename(canon, "four.flac", NULL);
  char *gone = g_build_filename(canon, "gone.mp3", NULL); /* never created */
  g_file_set_contents(t1, "x", -1, NULL);
  g_file_set_contents(t2, "x", -1, NULL);
  g_file_set_contents(t4, "x", -1, NULL);
  char *db = g_build_filename(canon, "library.db", NULL);
  char *kf = g_build_filename(canon, "favorites.kf", NULL);
  GError *err = NULL;

  /* The pre-0.4.0 file: two present stars and one vanished path. */
  GHashTable *seed =
      g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  g_hash_table_add(seed, g_strdup(t1));
  g_hash_table_add(seed, g_strdup(t2));
  g_hash_table_add(seed, g_strdup(gone));
  favorites_store(kf, seed);
  g_hash_table_destroy(seed);

  /* The store knows t1 only, with real metadata. */
  Library *lib = library_open(db, &err);
  assert(lib);
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  m.title = "One";
  m.duration = 10.0;
  m.mtime_us = 1;
  m.size = 1;
  assert(library_upsert(lib, t1, &m, &err));
  g_clear_error(&err);

  gint64 n = favorites_migrate(lib, kf, &err);
  assert(n == 3);
  assert(!err);

  LibraryTrack *t = NULL;
  /* t1: already stored — the star is set, the metadata untouched. */
  assert(library_get(lib, t1, &t, &err));
  assert(!err && t->star && g_strcmp0(t->title, "One") == 0);
  library_track_free(t);
  t = NULL;
  /* t2: unknown path — bare entry, star set, present on disk, and the
   * fingerprint stays zero so the next scan re-indexes it for real. */
  assert(library_get(lib, t2, &t, &err));
  assert(!err && t->star && g_strcmp0(t->title, "") == 0 && !t->missing);
  assert(t->mtime_us == 0 && t->size == 0);
  library_track_free(t);
  t = NULL;
  /* gone: bare entry, star set, flagged missing — the star outlives the
   * file, the 0.3.0 by-path rule kept honest. */
  assert(library_get(lib, gone, &t, &err));
  assert(!err && t->star && t->missing);
  library_track_free(t);

  /* The migration never writes the kf (retiring it is the caller's job). */
  assert(g_file_test(kf, G_FILE_TEST_EXISTS));

  /* A star the kf does not list is never cleared: t4 is starred in the
   * store alone, and a re-run leaves it — and everything else — be. */
  assert(library_upsert(lib, t4, &m, &err));
  assert(library_set_star(lib, t4, TRUE, &err));
  g_clear_error(&err);
  n = favorites_migrate(lib, kf, &err);
  assert(n == 3 && !err);
  assert(library_get(lib, t4, &t, &err));
  assert(t->star);
  library_track_free(t);
  /* ... and the re-run duplicated and dropped nothing. */
  GPtrArray *st = library_list_starred(lib, &err);
  assert(st && st->len == 4); /* t1, t2, t4, gone */
  g_ptr_array_free(st, TRUE);

  library_close(lib);
  g_free(t1);
  g_free(t2);
  g_free(t4);
  g_free(gone);
  g_free(db);
  g_free(kf);
  rm_rf(canon);
  g_free(canon);
  rm_rf(dir);
  g_free(dir);
  printf("migrate ok\n");
}

int main(void) {
  test_missing_file();
  test_toggle();
  test_roundtrip();
  test_corrupt();
  test_path_xdg();
  test_migrate_missing_kf();
  test_migrate();
  printf("favorites: all tests passed\n");
  return 0;
}
