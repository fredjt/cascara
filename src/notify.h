/* Cascara — track-change notifications (RELEASE_GOALS 0.2.0 §3).
 *
 * Pure GIO module, no GTK: body assembly plus the GNotification send. The
 * AppWin wiring (toggle, when to announce) lives in ui.c, exactly like
 * m3u.c vs. its playlist callers. */
#ifndef CASCARA_NOTIFY_H
#define CASCARA_NOTIFY_H

/**
 * Builds the notification body from the artist/album fields: "artist — album".
 * Empty or NULL inputs collapse: artist alone, album alone, or NULL when
 * neither is present (a title-only notification). Returns a newly allocated
 * string the caller frees, or NULL.
 */
char *notify_body(const char *artist, const char *album);

/**
 * Announces a now-playing track through the running GApplication's
 * notification backend (XDG desktop notifications, or the portal when
 * sandboxed). `body` may be NULL or empty; `title` must not. Uses the
 * stable id "now-playing", so consecutive track changes replace each other
 * instead of stacking in the notification centre. The app icon rides along
 * as a themed icon; servers that ignore it are not blocked on (0.2.0 goal
 * text). A no-op — not a warning, not a crash — when no GApplication is
 * registered (unit tests, early startup).
 */
void notify_send(const char *title, const char *body);

#endif /* CASCARA_NOTIFY_H */
