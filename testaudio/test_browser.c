/* Library browser tests (RELEASE_GOALS 0.4.0 §2 "Library browser"). Plain
 * C, no framework: same style as the library and favorites suites; run via
 * CTest from the source directory (see CMakeLists.txt).
 *
 * Two halves: the pure aggregation (browser_build/matches/sort over
 * fixture rows — the tree shape, the album-artist-preferred grouping, the
 * synthetic buckets sorting last, the multi-artist same-title split, the
 * disc/track playback order) and the store cross-check (§2 DoD's "counts
 * match the store": a seeded library.db's own totals and per-genre counts
 * against the tree, plus the refresh-after-change behaviour). */
#include "src/browser.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* ---- fixture helpers --------------------------------------------------- */

static LibraryTrack *lt_new(const char *path, const char *artist,
                            const char *album, const char *album_artist,
                            const char *date, const char *genre, int disc,
                            int track) {
  LibraryTrack *t = g_new0(LibraryTrack, 1);
  t->path = g_strdup(path);
  t->title = g_strdup(path);
  t->artist = g_strdup(artist);
  t->album = g_strdup(album);
  t->album_artist = g_strdup(album_artist);
  t->date = g_strdup(date);
  t->genre = g_strdup(genre);
  t->disc = disc;
  t->track = track;
  t->duration = -1;
  return t;
}

static void lt_array_free(GPtrArray *arr) {
  for (guint i = 0; i < arr->len; i++)
    library_track_free(arr->pdata[i]);
  g_ptr_array_free(arr, TRUE);
}

/* The node with `name` in `facet`, or NULL. */
static BrowserNode *find_named(GPtrArray *facet, const char *name) {
  for (guint i = 0; i < facet->len; i++) {
    BrowserNode *n = facet->pdata[i];
    if (g_strcmp0(n->name, name) == 0)
      return n;
  }
  return NULL;
}

/* The tracks matching `node`, in array order (borrowed rows). */
static GPtrArray *matching(const BrowserNode *node, GPtrArray *rows) {
  GPtrArray *out = g_ptr_array_new();
  for (guint i = 0; i < rows->len; i++)
    if (browser_node_matches(node, rows->pdata[i]))
      g_ptr_array_add(out, rows->pdata[i]);
  return out;
}

/* How many rows match — the matching array freed again on the spot. */
static guint match_count(const BrowserNode *node, GPtrArray *rows) {
  GPtrArray *m = matching(node, rows);
  guint n = m->len;
  g_ptr_array_free(m, TRUE);
  return n;
}

/* ---- the fixture set -----------------------------------------------------
 *
 *  a1  Alpha / One      (aa —)        2001-05-01  Rock  d2 t1
 *  a2  Zed    / One      (aa Alpha)   2001        Rock  d1 t5  → who=Alpha
 *  a3  Alpha / Two      (aa —)        2002        Rock  d1 t1
 *  b1  Beta  / One      (aa —)        2001        Jazz  d1 t1  → same title,
 *                                                                    other artist
 *  d1  Delta / Live     (aa —)        1999        Rock  d2 t3
 *  g1  Gamma / Greatest (aa —)        nope        (—)   d1 t1  → synth yr+genre
 *  x   (—)    / (—)     (aa —)        (—)         (—)   d0 t0  → every bucket
 */
static GPtrArray *fixture_rows(void) {
  GPtrArray *rows = g_ptr_array_new();
  g_ptr_array_add(rows, lt_new("/m/a1.mp3", "Alpha", "One", "",
                               "2001-05-01", "Rock", 2, 1));
  g_ptr_array_add(rows, lt_new("/m/a2.mp3", "Zed", "One", "Alpha",
                               "2001", "Rock", 1, 5));
  g_ptr_array_add(rows, lt_new("/m/a3.mp3", "Alpha", "Two", "",
                               "2002", "Rock", 1, 1));
  g_ptr_array_add(rows, lt_new("/m/b1.mp3", "Beta", "One", "",
                               "2001", "Jazz", 1, 1));
  g_ptr_array_add(rows, lt_new("/m/d1.mp3", "Delta", "Live", "",
                               "1999", "Rock", 2, 3));
  g_ptr_array_add(rows, lt_new("/m/g1.mp3", "Gamma", "Greatest", "",
                               "nope", "", 1, 1));
  g_ptr_array_add(rows, lt_new("/m/x.mp3", "", "", "", "", "", 0, 0));
  return rows;
}

