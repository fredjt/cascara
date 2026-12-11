#pragma once

/* Filename guessing (RELEASE_GOALS 0.3.0 §2 "Filename guessing
 * (review-first)"): pure pattern parsing over a path's basename plus the
 * blanks-only filter that keeps a suggestion from ever overwriting a tag
 * the file already carries. No I/O and no GTK — the review dialog in
 * playlist.c owns both sides. */

#include <glib.h> /* gboolean, G_N_ELEMENTS — the module is pure GLib */

#include "meta_c.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One file's suggestions. Strings are owned (release with nameguess_free);
 * NULL means "no suggestion for this field — leave the file's value alone";
 * `track` is 0 when there is no suggestion. */
typedef struct {
  char *title;
  char *artist;
  int track;
} NameGuess;

/* Parse `name` (a path or a bare filename; the extension is stripped) with
 * the three patterns the 0.3.0 list calls for, split on " - " (space, dash,
 * space — the convention taggers write):
 *
 *   "Artist - Title"        → artist + title
 *   "NN - Title"            → track NN + title   (NN = 1–999)
 *   "NN - Artist - Title"   → track NN + artist + title
 *
 * Every part must be non-empty after trimming surrounding spaces. Anything
 * else — no separator, a single part, four or more, a three-part name whose
 * first part is not a track number, a zero or out-of-range number, a digit
 * run that is not a plausible track — matches no pattern and returns FALSE:
 * the spec's "no suggestion rather than a garbage guess". On FALSE `out` is
 * zeroed and stays that way. */
gboolean nameguess_parse(const char *name, NameGuess *out);

/* nameguess_parse filtered to blanks only: a field `have` already carries
 * (a non-empty string, or track > 0) is dropped from the suggestion, so
 * approving what remains can never overwrite an existing tag (0.3.0 DoD).
 * Returns FALSE when the name matches no pattern or when every field the
 * pattern yields is already filled — such a file gets no row in the review
 * dialog. On FALSE `out` is zeroed. */
gboolean nameguess_suggest(const char *path, const MetaTags *have,
                           NameGuess *out);

/* Frees the strings in `guess` and zeroes it; safe on a zeroed struct and
 * on NULL. */
void nameguess_free(NameGuess *guess);

#ifdef __cplusplus
} /* extern "C" */
#endif
