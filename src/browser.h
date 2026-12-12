/* browser.h — the library aggregation behind the side-pane browser
 * (RELEASE_GOALS 0.4.0 §2 "Library browser"). Pure data: builds the
 * Artists → Albums / Genres / Years tree from indexed store rows, plus the
 * match predicate and the playback ordering a node view binds with. No GTK
 * and no SQLite of its own — the CTest suite (testaudio/test_browser.c)
 * runs it against fixture rows and a seeded store.
 *
 * Grouping follows the main list's album logic (playlist.c's
 * album_group_key / compute_view): the album artist outranks the track
 * artist for the "who" key, grouping is case-insensitive (first-stored
 * casing displays), and the synthetic buckets — "(no artist)", "(no
 * album)", "(no genre)", "(no year)" — sort last within their facet, the
 * way "(no album)" sorts last in the grouped playlist today. */
#ifndef CASCARA_BROWSER_H
#define CASCARA_BROWSER_H

#include <glib.h>

#include "library.h"

typedef enum {
  BROWSE_ARTIST, /* an album-artist-or-artist name; children = albums */
  BROWSE_ALBUM,  /* one album under one artist; artist_key scopes it */
  BROWSE_GENRE,
  BROWSE_YEAR /* the leading four digits of date */
} BrowserNodeKind;

typedef struct BrowserNode {
  BrowserNodeKind kind;
  char *name;        /* display label; synthetic nodes hold their literal */
  char *key;         /* lowercased match key; NULL when synthetic */
  char *artist_key;  /* album only: parent's lowercased key; NULL = the
                      * "(no artist)" bucket (matches empty artist tags) */
  char *artist_name; /* album only: parent's display label, for headers */
  gboolean synthetic;
  gint64 count; /* tracks under this node (an artist's include its albums') */
  GPtrArray *children; /* artist only: BrowserNode* albums, sorted */
} BrowserNode;

typedef struct {
  GPtrArray *artists; /* BrowserNode*, collated, synthetic last */
  GPtrArray *genres;  /* BrowserNode*, collated, synthetic last */
  GPtrArray *years;   /* BrowserNode*, ascending, synthetic last */
} BrowserTree;

/* Builds the tree from a borrowed array of LibraryTrack* (a
 * library_list_all result; the array keeps ownership of the rows). Always
 * returns a tree — empty input gives empty facets. Free with
 * browser_tree_free(). */
BrowserTree *browser_build(GPtrArray *tracks);
void browser_tree_free(BrowserTree *tree);
void browser_node_free(BrowserNode *node);

/* TRUE when `track` belongs to `node`: case-insensitive over the stored
 * text, synthetic nodes match the empty/missing field, and an album node
 * additionally requires its parent artist bucket. */
gboolean browser_node_matches(const BrowserNode *node,
                              const LibraryTrack *track);

/* Reorders a borrowed array of LibraryTrack* into the node's playback
 * order: album nodes in strict disc/track order (the §2 DoD), artist
 * nodes album → disc/track, genre and year nodes artist → album →
 * disc/track — synthetic album/artist buckets last. qsort is unstable, so
 * every comparison falls back to the original position (the sortable
 * playlist's tie-break rule). */
void browser_sort_tracks(GPtrArray *tracks, const BrowserNode *node);

/* Header/description label for a node: albums read "Album · Artist",
 * everything else is the node's name. Caller frees. */
char *browser_node_desc(const BrowserNode *node);

/* Finds an album node for the E2E probe: artist NULL/empty → the first
 * artist holding an album of that name (case-insensitive); otherwise that
 * artist's album child. Borrowed; NULL when nothing matches. */
BrowserNode *browser_find(const BrowserTree *tree, const char *artist,
                          const char *album);

#endif /* CASCARA_BROWSER_H */
