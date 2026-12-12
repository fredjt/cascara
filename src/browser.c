/* browser.c — library aggregation for the side-pane browser
 * (RELEASE_GOALS 0.4.0 §2). See browser.h for the contract; the grouping
 * rules mirror playlist.c's album logic so a browser node and the grouped
 * playlist never disagree about what belongs together.
 *
 * Sorting note: this module never uses g_ptr_array_sort — this machine's
 * GLib 2.90 passes slot addresses instead of element values to it (the
 * incremental-scan path-key bug, RELEASE_GOALS 0.4.0 §1). qsort over
 * pdata with an index tie-break is the house workaround, and the rec
 * arrays below are built once per sort so no comparator collates more
 * than it must. */
#include "browser.h"

#include <string.h>

/* Synthetic bucket labels. Plain literals on purpose: browser.c is pure
 * data and stays out of xgettext's reach; the UI translates them at build
 * time via its own static table keyed on the synthetic flag + kind (the
 * main list translates "(no album)" the same display-time way). */
#define SYN_ARTIST "(no artist)"
#define SYN_ALBUM "(no album)"
#define SYN_GENRE "(no genre)"
#define SYN_YEAR "(no year)"

/* ---- node construction --------------------------------------------- */

static char *lower_dup(const char *s) {
  return g_utf8_strdown(s ? s : "", -1);
}

/* The "who" key: album artist outranks track artist — album_group_key's
 * precedence, lowercased. Empty string when both tags are empty. */
static char *who_key(const LibraryTrack *t) {
  const char *who =
      (t->album_artist && t->album_artist[0]) ? t->album_artist : t->artist;
  return lower_dup(who);
}

/* The as-stored display form of the same precedence (first-stored casing). */
static const char *who_disp(const LibraryTrack *t) {
  if (t->album_artist && t->album_artist[0])
    return t->album_artist;
  return t->artist ? t->artist : "";
}

/* TRUE and fills out when date starts with four digits ("1994", the
 * "1994-05-01" of a full date alike); FALSE for empty/garbage/short dates
 * — those fall into the "(no year)" bucket. */
static gboolean year_of(const char *date, char out[5]) {
  if (!date)
    return FALSE;
  for (int i = 0; i < 4; i++)
    if (!g_ascii_isdigit((unsigned char)date[i]))
      return FALSE;
  out[0] = date[0];
  out[1] = date[1];
  out[2] = date[2];
  out[3] = date[3];
  out[4] = '\0';
  return TRUE;
}

static BrowserNode *node_new(BrowserNodeKind kind, const char *name,
                             char *key, gboolean synthetic) {
  BrowserNode *n = g_new0(BrowserNode, 1);
  n->kind = kind;
  n->name = g_strdup(name);
  n->key = key; /* ownership moves (NULL when synthetic) */
  n->synthetic = synthetic;
  if (kind == BROWSE_ARTIST)
    n->children = g_ptr_array_new(); /* BrowserNode* albums; no free func */
  return n;
}

void browser_node_free(BrowserNode *n) {
  if (!n)
    return;
  g_free(n->name);
  g_free(n->key);
  g_free(n->artist_key);
  g_free(n->artist_name);
  if (n->children) {
    for (guint i = 0; i < n->children->len; i++)
      browser_node_free(n->children->pdata[i]);
    g_ptr_array_free(n->children, TRUE);
  }
  g_free(n);
}

void browser_tree_free(BrowserTree *t) {
  if (!t)
    return;
  for (guint i = 0; i < t->artists->len; i++)
    browser_node_free(t->artists->pdata[i]);
  g_ptr_array_free(t->artists, TRUE);
  for (guint i = 0; i < t->genres->len; i++)
    browser_node_free(t->genres->pdata[i]);
  g_ptr_array_free(t->genres, TRUE);
  for (guint i = 0; i < t->years->len; i++)
    browser_node_free(t->years->pdata[i]);
  g_ptr_array_free(t->years, TRUE);
  g_free(t);
}

/* Collated by display name, synthetic bucket last — cmp_album_group's
 * rule (four-digit years are equal-length ASCII, so collation is numeric
 * there). qsort over pdata element pointers: the comparator receives
 * BrowserNode** slots. */