static void test_tree_shape(void) {
  GPtrArray *rows = fixture_rows();
  BrowserTree *tree = browser_build(rows);

  /* Artists: collated, synthetic last; "Zed" never surfaces as an artist
   * (a2 groups under its album artist) — five, not six. */
  assert(tree->artists->len == 5);
  assert(g_strcmp0(((BrowserNode *)tree->artists->pdata[0])->name, "Alpha") == 0);
  assert(g_strcmp0(((BrowserNode *)tree->artists->pdata[1])->name, "Beta") == 0);
  assert(g_strcmp0(((BrowserNode *)tree->artists->pdata[2])->name, "Delta") == 0);
  assert(g_strcmp0(((BrowserNode *)tree->artists->pdata[3])->name, "Gamma") == 0);
  BrowserNode *noa = tree->artists->pdata[4];
  assert(noa->synthetic && g_strcmp0(noa->name, "(no artist)") == 0);

  /* Alpha: three tracks (a1+a2+a3), albums "One"(2) then "Two"(1). */
  BrowserNode *alpha = find_named(tree->artists, "Alpha");
  assert(alpha && alpha->count == 3);
  assert(alpha->children->len == 2);
  BrowserNode *one = find_named(alpha->children, "One");
  assert(one && one->count == 2 && !one->synthetic);
  BrowserNode *two = find_named(alpha->children, "Two");
  assert(two && two->count == 1);

  /* Beta's "One" is a different node — the multi-artist split the DoD asks
   * for: same title, other artist, exactly one track. */
  BrowserNode *beta = find_named(tree->artists, "Beta");
  BrowserNode *beta_one = find_named(beta->children, "One");
  assert(beta_one && beta_one->count == 1);
  assert(beta_one != one);

  /* The synthetic artist carries the synthetic "(no album)" child. */
  assert(noa->count == 1);
  assert(noa->children->len == 1);
  BrowserNode *noalbum = noa->children->pdata[0];
  assert(noalbum->synthetic && g_strcmp0(noalbum->name, "(no album)") == 0);
  assert(noalbum->count == 1 && noalbum->artist_key == NULL);

  /* Genres: Jazz(1), Rock(4), "(no genre)"(2) last. */
  assert(tree->genres->len == 3);
  assert(g_strcmp0(((BrowserNode *)tree->genres->pdata[0])->name, "Jazz") == 0);
  BrowserNode *rock = find_named(tree->genres, "Rock");
  assert(rock && rock->count == 4);
  BrowserNode *nog = tree->genres->pdata[2];
  assert(nog->synthetic && nog->count == 2);

  /* Years: 1999(1), 2001(3), 2002(1) ascending, "(no year)"(2) last. */
  assert(tree->years->len == 4);
  assert(g_strcmp0(((BrowserNode *)tree->years->pdata[0])->name, "1999") == 0);
  assert(g_strcmp0(((BrowserNode *)tree->years->pdata[1])->name, "2001") == 0);
  assert(find_named(tree->years, "2001")->count == 3);
  assert(g_strcmp0(((BrowserNode *)tree->years->pdata[2])->name, "2002") == 0);
  BrowserNode *noy = tree->years->pdata[3];
  assert(noy->synthetic && noy->count == 2);

  /* browser_find: by album alone → Beta's or Alpha's? First artist in
   * facet order wins (Alpha); with the artist, the exact node. */
  assert(browser_find(tree, NULL, "One") == one);
  assert(browser_find(tree, "Beta", "One") == beta_one);
  assert(browser_find(tree, "beta", "one") == beta_one); /* case-insensitive */
  assert(browser_find(tree, "Alpha", "Nope") == NULL);

  browser_tree_free(tree);
  lt_array_free(rows);
}

