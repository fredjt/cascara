/* Favorites store tests (RELEASE_GOALS 0.2.0 §1). Plain C, no framework:
 * same style as the metadata and m3u suites; run via CTest from the source
 * directory (see CMakeLists.txt). */
#include "src/favorites.h"

#include <assert.h>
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

int main(void) {
  test_missing_file();
  test_toggle();
  test_roundtrip();
  test_corrupt();
  test_path_xdg();
  printf("favorites: all tests passed\n");
  return 0;
}
