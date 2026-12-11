/* Filename guessing (RELEASE_GOALS 0.3.0 §2 "Filename guessing
 * (review-first)"): pure pattern parsing over a path's basename, plus the
 * blanks-only filter. See nameguess.h for the patterns and the no-garbage
 * rule; the review dialog in playlist.c owns every side effect. */

#include "nameguess.h"

#include <glib.h>
#include <stdlib.h> /* atoi */
#include <string.h>

/* The basename without its extension. The extension is the part after the
 * last dot only when that looks like one — 1 to 5 alphanumeric characters,
 * and the dot not leading the name (".config" is a name, not an extension;
 * ".config.mp3" strips "mp3"). A dot followed by spaces or punctuation
 * ("AC.DC - Back in Black") is part of the name, not an extension. The
 * caller g_free()s the result. */
static char *basename_stem(const char *path) {
  char *base = g_path_get_basename(path);
  char *dot = strrchr(base, '.');
  if (dot && dot != base) {
    gsize len = strlen(dot + 1);
    gboolean ext = len >= 1 && len <= 5;
    for (gsize i = 0; ext && i < len; i++)
      if (!g_ascii_isalnum((guchar)dot[1 + i]))
        ext = FALSE;
    if (ext)
      *dot = '\0';
  }
  return base;
}

/* Every character an ASCII digit, and at least one of them. */
static gboolean all_digits(const char *s) {
  if (!*s)
    return FALSE;
  for (const char *p = s; *p; p++)
    if (!g_ascii_isdigit((guchar)*p))
      return FALSE;
  return TRUE;
}

/* A track number the patterns accept: 1 to 999, no sign ("007" is 7; "0"
 * and "12345" are not track numbers, and get no guess rather than a
 * garbage one). */
static gboolean parse_track(const char *s, int *out) {
  if (strlen(s) > 3 || !all_digits(s))
    return FALSE;
  int v = atoi(s);
  if (v < 1)
    return FALSE;
  *out = v;
  return TRUE;
}

gboolean nameguess_parse(const char *name, NameGuess *out) {
  g_return_val_if_fail(name != NULL && out != NULL, FALSE);
  memset(out, 0, sizeof *out);

  char *stem = basename_stem(name);
  char **parts = g_strsplit(stem, " - ", -1);
  g_free(stem);

  guint n = 0;
  for (char **p = parts; *p; p++)
    n++;

  gboolean ok = FALSE;
  if (n == 2 || n == 3) {
    /* Trim each part in place; an empty part (" - Title", "Artist - ",
     * "A -  - B") makes the whole name malformed rather than a partial
     * guess. */
    for (char **p = parts; *p; p++)
      g_strstrip(*p);
    gboolean empty = FALSE;
    for (char **p = parts; *p; p++)
      if (**p == '\0') {
        empty = TRUE;
        break;
      }

    int track = 0;
    gboolean digits = all_digits(parts[0]);
    /* A numeric first part must be a valid track number: "12345 - Title"
     * is neither a track pattern nor a plausible artist, so it matches no
     * pattern. */
    if (!empty && !(digits && !parse_track(parts[0], &track))) {
      if (n == 2) {
        if (digits) {
          /* "NN - Title" (parse_track validated `track` above). */
          out->track = track;
          out->title = g_strdup(parts[1]);
        } else {
          /* "Artist - Title". */
          out->artist = g_strdup(parts[0]);
          out->title = g_strdup(parts[1]);
        }
        ok = TRUE;
      } else if (digits) {
        /* n == 3: only "NN - Artist - Title" is a known pattern; a
         * three-part "A - B - C" is ambiguous and gets no guess. */
        out->track = track;
        out->artist = g_strdup(parts[1]);
        out->title = g_strdup(parts[2]);
        ok = TRUE;
      }
    }
  }

  g_strfreev(parts);
  if (!ok)
    nameguess_free(out);
  return ok;
}

gboolean nameguess_suggest(const char *path, const MetaTags *have,
                           NameGuess *out) {
  g_return_val_if_fail(path != NULL && have != NULL && out != NULL, FALSE);
  memset(out, 0, sizeof *out);

  NameGuess g;
  if (!nameguess_parse(path, &g))
    return FALSE;

  /* Blanks only (§2 DoD): a field the file already carries — a non-empty
   * string, or a track number — is dropped from the suggestion, so
   * approving what remains can never overwrite an existing tag. The reader
   * reports an absent tag as NULL and a present-but-empty one as ""; ""
   * counts as blank, there being nothing to preserve. */
  if (g.title && have->title && have->title[0]) {
    g_free(g.title);
    g.title = NULL;
  }
  if (g.artist && have->artist && have->artist[0]) {
    g_free(g.artist);
    g.artist = NULL;
  }
  if (g.track && have->track > 0)
    g.track = 0;

  if (!g.title && !g.artist && !g.track) {
    /* The name matched a pattern but every field it yields is already
     * filled: the file gets no row in the review dialog. */
    nameguess_free(&g);
    return FALSE;
  }
  *out = g;
  return TRUE;
}

void nameguess_free(NameGuess *guess) {
  if (!guess)
    return;
  g_free(guess->title);
  g_free(guess->artist);
  guess->title = NULL;
  guess->artist = NULL;
  guess->track = 0;
}
