#ifndef CASCARA_LIBMON_H
#define CASCARA_LIBMON_H

// Cascara — live folder monitoring (RELEASE_GOALS 0.4.0 §1 "Live folder
// monitoring").
//
// Registered folders get watched so new/changed/deleted files reach the
// index without a manual rescan. GIO's inotify monitors are non-recursive
// (probed on this box's GIO 2.90 before choosing the strategy — an event
// inside a subdirectory fires only on that subdirectory's own monitor),
// so a watch is one GFileMonitor per directory of the registered folder's
// tree, and events are triggers, never truth: any event arms a 400 ms
// per-folder debounce that fires LibMonChangeCb with the folder, and the
// caller's existing incremental-scan job stays the only source of what
// changed. Copy races, event bursts and monitor-install gaps therefore all
// resolve through the full fingerprint diff instead of needing perfect
// event handling.
//
// Tree maintenance rides the same events: a directory appearing
// (CREATED / MOVED_IN / the new name of RENAMED) gets its monitor tree
// installed; a watched path vanishing (DELETED / MOVED_OUT / the old name
// of RENAMED) drops its subtree; the registered folder itself vanishing
// retires the whole watch. Monitors are created with
// G_FILE_MONITOR_WATCH_MOVES so in-tree renames arrive as moves.
//
// Degrading: a monitor that cannot be created (inotify watch limits,
// unreadable directories) logs a debug line and the watch keeps partial
// coverage — manual rescans keep working either way. Symlinked directories
// are not descended into (loop risk); their contents are still covered
// whenever the folder is rescanned.
//
// Threading: single-threaded — every call and the change callback run on
// the main loop that owns the monitors. Monitors are non-floating (probed),
// but teardown is still a DEFERRED unref: a nested-directory delete queues
// events on both the directory's own monitor and its parent's, and freeing a
// child monitor from the parent's handler mid-batch would dispatch the
// child's later event into freed memory — so libmon_drop_folder() and
// friends take monitors out of routing immediately and free them on an idle
// callback, after the in-flight batch has dispatched (libmon_flush_doomed()
// drains it by hand on the quit path).

#include <glib.h>

G_BEGIN_DECLS

/* Change notification, main thread, once per debounced window: `folder`
 * is the registered folder's path exactly as passed to
 * libmon_watch_folder(). Borrowed for the call. */
typedef void (*LibMonChangeCb)(const char *folder, gpointer user_data);

/* Set (or clear with NULL) the single change callback. The app wires it
 * to its background scan queue; ctest uses it to observe debounced
 * events. */
void libmon_set_change_cb(LibMonChangeCb cb, gpointer user_data);

/* Start watching `folder`: install a monitor on the folder and every
 * directory below it (recursively, symlinks not descended into). Idempotent
 * — watching an already-watched folder is a no-op success. FALSE (with a
 * debug line) when the folder itself cannot be monitored or does not
 * exist; nothing is installed in that case. TRUE means the folder will
 * report changes; a directory inside the tree that fails to get its own
 * monitor degrades to partial coverage (debug line) and does not fail the
 * call. */
gboolean libmon_watch_folder(const char *folder);

/* Stop watching `folder`: drop every monitor of its tree and its pending
 * debounce, immediately. No-op for an unwatched folder. The counterpart of
 * unregistering the folder. */
void libmon_drop_folder(const char *folder);

/* Drop every watch (the quit hook: main.c calls it before
 * library_scan_shutdown() so no inotify watch outlives the scan workers). */
void libmon_shutdown(void);

/* Drain deferred monitor teardown immediately. The quit path needs it:
 * main.c stops the main loop before calling the shutdown hook, so the idle
 * that normally frees dropped monitors will never run again. */
void libmon_flush_doomed(void);

/* How many GFileMonitors are live across all watches (tests: tree
 * maintenance and leak checks) and whether `folder` is watched. */
guint libmon_monitor_count(void);
gboolean libmon_is_watched(const char *folder);

G_END_DECLS

#endif /* CASCARA_LIBMON_H */