static void test_matching(void) {
  GPtrArray *rows = fixture_rows();
  BrowserTree *tree = browser_build(rows);
  BrowserNode *alpha = find_named(tree->artists, "Alpha");
  BrowserNode *beta = find_named(tree->artists, "Beta");

  /* The album-artist preference: a2 (artist "Zed") belongs to Alpha's
   * "One", and Beta's "One" holds exactly b1. */
  GPtrArray *m1 = matching(find_named(alpha->children, "One"), rows);
  assert(m1->len == 2);
  g_ptr_array_free(m1, TRUE);
  GPtrArray *m2 = matching(find_named(beta->children, "One"), rows);
  assert(m2->len == 1);
  assert(g_strcmp0(((LibraryTrack *)m2->pdata[0])->path, "/m/b1.mp3") == 0);
  g_ptr_array_free(m2, TRUE);

  /* Artist and facet buckets. */
  assert(match_count(alpha, rows) == 3);
  assert(match_count(find_named(tree->genres, "Rock"), rows) == 4);
  assert(match_count(find_named(tree->years, "2001"), rows) == 3);
  BrowserNode *noa = tree->artists->pdata[4];
  assert(match_count(noa, rows) == 1);
  assert(match_count(noa->children->pdata[0], rows) == 1);
  assert(match_count(find_named(tree->genres, "(no genre)"), rows) == 2);
  assert(match_count(tree->years->pdata[3], rows) == 2);

  browser_tree_free(tree);
  lt_array_free(rows);
}

static void test_sort_order(void) {
  /* Album node: strict disc/track order (the §2 DoD) — disc beats track,
   * equal discs order by track, unknown numbers fall through. */
  GPtrArray *rows = g_ptr_array_new();
  g_ptr_array_add(rows, lt_new("/s/a.mp3", "Solo", "S", "", "", "", 2, 1));
  g_ptr_array_add(rows, lt_new("/s/b.mp3", "Solo", "S", "", "", "", 1, 5));
  g_ptr_array_add(rows, lt_new("/s/c.mp3", "Solo", "S", "", "", "", 1, 2));
  BrowserTree *tree = browser_build(rows);
  BrowserNode *s = find_named(find_named(tree->artists, "Solo")->children, "S");
  browser_sort_tracks(rows, s);
  /* disc 1 before disc 2; inside disc 1, track 2 before track 5. */
  assert(g_strcmp0(((LibraryTrack *)rows->pdata[0])->path, "/s/c.mp3") == 0);
  assert(g_strcmp0(((LibraryTrack *)rows->pdata[1])->path, "/s/b.mp3") == 0);
  assert(g_strcmp0(((LibraryTrack *)rows->pdata[2])->path, "/s/a.mp3") == 0);

  /* Artist node: album order ("One" before "Two"), then disc/track —
   * a3 (Two) lands last even though its track number is lowest. The sort
   * runs over the node's matched subset, not the whole fixture. */
  GPtrArray *rows2 = fixture_rows();
  BrowserTree *tree2 = browser_build(rows2);
  BrowserNode *alpha = find_named(tree2->artists, "Alpha");
  GPtrArray *alpha_rows = matching(alpha, rows2);
  browser_sort_tracks(alpha_rows, alpha);
  const char *want[] = {"/m/a2.mp3", /* One: d1 t5 */
                        "/m/a1.mp3", /* One: d2 t1 */
                        "/m/a3.mp3"}; /* Two */
  for (guint i = 0; i < 3; i++)
    assert(g_strcmp0(((LibraryTrack *)alpha_rows->pdata[i])->path, want[i]) == 0);
  g_ptr_array_free(alpha_rows, TRUE); /* rows themselves are borrowed */

  /* Genre node: artist → album → disc/track. */
  BrowserNode *rock = find_named(tree2->genres, "Rock");
  GPtrArray *rock_rows = matching(rock, rows2);
  browser_sort_tracks(rock_rows, rock);
  const char *want_rock[] = {"/m/a2.mp3", "/m/a1.mp3", "/m/a3.mp3",
                             "/m/d1.mp3"};
  for (guint i = 0; i < 4; i++)
    assert(g_strcmp0(((LibraryTrack *)rock_rows->pdata[i])->path, want_rock[i]) == 0);
  g_ptr_array_free(rock_rows, TRUE);

  browser_tree_free(tree);
  lt_array_free(rows);
  browser_tree_free(tree2);
  lt_array_free(rows2);
}

