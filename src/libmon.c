/* Live folder monitoring (RELEASE_GOALS 0.4.0 §1 "Live folder monitoring").
 *
 * One GFileMonitor per directory of each watched folder's tree; events are
 * triggers only — any event arms a 400 ms per-folder debounce that fires the
 * change callback, and the caller's incremental scan (the fingerprint diff
 * over the store) decides what actually changed. Tree maintenance rides the
 * same events: directories appearing get their monitor subtree installed,
 * watched paths vanishing drop their subtree, and the watched folder itself
 * vanishing retires the watch. See libmon.h for the strategy and its probes;
 * the reasoning lives there and in RELEASE_GOALS 0.4.0 §1. */
#include "libmon.h"

#include <gio/gio.h>

#define LIBMON_DEBOUNCE_MS 400

typedef struct {
  char *root;           /* owned: the folder as passed to watch_folder */
  GHashTable *monitors; /* dir path (owned char*) -> GFileMonitor* (owned) */
  guint debounce_id;    /* main-context source for the pending debounce; 0 */
} LibMonWatch;

/* folder -> LibMonWatch* (both owned); lazily created. */
static GHashTable *libmon_watches;

/* Monitors waiting their turn to be unreffed. Dropping one straight from an
 * event handler is a use-after-free trap: inotify delivers a batch of events
 * per read, and a directory being removed queues events on BOTH its own
 * monitor (IN_DELETE_SELF) and its parent's — if the parent's handler
 * unreffed the child's monitor mid-batch, the child's later event in the same
 * batch would dispatch into freed memory and the whole batch dispatch would
 * die, silently losing every event after it. So teardown only takes the
 * monitor out of its watch's hash (the count and the routing see it gone at
 * once) and hands the unref to an idle callback, which runs after the batch
 * has dispatched. Probed: this is what makes "safe to drop from inside the
 * monitor's own callback" true for the whole tree, not just the one. */
static GPtrArray *libmon_doomed; /* GFileMonitor* awaiting the idle */
static guint libmon_doom_id;     /* the pending idle source, 0 = none */

static gboolean libmon_doom_idle(gpointer user_data) {
  libmon_doom_id = 0;
  for (guint i = 0; libmon_doomed && i < libmon_doomed->len; i++)
    g_object_unref(g_ptr_array_index(libmon_doomed, i));
  if (libmon_doomed) {
    g_ptr_array_set_size(libmon_doomed, 0);
    g_ptr_array_free(libmon_doomed, TRUE);
    libmon_doomed = NULL;
  }
  return G_SOURCE_REMOVE;
}

static void libmon_doom(gpointer monitor) {
  if (!monitor)
    return;
  if (!libmon_doomed)
    libmon_doomed = g_ptr_array_new();
  g_ptr_array_add(libmon_doomed, monitor);
  if (!libmon_doom_id)
    libmon_doom_id = g_idle_add(libmon_doom_idle, NULL);
}

/* Drain any deferred teardown right now (the quit path: main.c stops the
 * loop before library_monitor_shutdown(), so no idle will run by itself). */
void libmon_flush_doomed(void) {
  if (libmon_doom_id) {
    g_source_remove(libmon_doom_id);
    libmon_doom_id = 0;
  }
  libmon_doom_idle(NULL);
}
static LibMonChangeCb libmon_cb;
static gpointer libmon_cb_data;

static LibMonWatch *libmon_lookup(const char *folder) {
  if (!libmon_watches)
    return NULL;
  return g_hash_table_lookup(libmon_watches, folder);
}

gboolean libmon_is_watched(const char *folder) {
  return folder && libmon_lookup(folder) != NULL;
}

void libmon_set_change_cb(LibMonChangeCb cb, gpointer user_data) {
  libmon_cb = cb;
  libmon_cb_data = user_data;
}

static gboolean libmon_debounce_cb(gpointer user_data) {
  LibMonWatch *w = user_data;
  w->debounce_id = 0;
  if (libmon_cb)
    libmon_cb(w->root, libmon_cb_data);
  return G_SOURCE_REMOVE;
}

/* Any event re-arms the folder's debounce: the last event of a burst is
 * the one that decides when the scan runs, and the scan diffs the whole
 * folder, so bursts collapse into one rescan. */
static void libmon_arm(LibMonWatch *w) {
  if (w->debounce_id)
    g_source_remove(w->debounce_id);
  w->debounce_id = g_timeout_add(LIBMON_DEBOUNCE_MS, libmon_debounce_cb, w);
}

