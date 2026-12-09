/* Track-change notifications (RELEASE_GOALS 0.2.0 §3) — see notify.h. */
#include "notify.h"

#include <gio/gio.h>
#include <glib.h>

char *notify_body(const char *artist, const char *album) {
  const char *a = (artist && artist[0]) ? artist : NULL;
  const char *b = (album && album[0]) ? album : NULL;
  if (a && b)
    return g_strdup_printf("%s \342\200\224 %s", a, b); /* artist — album */
  if (a)
    return g_strdup(a);
  return b ? g_strdup(b) : NULL;
}

void notify_send(const char *title, const char *body) {
  GApplication *app = g_application_get_default();
  if (!app || !title || !title[0])
    return; /* nothing to announce to, or nothing announced */
  GNotification *n = g_notification_new(title);
  if (body && body[0])
    g_notification_set_body(n, body);
  /* The XDG spec's app_icon parameter: the daemon matches it against the
   * .desktop entry. Servers vary in what they do with it (the 0.2.0 goal
   * text says not to block on that), so this is best-effort. */
  g_notification_set_icon(n, g_themed_icon_new("cascara"));
  g_application_send_notification(app, "now-playing", n);
  g_object_unref(n);
}
