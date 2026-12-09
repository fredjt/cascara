#include "m3u.h"
#include "i18n.h"

#include <ctype.h>
#include <string.h>

#define M3U_MAX_BYTES (16 * 1024 * 1024)

void m3u_entry_free(M3uEntry *e) {
  if (!e)
    return;
  g_free(e->path);
  g_free(e->title);
  g_free(e);
}

void m3u_entries_free(GList *entries) {
  g_list_free_full(entries, (GDestroyNotify)m3u_entry_free);
}

/* Windows-style absolute path (drive letter or UNC share): unresolvable
 * here, yet common in M3Us written by players from other ecosystems.
 * Skipped with a warning (RELEASE_GOALS 0.2.0 §1). */
static gboolean is_windows_path(const char *p) {
  if (g_str_has_prefix(p, "\\\\"))
    return TRUE;
  return strlen(p) >= 2 && g_ascii_isalpha((guchar)p[0]) && p[1] == ':';
}

GList *m3u_parse(const char *file, guint *n_missing, GError **error) {
  if (n_missing)
    *n_missing = 0;

  char *content = NULL;
  gsize len = 0;
  if (!g_file_get_contents(file, &content, &len, error))
    return NULL;
  if (len > M3U_MAX_BYTES) {
    /* The byte count rides through %s: a G_GSIZE_FORMAT concatenation
     * inside the _() literal splits the msgid at xgettext time (the tail
     * fragment is dropped). Pre-formatting keeps the message text exactly
     * as it was and the literal extractable. */
    char size[32];
    g_snprintf(size, sizeof size, "%" G_GSIZE_FORMAT, len);
    g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                _("%s is too large to be a playlist (%s bytes)"), file, size);
    g_free(content);
    return NULL;
  }

  /* Tolerate a UTF-8 BOM: some writers prepend one even to plain .m3u,
   * and it would otherwise turn the first line into a bogus path. */
  if (len >= 3 && (guchar)content[0] == 0xEF && (guchar)content[1] == 0xBB &&
      (guchar)content[2] == 0xBF) {
    memmove(content, content + 3, len - 3 + 1);
    len -= 3;
  }

  char **lines = g_strsplit(content, "\n", -1);
  g_free(content);
  char *dir = g_path_get_dirname(file);

  GList *entries = NULL;
  gboolean have_pending = FALSE;
  double pending_duration = -1.0;
  char *pending_title = NULL;

  for (char **lp = lines; *lp; lp++) {
    /* Strip only trailing CR/LF: a path may legitimately end in a space
     * (g_strchomp would eat it). */
    char *line = *lp;
    gsize ll = strlen(line);
    while (ll > 0 && (line[ll - 1] == '\r' || line[ll - 1] == '\n'))
      line[--ll] = '\0';
    if (line[0] == '\0')
      continue;
    if (line[0] == '#') {
      if (g_str_has_prefix(line, "#EXTINF:")) {
        g_free(pending_title);
        pending_title = NULL;
        const char *num = line + 8;
        char *end = NULL;
        pending_duration = g_ascii_strtod(num, &end);
        if (end == num) /* no digits: malformed, treat as unknown */
          pending_duration = -1.0;
        if (end && *end == ',') {
          char *title = end + 1;
          pending_title = *title ? g_strdup(title) : NULL;
        }
        have_pending = TRUE;
      }
      /* #EXTM3U, #EXTENC and every other directive: skip. */
      continue;
    }

    /* A path line: file:// URI, Windows-style skip, absolute, or
     * relative-to-the-playlist. */
    char *resolved = NULL;
    if (g_str_has_prefix(line, "file://")) {
      char *fn = g_filename_from_uri(line, NULL, NULL);
      if (!fn) {
        g_printerr("[m3u] %s: skipping undecodable file:// URI\n", file);
        g_free(pending_title);
        pending_title = NULL;
        have_pending = FALSE;
        continue;
      }
      resolved = fn;
    } else if (is_windows_path(line)) {
      g_printerr("[m3u] %s: skipping Windows-style path: %s\n", file, line);
      g_free(pending_title);
      pending_title = NULL;
      have_pending = FALSE;
      continue;
    } else if (line[0] == '/') {
      resolved = g_strdup(line);
    } else {
      resolved = g_build_filename(dir, line, NULL);
    }

    if (!g_file_test(resolved, G_FILE_TEST_IS_REGULAR)) {
      if (n_missing)
        (*n_missing)++;
      g_free(resolved);
    } else {
      M3uEntry *e = g_new0(M3uEntry, 1);
      e->path = resolved;
      e->title = pending_title ? g_strdup(pending_title) : NULL;
      e->duration = have_pending ? pending_duration : -1.0;
      entries = g_list_append(entries, e);
    }
    g_free(pending_title);
    pending_title = NULL;
    have_pending = FALSE;
  }

  g_free(pending_title);
  g_strfreev(lines);
  g_free(dir);
  return entries;
}

gboolean m3u_write(const char *file, GList *entries, GError **error) {
  GString *s = g_string_new("#EXTM3U\n");
  for (GList *l = entries; l; l = l->next) {
    M3uEntry *e = l->data;
    if (!e->path || strchr(e->path, '\n')) {
      g_printerr("[m3u] skipping an unrepresentable path during export\n");
      continue;
    }
    gint dur = e->duration >= 0.0 ? (gint)(e->duration + 0.5) : -1;
    char *clean_title = NULL;
    if (e->title && *e->title) {
      clean_title = g_strdup(e->title);
      for (char *p = clean_title; *p; p++)
        if (*p == '\n' || *p == '\r')
          *p = ' ';
    }
    if (clean_title)
      g_string_append_printf(s, "#EXTINF:%d,%s\n", dur, clean_title);
    else
      g_string_append_printf(s, "#EXTINF:%d\n", dur);
    g_string_append(s, e->path);
    g_string_append_c(s, '\n');
    g_free(clean_title);
  }
  gboolean ok = g_file_set_contents(file, s->str, (gssize)s->len, error);
  g_string_free(s, TRUE);
  return ok;
}