static void libmon_install_subtree(LibMonWatch *w, GFile *dir);
static void libmon_on_event(GFileMonitor *monitor, GFile *file, GFile *other,
                            GFileMonitorEvent event, gpointer user_data);

static void libmon_watch_free(LibMonWatch *w) {
  if (!w)
    return;
  if (w->debounce_id)
    g_source_remove(w->debounce_id);
  /* Destroying the hash dooms every monitor (deferred unref, above). */
  if (w->monitors)
    g_hash_table_destroy(w->monitors);
  g_free(w->root);
  g_free(w);
}

/* Drop every monitor at `path` or below it (a vanished directory's subtree
 * leaves nothing to watch). */
static void libmon_drop_subtree(LibMonWatch *w, const char *path) {
  char *prefix = g_strconcat(path, G_DIR_SEPARATOR_S, NULL);
  GList *doomed = NULL;
  GHashTableIter it;
  gpointer k, v;
  g_hash_table_iter_init(&it, w->monitors);
  while (g_hash_table_iter_next(&it, &k, &v)) {
    if (!g_strcmp0((const char *)k, path) ||
        g_str_has_prefix((const char *)k, prefix))
      doomed = g_list_prepend(doomed, k);
  }
  g_free(prefix);
  /* Collect first, remove after: the table mutates under every unref. */
  for (GList *l = doomed; l; l = l->next)
    g_hash_table_remove(w->monitors, l->data);
  g_list_free(doomed);
}

/* Monitor `dir` itself (if not already) and recurse into its subdirectories
 * (symlinks are not descended into — loop risk; a rescanned folder still
 * covers their contents). A monitor that cannot be created is a debug line
 * and partial coverage, not a failure: manual rescans keep working. */
static void libmon_install_subtree(LibMonWatch *w, GFile *dir) {
  char *path = g_file_get_path(dir);
  if (!path)
    return; /* non-file URI: nothing to watch */
  if (!g_hash_table_contains(w->monitors, path)) {
    GError *err = NULL;
    GFileMonitor *m =
        g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, NULL, &err);
    if (m) {
      g_signal_connect(m, "changed", G_CALLBACK(libmon_on_event), w->root);
      g_hash_table_replace(w->monitors, path, m);
    } else {
      g_debug("[libmon] no monitor for %s: %s", path,
              err ? err->message : "unknown error");
      g_clear_error(&err);
      g_free(path);
    }
  } else {
    g_free(path);
  }
  GError *err = NULL;
  GFileEnumerator *en = g_file_enumerate_children(
      dir, G_FILE_ATTRIBUTE_STANDARD_TYPE,
      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, &err);
  if (!en) {
    g_debug("[libmon] cannot enumerate %s: %s", g_file_get_uri(dir),
            err ? err->message : "unknown error");
    g_clear_error(&err);
    return;
  }
  GFileInfo *info;
  while ((info = g_file_enumerator_next_file(en, NULL, &err)) != NULL) {
    if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) {
      GFile *child = g_file_enumerator_get_child(en, info);
      libmon_install_subtree(w, child);
      g_object_unref(child);
    }
    g_object_unref(info);
    g_clear_error(&err);
  }
  g_object_unref(en);
}

/* One event, wherever in the tree it landed. user_data is the watch's root
 * (borrowed): the watch outlives every monitor it owns, so the lookup is
 * sound; a watch dropped mid-batch simply finds nothing. The handler only
 * ever frees things it owns and returns — dropping the very monitor being
 * dispatched (or the whole watch) is safe: the inotify backend looks each
 * watch descriptor up per event, and a finalized monitor's descriptor is
 * gone, so pending events for it are skipped rather than dispatched into
 * freed state. */
