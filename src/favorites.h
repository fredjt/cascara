#ifndef CASCARA_FAVORITES_H
#define CASCARA_FAVORITES_H

// Favorites storage (RELEASE_GOALS 0.2.0 §1 "Favorites"): the star state is
// a set of canonical track paths persisted in favorites.kf next to
// playlists.ini and settings.ini, with the same XDG_CONFIG_HOME handling and
// best-effort write discipline as the named-playlist store. Pure GLib/GIO —
// no GTK — so the CTest suite links it without the UI (like m3u.c).
//
// Layout: one [favorites] group, keys path0..pathN holding absolute paths,
// sorted on write so the file is deterministic (stable diffs, easy review).
// Paths are values, not keys, so '=' / '#' / spaces inside a filename are
// inert — the same reason playlists.ini stores paths as values.

#include <glib.h>

#include "library.h" /* the migration writes the store (0.4.0 §3) */

/* The store's location: $XDG_CONFIG_HOME/cascara/favorites.kf (or the
 * user-config fallback). Caller frees. */
char *favorites_path(void);

/* Load the store at `path` into a fresh hash (path -> 1). Returns an empty
 * hash — never NULL — when the file is missing, unreadable or corrupt. */
GHashTable *favorites_load(const char *path);

/* Write the hash back to `path` (paths sorted, group [favorites]).
 * Best effort, like every other config write: a failure is not reported. */
void favorites_store(const char *path, GHashTable *stars);

gboolean favorites_has(GHashTable *stars, const char *path);

/* Flip `path`'s state; returns the new state (TRUE = now starred). */
gboolean favorites_toggle(GHashTable *stars, const char *path);

/* The one-shot migration into the store (RELEASE_GOALS 0.4.0 §3
 * "Favorites migration"): read the favorites.kf at `path` and set
 * star=1 in the store for every path in it. A path the store has not
 * seen yet gets a bare entry — empty metadata and a ZERO fingerprint,
 * so the next scan (or the next ingest) re-indexes the file with its
 * real metadata; the upsert never touches the star. A vanished path
 * keeps its star too, flagged missing — the store's own rule for
 * vanished files, and the 0.3.0 "bring the file back and the track
 * returns" behavior kept honest. A star the kf does not list is never
 * cleared. The kf itself is never written here; retiring it is the
 * caller's job (main.c renames it once the migration succeeded).
 *
 * Returns the number of paths migrated — 0 when the file is missing,
 * unreadable or empty — or -1 on a SQL failure with *error set (a
 * partial migration is safe: it re-runs and finishes). */
gint64 favorites_migrate(Library *lib, const char *path, GError **error);

#endif /* CASCARA_FAVORITES_H */