static int cmp_nodes_colated(const void *pa, const void *pb) {
  const BrowserNode *const *a = pa, *const *b = pb;
  if ((*a)->synthetic != (*b)->synthetic)
    return (*a)->synthetic ? 1 : -1;
  if ((*a)->synthetic)
    return 0;
  return g_utf8_collate((*a)->name, (*b)->name);
}

/* ---- the builder ------------------------------------------------------ */

typedef struct {
  /* Keyed lookups; values are owned by the tree's facet arrays, so the
   * hashes destroy keys only. Album keys are "who\x1falt"; the per-artist
   * synthetic "(no album)" children stay out of the hash (found by
   * scanning the artist node's children), so a real album literally named
   * "(no album)" can never collide with one. */
  GHashTable *artists; /* who key -> BrowserNode* */
  GHashTable *albums;  /* scoped key -> BrowserNode* */
  GHashTable *genres;  /* lower genre -> BrowserNode* */
  GHashTable *years;   /* "1999" -> BrowserNode* */
  BrowserNode *no_artist;
  BrowserNode *no_genre;
  BrowserNode *no_year;
} Builder;

BrowserTree *browser_build(GPtrArray *tracks) {
  Builder b;
  memset(&b, 0, sizeof b);
  b.artists = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  b.albums = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  b.genres = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  b.years = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

  for (guint i = 0; tracks && i < tracks->len; i++) {
    LibraryTrack *t = tracks->pdata[i];

    /* -- artist facet (album artist preferred) -- */
    char *who = who_key(t);
    BrowserNode *artist;
    if (!who[0]) {
      artist = b.no_artist;
      if (!artist) {
        artist = node_new(BROWSE_ARTIST, SYN_ARTIST, NULL, TRUE);
        b.no_artist = artist;
      }
    } else {
      artist = g_hash_table_lookup(b.artists, who);
      if (!artist) {
        artist = node_new(BROWSE_ARTIST, who_disp(t), NULL, FALSE);
        artist->key = g_strdup(who); /* the hash below takes the key copy */
        g_hash_table_replace(b.artists, g_strdup(who), artist);
      }
    }
    g_free(who);
    artist->count++;

    /* -- album facet under that artist -- */
    char *album_key = t->album && t->album[0] ? lower_dup(t->album) : NULL;
    BrowserNode *album;
    if (!album_key) {
      /* one synthetic "(no album)" child per artist */
      album = NULL;
      for (guint c = 0; c < artist->children->len; c++)
        if (((BrowserNode *)artist->children->pdata[c])->synthetic) {
          album = artist->children->pdata[c];
          break;
        }
      if (!album) {
        album = node_new(BROWSE_ALBUM, SYN_ALBUM, NULL, TRUE);
        album->artist_key = NULL; /* the artist is the synthetic bucket */
        album->artist_name = g_strdup(artist->name);
        g_ptr_array_add(artist->children, album);
      }
    } else {
      char *scoped = g_strdup_printf("%s\x1f%s", artist->key ? artist->key : "",
                                     album_key);
      album = g_hash_table_lookup(b.albums, scoped);
      if (!album) {
        album = node_new(BROWSE_ALBUM, t->album, g_strdup(album_key), FALSE);
        album->artist_key = artist->key ? g_strdup(artist->key) : NULL;
        album->artist_name = g_strdup(artist->name);
        g_hash_table_replace(b.albums, scoped, album); /* key moves in */
        scoped = NULL;
        g_ptr_array_add(artist->children, album);
      }
      g_free(scoped);
    }
    album->count++;
    g_free(album_key);

    /* -- genre facet -- */
    char *genre_key = t->genre && t->genre[0] ? lower_dup(t->genre) : NULL;
    BrowserNode *genre;
    if (!genre_key) {
      genre = b.no_genre;
      if (!genre) {
        genre = node_new(BROWSE_GENRE, SYN_GENRE, NULL, TRUE);
        b.no_genre = genre;
      }
    } else {
      genre = g_hash_table_lookup(b.genres, genre_key);
      if (!genre) {
        genre = node_new(BROWSE_GENRE, t->genre, g_strdup(genre_key), FALSE);
        g_hash_table_replace(b.genres, genre_key, genre); /* key moves in */
        genre_key = NULL;
      }
      g_free(genre_key);
    }
    genre->count++;

    /* -- year facet -- */
    char y[5];
    BrowserNode *year;
    if (!year_of(t->date, y)) {
      year = b.no_year;
      if (!year) {
        year = node_new(BROWSE_YEAR, SYN_YEAR, NULL, TRUE);
        b.no_year = year;
      }
    } else {
      year = g_hash_table_lookup(b.years, y);
      if (!year) {
        year = node_new(BROWSE_YEAR, y, g_strdup(y), FALSE);
        g_hash_table_replace(b.years, g_strdup(y), year);
      }
    }
    year->count++;
  }

  /* ---- assemble + sort the facets ---------------------------------- */
  BrowserTree *tree = g_new0(BrowserTree, 1);
  tree->artists = g_ptr_array_new();
  tree->genres = g_ptr_array_new();
  tree->years = g_ptr_array_new();
  GHashTableIter it;
  gpointer val;
  g_hash_table_iter_init(&it, b.artists);
  while (g_hash_table_iter_next(&it, NULL, &val))
    g_ptr_array_add(tree->artists, val);
  if (b.no_artist)
    g_ptr_array_add(tree->artists, b.no_artist);
  g_hash_table_iter_init(&it, b.genres);
  while (g_hash_table_iter_next(&it, NULL, &val))
    g_ptr_array_add(tree->genres, val);
  if (b.no_genre)
    g_ptr_array_add(tree->genres, b.no_genre);
  g_hash_table_iter_init(&it, b.years);
  while (g_hash_table_iter_next(&it, NULL, &val))
    g_ptr_array_add(tree->years, val);
  if (b.no_year)
    g_ptr_array_add(tree->years, b.no_year);

  /* Collated by display name, synthetic last — cmp_album_group's rule
   * (four-digit years are equal-length ASCII, so collation is numeric).
   * Artist children get the same treatment inside each artist node. */
  qsort(tree->artists->pdata, tree->artists->len, sizeof(BrowserNode *),
        cmp_nodes_colated);
  for (guint i = 0; i < tree->artists->len; i++) {
    BrowserNode *a = tree->artists->pdata[i];
    qsort(a->children->pdata, a->children->len, sizeof(BrowserNode *),
          cmp_nodes_colated);
  }
  qsort(tree->genres->pdata, tree->genres->len, sizeof(BrowserNode *),
        cmp_nodes_colated);
  qsort(tree->years->pdata, tree->years->len, sizeof(BrowserNode *),
        cmp_nodes_colated);

  g_hash_table_destroy(b.artists);
  g_hash_table_destroy(b.albums);
  g_hash_table_destroy(b.genres);
  g_hash_table_destroy(b.years);
  return tree;
}

