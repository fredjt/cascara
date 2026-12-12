/* Library store CLI (RELEASE_GOALS 0.4.0 §1 "Folder registration").
 *
 * register / unregister / list / dump / count against a store path — used
 * by tests/library_e2e.sh to seed and inspect the store around real app
 * runs, and a debugging aid for a user's library.db:
 *
 *   library_tool <db> register <folder>
 *   library_tool <db> unregister <folder>
 *   library_tool <db> list            (registered folders, one per line)
 *   library_tool <db> dump            (path<TAB>title<TAB>missing per track)
 *   library_tool <db> count           (track count)
 *
 * Exit codes: 0 ok, 1 store error, 2 usage. Unregistering a folder that
 * was never registered is not an error (it prints "not registered"). */
#include "src/library.h"

#include <stdio.h>
#include <string.h>

static int report(GError *err) {
  if (err) {
    fprintf(stderr, "error: %s\n", err->message);
    g_error_free(err);
    return 1;
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr,
            "usage: library_tool <db> <register|unregister|list|dump|count> "
            "[folder]\n");
    return 2;
  }
  const char *db = argv[1];
  const char *cmd = argv[2];
  GError *err = NULL;
  Library *lib = library_open(db, &err);
  if (!lib)
    return report(err);
  int rc = 0;
  if (!strcmp(cmd, "register") || !strcmp(cmd, "unregister")) {
    if (argc < 4) {
      fprintf(stderr, "%s needs a folder\n", cmd);
      rc = 2;
    } else {
      gboolean reg = !strcmp(cmd, "register");
      gboolean ok = reg ? library_register_folder(lib, argv[3], &err)
                        : library_unregister_folder(lib, argv[3], &err);
      if (!ok && err)
        rc = report(err);
      else
        printf("%s %s: %s\n", cmd, argv[3], ok ? "ok" : "not registered");
    }
  } else if (!strcmp(cmd, "list")) {
    GPtrArray *f = library_list_folders(lib, &err);
    if (!f)
      rc = report(err);
    else {
      for (guint i = 0; i < f->len; i++)
        printf("%s\n", (char *)f->pdata[i]);
      g_ptr_array_free(f, TRUE);
    }
  } else if (!strcmp(cmd, "dump")) {
    GPtrArray *t = library_list_all(lib, &err);
    if (!t)
      rc = report(err);
    else {
      for (guint i = 0; i < t->len; i++) {
        LibraryTrack *tr = t->pdata[i];
        /* path<TAB>title<TAB>missing — the flag column lets the E2E
         * (and a human) see vanished-file flags without a SQL query. */
        printf("%s\t%s\t%d\n", tr->path, tr->title, tr->missing ? 1 : 0);
      }
      g_ptr_array_free(t, TRUE);
    }
  } else if (!strcmp(cmd, "count")) {
    gint64 n = library_count(lib, &err);
    if (n < 0)
      rc = report(err);
    else
      printf("%" G_GINT64_FORMAT "\n", n);
  } else {
    fprintf(stderr, "unknown command '%s'\n", cmd);
    rc = 2;
  }
  library_close(lib);
  return rc;
}