static void libmon_on_event(GFileMonitor *monitor, GFile *file, GFile *other,
                            GFileMonitorEvent event, gpointer user_data) {
  (void)monitor;
  const char *root = user_data;
  LibMonWatch *w = libmon_lookup(root);
  if (!w)
    return;
  char *path = g_file_get_path(file);
  char *old = other ? g_file_get_path(other) : NULL;
  gboolean gone = FALSE, appeared = FALSE;
  switch (event) {
  case G_FILE_MONITOR_EVENT_CREATED:
  case G_FILE_MONITOR_EVENT_MOVED_IN:
    appeared = TRUE;
    break;
  case G_FILE_MONITOR_EVENT_DELETED:
  case G_FILE_MONITOR_EVENT_MOVED_OUT:
    gone = TRUE;
    break;
  case G_FILE_MONITOR_EVENT_RENAMED:
    /* Both names move: the old one may have been a watched directory, the
     * new one may be one. */
    gone = appeared = TRUE;
    break;
  default:
    break; /* CHANGED / ATTRIBUTE_CHANGED / …: debounce only */
  }
  gboolean root_gone =
      gone && ((path && !g_strcmp0(path, w->root)) ||
               (old && !g_strcmp0(old, w->root)));
  if (root_gone) {
    /* The registered folder itself vanished (deleted or renamed away):
     * retire the whole watch — the folder stays registered and a rescan
     * can still flag its rows missing; only the watching stops. A renamed
     * tree is not re-watched under its new name: registration owns the
     * path, and re-arming would need a re-registration. */
    g_free(path);
    g_free(old);
    libmon_drop_folder(w->root);
    return;
  }
  if (gone) {
    if (path)
      libmon_drop_subtree(w, path);
    if (old)
      libmon_drop_subtree(w, old);
  }
  if (appeared && path) {
    GError *err = NULL;
    GFileInfo *info = g_file_query_info(
        file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, &err);
    if (info) {
      if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
        libmon_install_subtree(w, file);
      g_object_unref(info);
    } else {
      g_clear_error(&err); /* gone again before we could ask: the rescan
                            * diff settles it either way */
    }
  }
  g_free(path);
  g_free(old);
  libmon_arm(w); /* the rescan is the truth; this event is the trigger */
}

gboolean libmon_watch_folder(const char *folder) {
  if (!folder || !*folder)
    return FALSE;
  if (libmon_lookup(folder))
    return TRUE; /* idempotent */
  GFile *dir = g_file_new_for_path(folder);
  GError *err = NULL;
  /* The folder must exist and be a directory before anything else: GIO's
   * inotify backend hands back a monitor object for a path that is not
   * there (the watch fails later, silently), so the contract — FALSE for a
   * missing folder, debug line and all — needs its own check. Symlinks are
   * followed here like inotify itself would; a symlink to a directory is
   * watchable, anything else is not. */
  GFileInfo *info =
      g_file_query_info(dir, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, NULL, &err);
  if (!info || g_file_info_get_file_type(info) != G_FILE_TYPE_DIRECTORY) {
    g_debug("[libmon] cannot watch %s: %s", folder,
            err ? err->message : "not a directory");
    g_clear_error(&err);
    if (info)
      g_object_unref(info);
    g_object_unref(dir);
    return FALSE;
  }
  g_object_unref(info);
  /* The root's own monitor first: without it nothing in the folder reports
   * either, so its failure installs nothing at all. */
  GFileMonitor *m =
      g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, NULL, &err);
  if (!m) {
    g_debug("[libmon] cannot watch %s: %s", folder,
            err ? err->message : "unknown error");
    g_clear_error(&err);
    g_object_unref(dir);
    return FALSE;
  }
  if (!libmon_watches)
    libmon_watches = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           (GDestroyNotify)libmon_watch_free);
  LibMonWatch *w = g_new0(LibMonWatch, 1);
  w->root = g_strdup(folder);
  w->monitors =
      g_hash_table_new_full(g_str_hash, g_str_equal, g_free, libmon_doom);
  g_hash_table_replace(libmon_watches, g_strdup(folder), w);
  g_signal_connect(m, "changed", G_CALLBACK(libmon_on_event), w->root);
  char *rpath = g_file_get_path(dir);
  g_hash_table_replace(w->monitors, rpath, m);
  libmon_install_subtree(w, dir); /* recurses; the root is already in */
  g_object_unref(dir);
  return TRUE;
}

void libmon_drop_folder(const char *folder) {
  if (!folder || !libmon_watches)
    return;
  g_hash_table_remove(libmon_watches, folder); /* frees watch + monitors */
}

void libmon_shutdown(void) {
  if (libmon_watches)
    g_hash_table_remove_all(libmon_watches); /* every watch, every monitor */
}

guint libmon_monitor_count(void) {
  guint n = 0;
  if (!libmon_watches)
    return 0;
  GHashTableIter it;
  gpointer k, v;
  g_hash_table_iter_init(&it, libmon_watches);
  while (g_hash_table_iter_next(&it, &k, &v)) {
    LibMonWatch *w = v;
    if (w->monitors)
      n += g_hash_table_size(w->monitors);
  }
  return n;
}