/* ---- matching ---------------------------------------------------------- */

gboolean browser_node_matches(const BrowserNode *node, const LibraryTrack *t) {
  if (!node || !t)
    return FALSE;
  switch (node->kind) {
    case BROWSE_ARTIST:
      if (node->synthetic)
        return !(t->artist && t->artist[0]) &&
               !(t->album_artist && t->album_artist[0]);
      break; /* key compare below */
    case BROWSE_ALBUM:
      if (node->artist_key) {
        char *k = who_key(t);
        gboolean ok = g_strcmp0(k, node->artist_key) == 0;
        g_free(k);
        if (!ok)
          return FALSE;
      } else if ((t->artist && t->artist[0]) ||
                 (t->album_artist && t->album_artist[0])) {
        return FALSE; /* the "(no artist)" bucket takes empty tags only */
      }
      if (node->synthetic)
        return !(t->album && t->album[0]);
      break; /* album key compare below */
    case BROWSE_GENRE:
      if (node->synthetic)
        return !(t->genre && t->genre[0]);
      break;
    case BROWSE_YEAR: {
      char y[5];
      if (!year_of(t->date, y))
        return node->synthetic;
      return node->key && g_strcmp0(y, node->key) == 0;
    }
  }
  /* The key-based kinds: artist compares the who key, album the album
   * title, genre the genre tag — all lowercased, both sides. */
  if (node->kind == BROWSE_ARTIST) {
    char *k = who_key(t);
    gboolean ok = g_strcmp0(k, node->key) == 0;
    g_free(k);
    return ok;
  }
  const char *field =
      node->kind == BROWSE_ALBUM ? t->album : t->genre; /* non-synthetic: set */
  char *k = lower_dup(field);
  gboolean ok = g_strcmp0(k, node->key) == 0;
  g_free(k);
  return ok;
}

/* ---- playback ordering -------------------------------------------------- */

