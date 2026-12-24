/* Live folder monitoring tests (RELEASE_GOALS 0.4.0 §1 "Live folder
 * monitoring"). Plain C, no framework: same style as the library and
 * favorites suites; run via CTest from the source directory (see
 * CMakeLists.txt).
 *
 * inotify is the point of the module, so the suite drives the real main
 * context over fixture directories instead of pure logic: the watch tree's
 * monitor count (root + every subdirectory), the debounced change callback
 * (one per burst, carrying the registered folder), tree maintenance (a
 * directory appearing gains its monitor, a vanished one loses its subtree,
 * the root vanishing retires the watch), and teardown — drop_folder and
 * shutdown leaving nothing behind, which is what the sanitizers job checks
 * for the "no monitor leak after unregister" half of the DoD. */
#include "src/libmon.h"

#include <assert.h>
#include <gio/gio.h> /* the fixture writes and deletes go through GFile */
#include <glib.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char *root;      /* the watched fixture folder */
static guint cb_hits;   /* debounced change callbacks seen */
static char *cb_folder; /* the folder the last callback carried */

/* What wait() holds itself to; G_MAXUINT / G_MAXBOOL skip a check. */
static guint want_count = G_MAXUINT;
static guint want_hits = G_MAXUINT;
static gboolean want_watched, want_watched_set; /* G_MAXBOOL is not a thing */

static void on_change(const char *folder, gpointer user_data) {
  (void)user_data;
  cb_hits++;
  g_free(cb_folder);
  cb_folder = g_strdup(folder);
}

static gboolean cond_all(void) {
  return (want_count == G_MAXUINT || libmon_monitor_count() == want_count) &&
         (want_hits == G_MAXUINT || cb_hits >= want_hits) &&
         (!want_watched_set || libmon_is_watched(root) == want_watched);
}

/* Pump the default main context — where inotify deliveries land — until
 * cond_all() holds or `ms` elapses. FALSE on timeout, so each step asserts
 * its own wait. */
static gboolean wait(int ms) {
  gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < end) {
    while (g_main_context_iteration(NULL, FALSE))
      ; /* drain whatever is ready */
    if (cond_all())
      return TRUE;
    g_usleep(10 * 1000);
  }
  return cond_all();
}

static void touch(const char *path) {
  GError *err = NULL;
  GFile *f = g_file_new_for_path(path);
  GFileOutputStream *out =
      g_file_replace(f, NULL, FALSE, G_FILE_CREATE_NONE, NULL, &err);
  assert(out != NULL);
  g_object_unref(out);
  g_object_unref(f);
}

int main(void) {
  char tmpl[] = "/tmp/cascara-libmon-XXXXXX";
  root = g_strdup(mkdtemp(tmpl)); /* the fixture folder, created here */
  assert(root != NULL);

  libmon_set_change_cb(on_change, NULL);

  /* --- watch tree: one monitor per directory, idempotent ---------------- */
  char *a = g_build_filename(root, "a", NULL);
  char *bc = g_build_filename(root, "b", "c", NULL);
  g_mkdir_with_parents(a, 0777);
  g_mkdir_with_parents(bc, 0777);
  assert(libmon_watch_folder(root));
  assert(libmon_watch_folder(root)); /* idempotent */
  assert(libmon_is_watched(root));
  /* root + a + b + c */
  assert(libmon_monitor_count() == 4);

  /* --- a burst collapses into one debounced callback -------------------- */
  char *one = g_build_filename(a, "one.mp3", NULL);
  char *two = g_build_filename(a, "two.mp3", NULL);
  touch(one);
  touch(two);
  want_hits = 1;
  want_count = 4;
  assert(wait(3000));
  assert(cb_hits == 1); /* two events, one window, one callback */
  assert(cb_folder && g_strcmp0(cb_folder, root) == 0);
  g_usleep(600 * 1000); /* nothing more may arrive from that burst */
  while (g_main_context_iteration(NULL, FALSE))
    ;
  g_usleep(100 * 1000);
  while (g_main_context_iteration(NULL, FALSE))
    ;
  assert(cb_hits == 1);

  /* --- a directory appearing gains its monitor tree --------------------- */
  char *d = g_build_filename(root, "d", NULL);
  char *three = g_build_filename(d, "three.mp3", NULL);
  g_mkdir(d, 0777);
  want_count = 5;
  want_hits = G_MAXUINT;
  assert(wait(3000));
  touch(three);
  g_usleep(600 * 1000); /* let its debounce fire: the watch is live below */
  while (g_main_context_iteration(NULL, FALSE))
    ;

  /* --- a vanished directory drops its subtree --------------------------- */
  g_unlink(three);
  g_rmdir(d);
  want_count = 4;
  assert(wait(3000));

  /* --- the root vanishing retires the whole watch ----------------------- */
  g_unlink(one);
  g_unlink(two);
  g_rmdir(a);
  g_rmdir(bc);
  char *b = g_build_filename(root, "b", NULL);
  g_rmdir(b);
  g_free(b);
  g_rmdir(root);
  want_count = 0;
  want_watched = FALSE;
  want_watched_set = TRUE;
  assert(wait(3000));

  /* --- drop_folder tears monitors AND the pending debounce down --------- */
  g_mkdir(root, 0777);
  g_mkdir_with_parents(a, 0777);
  assert(libmon_watch_folder(root));
  assert(libmon_monitor_count() == 2); /* root + a */
  touch(one);
  libmon_drop_folder(root); /* before the 400 ms window closes */
  assert(!libmon_is_watched(root));
  assert(libmon_monitor_count() == 0);
  guint hits_at_drop = cb_hits;
  g_usleep(800 * 1000); /* the dropped window must not fire */
  while (g_main_context_iteration(NULL, FALSE))
    ;
  g_usleep(100 * 1000);
  while (g_main_context_iteration(NULL, FALSE))
    ;
  assert(cb_hits == hits_at_drop);
  libmon_drop_folder(root); /* no-op, unwatched */
  libmon_drop_folder("/no/such/folder");

  /* --- shutdown is total and repeatable; a dead root refuses ------------ */
  assert(libmon_watch_folder(root));
  libmon_shutdown();
  assert(libmon_monitor_count() == 0);
  assert(!libmon_is_watched(root));
  libmon_shutdown();
  /* The quit path (main.c via library_monitor_shutdown) drains the
   * deferred monitor teardown once the loop is stopped; a suite that
   * never pumps the loop again must do the same or LSan sees the doomed
   * monitors and the doom array as leaks. */
  libmon_flush_doomed();
  assert(!libmon_watch_folder("/definitely/not/there-42"));
  assert(libmon_monitor_count() == 0);

  g_free(root);
  g_free(a);
  g_free(bc);
  g_free(d);
  g_free(one);
  g_free(two);
  g_free(three);
  g_free(cb_folder);
  g_print("libmon: all checks passed\n");
  return 0;
}
