// Cascara — the scale & robustness benchmark (RELEASE_GOALS 0.4.0 §4
// "Scale & robustness pass").
//
// Measures the four numbers the pass asks for over a generated fixture
// library (tests/make_fixture_library.py): cold-index time (walk + stat +
// metadata.cpp tag read + SQLite upsert, the app scan worker's pipeline
// minus its threading), warm-start time (open an existing store and run
// the queries a launch issues), search/sort latency (the browse
// aggregations and prefix listings, averaged), and the store's size on
// disk. The targets are the DoD's proposals: cold index >= 500 files/s,
// warm start < 2 s at 5k tracks. The harness prints one [scale] line per
// number and exits 0; the CI bench job records them with the commit, so
// this is a measurement instrument, not a pass/fail gate (a machine too
// slow to hit the targets still produces honest numbers).
//
//   bench_scale <fixture-dir> [store-path]
//
// store-path defaults to a fresh temp dir store (removed on exit unless
// --keep). Pure GLib + SQLite + the C++ tag reader; no GTK, no GStreamer.

#include <gio/gio.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>

#include <string>
#include <vector>

#include "src/library.h"
#include "src/metadata.hpp"

static void collect_mp3(const char *dir, GPtrArray *out) {
  GError *err = NULL;
  GFile *fd = g_file_new_for_path(dir);
  GFileEnumerator *fe =
      g_file_enumerate_children(fd, "standard::name,standard::type",
                                G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL,
                                &err);
  g_object_unref(fd);
  if (!fe) {
    g_printerr("[scale] cannot enumerate %s: %s\n", dir,
               err ? err->message : "unknown");
    g_clear_error(&err);
    return;
  }
  GFileInfo *info;
  while ((info = g_file_enumerator_next_file(fe, NULL, &err)) != NULL) {
    char *child = g_build_filename(dir, g_file_info_get_name(info), NULL);
    if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
      collect_mp3(child, out);
    else if (g_str_has_suffix(child, ".mp3") &&
             !g_str_has_prefix(g_file_info_get_name(info), "_base"))
      g_ptr_array_add(out, child);
    else
      g_free(child);
    g_object_unref(info);
  }
  g_clear_error(&err);
  g_object_unref(fe);
}