typedef struct {
  int disc;
  int track;
  const char *album; /* as stored; "" = no album */
  const char *who;   /* as-stored display who; "" = none */
  guint index;
} SortRec;

/* File-static comparator state, the house pattern (playlist.c's
 * sort_cmp_desc): browser_sort_tracks sets it right before qsort, and the
 * UI is single-threaded. */
static BrowserNodeKind sort_kind;

static int cmp_album_recs(const SortRec *a, const SortRec *b) {
  gboolean ae = !a->album || !a->album[0], be = !b->album || !b->album[0];
  if (ae || be)
    return ae == be ? 0 : (ae ? 1 : -1); /* synthetic album last */
  return g_utf8_collate(a->album, b->album);
}

static int cmp_who_recs(const SortRec *a, const SortRec *b) {
  gboolean ae = !a->who || !a->who[0], be = !b->who || !b->who[0];
  if (ae || be)
    return ae == be ? 0 : (ae ? 1 : -1);
  return g_utf8_collate(a->who, b->who);
}

static int cmp_track_recs(const SortRec *a, const SortRec *b) {
  if (a->disc && b->disc && a->disc != b->disc)
    return a->disc < b->disc ? -1 : 1;
  if (a->track && b->track && a->track != b->track)
    return a->track < b->track ? -1 : 1;
  return a->index < b->index ? -1 : (a->index > b->index ? 1 : 0);
}

static int cmp_recs(const void *pa, const void *pb) {
  const SortRec *a = pa, *b = pb;
  int c;
  if (sort_kind == BROWSE_ALBUM)
    return cmp_track_recs(a, b); /* strict disc/track order (the DoD) */
  if (sort_kind == BROWSE_GENRE || sort_kind == BROWSE_YEAR) {
    c = cmp_who_recs(a, b);
    if (c)
      return c;
  }
  c = cmp_album_recs(a, b);
  if (c)
    return c;
  return cmp_track_recs(a, b);
}

void browser_sort_tracks(GPtrArray *tracks, const BrowserNode *node) {
  guint n = tracks ? tracks->len : 0;
  if (!node || n < 2)
    return;
  SortRec *recs = g_new(SortRec, n);
  for (guint i = 0; i < n; i++) {
    LibraryTrack *t = tracks->pdata[i];
    recs[i].disc = t->disc;
    recs[i].track = t->track;
    recs[i].album = t->album ? t->album : "";
    recs[i].who = who_disp(t);
    recs[i].index = i;
  }
  sort_kind = node->kind;
  qsort(recs, n, sizeof(SortRec), cmp_recs);
  /* Reorder `tracks` through a saved copy of the original pointers — an
   * in-place permutation would overwrite entries later recs still need. */
  LibraryTrack **orig = g_new(LibraryTrack *, n);
  memcpy(orig, tracks->pdata, n * sizeof(LibraryTrack *));
  for (guint i = 0; i < n; i++)
    tracks->pdata[i] = orig[recs[i].index];
  g_free(orig);
  g_free(recs);
}

/* ---- lookup + description ---------------------------------------------- */

BrowserNode *browser_find(const BrowserTree *tree, const char *artist,
                          const char *album) {
  if (!tree || !album || !album[0])
    return NULL;
  char *want_album = lower_dup(album);
  char *want_artist = (artist && artist[0]) ? lower_dup(artist) : NULL;
  BrowserNode *found = NULL;
  for (guint i = 0; i < tree->artists->len && !found; i++) {
    BrowserNode *a = tree->artists->pdata[i];
    if (want_artist) {
      char *ln = lower_dup(a->name);
      gboolean match = g_strcmp0(ln, want_artist) == 0;
      g_free(ln);
      if (!match)
        continue;
    }
    for (guint c = 0; c < a->children->len; c++) {
      BrowserNode *kid = a->children->pdata[c];
      char *kn = lower_dup(kid->name);
      gboolean match = g_strcmp0(kn, want_album) == 0;
      g_free(kn);
      if (match) {
        found = kid;
        break;
      }
    }
  }
  g_free(want_album);
  g_free(want_artist);
  return found;
}

char *browser_node_desc(const BrowserNode *node) {
  if (!node)
    return g_strdup("");
  if (node->kind == BROWSE_ALBUM && node->artist_name && node->artist_name[0])
    return g_strdup_printf("%s \xc2\xb7 %s", node->name,
                           node->artist_name); /* · */
  return g_strdup(node->name);
}