/* ---- the store cross-check (§2 DoD) ------------------------------------- */

static char *scratch(const char *tag) {
  char *tpl = g_strdup_printf("/tmp/cascara-browser-%s-XXXXXX", tag);
  char *dir = mkdtemp(tpl);
  assert(dir != NULL);
  return dir;
}

static void test_store_crosscheck(void) {
  char *dir = scratch("db");
  char *db = g_build_filename(dir, "library.db", NULL);
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  assert(lib);
  g_clear_error(&err);

  GPtrArray *rows = fixture_rows();
  for (guint i = 0; i < rows->len; i++) {
    LibraryTrack *t = rows->pdata[i];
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
    m.mtime_us = 1;
    m.size = 1;
    assert(library_upsert(lib, t->path, &m, NULL));
  }
  gint64 n = library_count(lib, &err);
  assert(n == 7);

  /* The tree built from the store's own rows: total and per-artist counts
   * must equal the store's totals — the counts-match-the-store DoD. */
  GPtrArray *all = library_list_all(lib, &err);
  assert(all);
  BrowserTree *tree = browser_build(all);
  gint64 total = 0;
  for (guint i = 0; i < tree->artists->len; i++)
    total += ((BrowserNode *)tree->artists->pdata[i])->count;
  assert(total == n);
  gint64 genre_total = 0;
  for (guint i = 0; i < tree->genres->len; i++)
    genre_total += ((BrowserNode *)tree->genres->pdata[i])->count;
  assert(genre_total == n);

  /* Per-genre counts against the store's own GROUP BY query. */
  GPtrArray *gc = library_group_counts(lib, "genre", "date", &err);
  assert(gc);
  gint64 rock = 0, jazz = 0, none = 0;
  for (guint i = 0; i < gc->len; i++) {
    LibraryGroupCount *c = gc->pdata[i];
    if (g_strcmp0(c->key_a, "Rock") == 0)
      rock += c->count;
    else if (g_strcmp0(c->key_a, "Jazz") == 0)
      jazz += c->count;
    else if (!c->key_a[0])
      none += c->count;
  }
  assert(rock == find_named(tree->genres, "Rock")->count);
  assert(jazz == find_named(tree->genres, "Jazz")->count);
  assert(none == find_named(tree->genres, "(no genre)")->count);
  g_ptr_array_free(gc, TRUE); /* LibraryGroupCount rows free themselves */

  /* Refresh after change (§2 DoD "nodes refresh after a rescan"): a new
   * row grows the tree; a missing flag does NOT shrink it — the store row
   * persists, so the node still counts (and still lists) the flagged track. */
  LibraryMeta m8;
  memset(&m8, 0, sizeof m8);
  m8.title = "e1";
  m8.artist = "Epsilon";
  m8.album = "New";
  m8.date = "2003";
  m8.genre = "Folk";
  m8.mtime_us = 1;
  m8.size = 1;
  assert(library_upsert(lib, "/m/e1.mp3", &m8, NULL));
  g_ptr_array_free(all, TRUE);
  all = library_list_all(lib, &err);
  assert(all);
  browser_tree_free(tree);
  tree = browser_build(all);
  assert(tree->artists->len == 6);
  gint64 total8 = 0;
  for (guint i = 0; i < tree->artists->len; i++)
    total8 += ((BrowserNode *)tree->artists->pdata[i])->count;
  assert(total8 == 8);
  assert(library_set_missing(lib, "/m/a1.mp3", TRUE, NULL));
  g_ptr_array_free(all, TRUE);
  all = library_list_all(lib, &err);
  browser_tree_free(tree);
  tree = browser_build(all);
  gint64 total8b = 0;
  for (guint i = 0; i < tree->artists->len; i++)
    total8b += ((BrowserNode *)tree->artists->pdata[i])->count;
  assert(total8b == 8);
  browser_tree_free(tree);

  library_close(lib);
  g_ptr_array_free(all, TRUE);
  lt_array_free(rows);
  unlink(db);
  g_free(db);
  g_free(dir);
}

int main(void) {
  test_tree_shape();
  test_matching();
  test_sort_order();
  test_store_crosscheck();
  printf("browser tests ok\n");
  return 0;
}