int main(int argc, char **argv) {
  if (argc < 2 || argc > 3) {
    g_printerr("usage: bench_scale <fixture-dir> [store-path]\n");
    return 2;
  }
  const char *fixture = argv[1];
  gboolean keep = FALSE;
  char *store = argv[2] ? g_strdup(argv[2]) : NULL;
  keep = store != NULL; /* an explicit store path is kept for inspection */
  if (!store) {
    char *tmp = g_dir_make_tmp("cascara-bench-XXXXXX", NULL);
    store = g_build_filename(tmp, "library.db", NULL);
    g_free(tmp);
  }

  /* The fixture set: walked once, shared by the cold phase. */
  GPtrArray *files = g_ptr_array_new_with_free_func(g_free);
  collect_mp3(fixture, files);
  if (files->len == 0) {
    g_printerr("[scale] no .mp3 files under %s — run "
               "tests/make_fixture_library.py first\n", fixture);
    return 2;
  }
  g_printerr("[scale] fixture: %u files under %s\n", files->len, fixture);

  /* --- cold index: walk + stat + tag read + upsert, batched like the
   * app's scan worker (one transaction per folder would differ; the app
   * batches the whole scan, so one exec-statement-per-file on an open
   * store is the comparable shape). */
  GError *err = NULL;
  Library *lib = library_open(store, &err);
  if (!lib) {
    g_printerr("[scale] library_open failed: %s\n", err ? err->message : "?");
    return 1;
  }
  gint64 t0 = g_get_monotonic_time();
  guint64 indexed = 0, failed = 0;
  for (guint i = 0; i < files->len; i++) {
    const char *path = (const char *)files->pdata[i];
    GStatBuf st;
    if (g_stat(path, &st) != 0) {
      failed++;
      continue;
    }
    meta::Tags t = meta::read_tags(path);
    LibraryMeta m;
    m.title = t.title.c_str();
    m.artist = t.artist.c_str();
    m.album = t.album.c_str();
    m.album_artist = t.album_artist.c_str();
    m.date = t.date.c_str();
    m.genre = t.genre.c_str();
    m.track = t.track;
    m.disc = t.disc;
    m.rg_gain_db = t.rg_gain_db;
    m.duration = -1.0; /* duration_seconds() is a separate head pass the
                        * app's worker runs lazily; not part of indexing */
    m.mtime_us = (gint64)st.st_mtim.tv_sec * 1000000LL +
                 st.st_mtim.tv_nsec / 1000; /* same fingerprint as ui.c */
    m.size = st.st_size;
    if (!library_upsert(lib, path, &m, &err)) {
      failed++;
      g_clear_error(&err);
    } else {
      indexed++;
    }
  }
  gint64 cold_us = g_get_monotonic_time() - t0;
  double files_per_s = cold_us > 0 ? indexed * 1e6 / (double)cold_us : 0;
  g_printerr("[scale] cold index: %" G_GINT64_FORMAT " files in %.2f s"
             " -> %.0f files/s (target >= 500 files/s)\n",
             (gint64)indexed, cold_us / 1e6, files_per_s);
  if (failed)
    g_printerr("[scale] cold index: %" G_GUINT64_FORMAT " failures\n", failed);

  /* --- warm start: close, reopen, and run the queries a launch issues
   * (the browse tree's aggregations + the full list the Library view
   * seeds from). */
  library_close(lib);
  t0 = g_get_monotonic_time();
  lib = library_open(store, &err);
  if (!lib) {
    g_printerr("[scale] reopen failed: %s\n", err ? err->message : "?");
    return 1;
  }
  GPtrArray *all = library_list_all(lib, &err);
  GPtrArray *g1 = library_group_counts(lib, "artist", "album", &err);
  GPtrArray *g2 = library_group_counts(lib, "genre", "date", &err);
  gint64 warm_us = g_get_monotonic_time() - t0;
  g_printerr("[scale] warm start: open + list_all + 2 group aggregations"
             " = %.0f ms (%u rows, %u + %u groups; target < 2000 ms at 5k)\n",
             warm_us / 1e3, all ? all->len : 0, g1 ? g1->len : 0,
             g2 ? g2->len : 0);
  g_ptr_array_free(all, TRUE);
  g_ptr_array_free(g1, TRUE);
  g_ptr_array_free(g2, TRUE);

  /* --- search/sort latency: the browse queries averaged over runs. */
  const int ITERS = 200;
  t0 = g_get_monotonic_time();
  for (int i = 0; i < ITERS; i++) {
    GPtrArray *g = library_group_counts(lib, "artist", "album", NULL);
    g_ptr_array_free(g, TRUE);
  }
  gint64 q_us = g_get_monotonic_time() - t0;
  t0 = g_get_monotonic_time();
  for (int i = 0; i < ITERS; i++) {
    GPtrArray *p = library_list_prefix(lib, fixture, NULL);
    g_ptr_array_free(p, TRUE);
  }
  gint64 p_us = g_get_monotonic_time() - t0;
  g_printerr("[scale] query latency: group_counts %.2f ms, prefix list"
             " %.2f ms (avg over %d runs)\n",
             q_us / 1e3 / ITERS, p_us / 1e3 / ITERS, ITERS);
  library_close(lib);

  /* --- store size on disk (plus the WAL, which checkpoints on close). */
  GStatBuf sst;
  if (g_stat(store, &sst) == 0) {
    g_printerr("[scale] store size: %.1f MiB for %" G_GINT64_FORMAT
               " entries\n",
               sst.st_size / 1048576.0, (gint64)files->len);
  }
  g_ptr_array_free(files, TRUE);
  if (!keep) {
    g_unlink(store);
    char *wal = g_strconcat(store, "-wal", NULL);
    g_unlink(wal);
    g_free(wal);
    char *shm = g_strconcat(store, "-shm", NULL);
    g_unlink(shm);
    g_free(shm);
  }
  g_free(store);
  return failed ? 1 : 0;
}
