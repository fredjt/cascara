// Cascara — favorites storage (RELEASE_GOALS 0.2.0 §1 "Favorites").
//
// Pure GLib/GIO half of the feature: the on-disk store only. The AppWin
// wiring (row star button, F key, the picker's pinned entry, the live
// Favorites view) lives in playlist.c, next to the rows and picker it drives.

#include <glib.h>
#include <gio/gio.h>

#include <string.h> /* memset: the bare-entry metadata */

#include "favorites.h"
#include "library.h"

char *favorites_path(void) {
  const char *xdg = g_getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0])
    return g_build_filename(xdg, "cascara", "favorites.kf", NULL);
  return g_build_filename(g_get_user_config_dir(), "cascara", "favorites.kf",
                          NULL);
}

GHashTable *favorites_load(const char *path) {
  /* Never NULL: an empty hash is the "no stars yet" state, so callers do
   * not have to branch on the file existing. */
  GHashTable *stars =
      g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  GKeyFile *kf = g_key_file_new();
  if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
    for (guint i = 0;; i++) {
      char *key = g_strdup_printf("path%u", i);
      char *val = g_key_file_get_string(kf, "favorites", key, NULL);
      g_free(key);
      if (!val)
        break; /* first gap: truncated or foreign layout — the rest is absent */
      g_hash_table_add(stars, val); /* the hash steals val (dupes dropped) */
    }
  }
  g_key_file_free(kf);
  return stars;
}

static gint cmp_fav_path(gconstpointer a, gconstpointer b) {
  return g_strcmp0((const char *)a, (const char *)b);
}

void favorites_store(const char *path, GHashTable *stars) {
  /* Sorted keys: the file stays byte-stable across identical states, so
   * "did anything change?" is a diff, not a scan. */
  GList *keys = NULL; /* borrowed pointers, freed as a list */
  GHashTableIter it;
  gpointer k, v;
  g_hash_table_iter_init(&it, stars);
  while (g_hash_table_iter_next(&it, &k, &v))
    keys = g_list_prepend(keys, k);
  keys = g_list_sort(keys, cmp_fav_path);

  GKeyFile *kf = g_key_file_new();
  guint i = 0;
  for (GList *l = keys; l; l = l->next, i++) {
    char *key = g_strdup_printf("path%u", i);
    g_key_file_set_string(kf, "favorites", key, (const char *)l->data);
    g_free(key);
  }
  g_list_free(keys);

  char *dir = g_path_get_dirname(path);
  gboolean ok = (g_mkdir_with_parents(dir, 0755) >= 0) ||
                g_file_test(path, G_FILE_TEST_EXISTS);
  g_free(dir);
  if (ok) {
    char *data = g_key_file_to_data(kf, NULL, NULL);
    if (data) {
      g_file_set_contents(path, data, -1, NULL); /* best effort */
      g_free(data);
    }
  }
  g_key_file_free(kf);
}

gboolean favorites_has(GHashTable *stars, const char *path) {
  return stars != NULL && g_hash_table_contains(stars, path);
}

gboolean favorites_toggle(GHashTable *stars, const char *path) {
  if (!stars || !path)
    return FALSE;
  if (g_hash_table_contains(stars, path)) {
    g_hash_table_remove(stars, path);
    return FALSE;
  }
  g_hash_table_add(stars, g_strdup(path));
  return TRUE;
}

/* ---- The 0.4.0 §3 migration: favorites.kf -> the store's star column ---- */

/* One kf path into the store. TRUE on success; FALSE with *error set on
 * a SQL failure — the caller aborts the migration, which is safe to
 * re-run (every step here is idempotent and only ever sets). */
static gboolean migrate_one(Library *lib, const char *p, GError **error) {
  GError *err = NULL;
  if (library_set_star(lib, p, TRUE, &err))
    return TRUE; /* stored: the star is set, the row otherwise untouched */
  if (err) {
    g_propagate_error(error, err);
    return FALSE;
  }
  /* Not stored: a bare entry so the star has a home. The fingerprint
   * stays zero — "unknown" — so the next scan of the folder (or the
   * next ingest) re-indexes the file with its real metadata; the
   * upsert never touches the star. A vanished file is flagged missing,
   * the store's own rule for vanished files. */
  LibraryMeta m;
  memset(&m, 0, sizeof m);
  m.duration = -1; /* unknown until a scan reads the tags */
  if (!library_upsert(lib, p, &m, &err)) {
    g_propagate_error(error, err);
    return FALSE;
  }
  if (!library_set_star(lib, p, TRUE, &err) && err) {
    g_propagate_error(error, err);
    return FALSE;
  }
  g_clear_error(&err);
  if (!g_file_test(p, G_FILE_TEST_IS_REGULAR) &&
      !library_set_missing(lib, p, TRUE, &err))
    g_warning("[cascara] favorites migration: could not flag %s missing: %s",
              p, err ? err->message : "unknown error");
  g_clear_error(&err);
  return TRUE;
}

gint64 favorites_migrate(Library *lib, const char *path, GError **error) {
  g_return_val_if_fail(lib != NULL && path != NULL, -1);
  GHashTable *stars = favorites_load(path); /* never NULL; empty when absent */
  gint64 n = 0;
  GHashTableIter it;
  gpointer k, v;
  g_hash_table_iter_init(&it, stars);
  while (g_hash_table_iter_next(&it, &k, &v)) {
    if (!migrate_one(lib, (const char *)k, error)) {
      g_hash_table_destroy(stars);
      return -1;
    }
    n++;
  }
  g_hash_table_destroy(stars);
  return n;
}
