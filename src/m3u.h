#pragma once

/* gio: the module reads and writes whole files (g_file_get_contents,
 * g_file_set_contents), so gio is part of its interface. gio pulls in glib. */
#include <gio/gio.h>

/* M3U/M3U8 playlist import and export (RELEASE_GOALS 0.2.0 §1).
 *
 * Pure GLib — no GTK, no Cascara types — so CTest can link it standalone
 * (testaudio/test_m3u.c). The app-side wiring lives in ui.c
 * (add_paths_or_playlists) and playlist.c ("Export as M3U…"). */

typedef struct {
  char *path;      /* owned: absolute path to an existing regular file */
  char *title;     /* owned: #EXTINF title, NULL when absent */
  double duration; /* #EXTINF seconds, -1 when unknown */
} M3uEntry;

void m3u_entry_free(M3uEntry *e);

/* Parse `file`, returning a GList of M3uEntry* in file order (NULL when
 * nothing playable was found or on hard failure). Entries are returned
 * only for paths that resolve to an existing regular file; the others are
 * counted in *n_missing (may be NULL) and skipped. "file://" URIs are
 * decoded; relative paths resolve against the playlist's directory;
 * Windows-style absolute paths (C:\…, \\server\…) are skipped with a
 * warning; a leading UTF-8 BOM and CRLF line endings are tolerated.
 * *error is set only for hard failures (unreadable, over 16 MiB), in
 * which case the return is NULL. */
GList *m3u_parse(const char *file, guint *n_missing, GError **error);

void m3u_entries_free(GList *entries);

/* Write `entries` as UTF-8 M3U8: an "#EXTM3U" header, then a "#EXTINF"
 * line and a path line per entry. Durations round to whole seconds (-1
 * when unknown); the comma+title part is omitted for empty titles;
 * newlines inside titles become spaces so the file stays parseable.
 * Returns FALSE with *error set when the write fails. */
gboolean m3u_write(const char *file, GList *entries, GError **error);
