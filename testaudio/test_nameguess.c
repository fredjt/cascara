// Filename-guessing tests for RELEASE_GOALS 0.3.0 §2 "Filename guessing
// (review-first)": the pure pattern parser (nameguess_parse), the blanks-only
// rule (nameguess_suggest), and the approve path's round-trip through the §1
// writers on fixture copies — a rejected row's file is verified
// byte-identical, and no suggestion ever overwrites a field the file
// already carries (the §2 DoD).
// Build (from repo root):
//   cc -std=c11 testaudio/test_nameguess.c src/nameguess.c src/metadata.cpp \
//        src/tagwrite.cpp $(pkg-config --cflags --libs glib-2.0) -lstdc++ \
//        -o build/test_nameguess
#include "src/nameguess.h"

#include <glib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h> /* g_mkdtemp, unlink, rmdir */

static int failures = 0;

static void check(int ok, const char *what) {
  printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) failures++;
}

static void eq_str(const char *got, const char *want, const char *what) {
  int ok = (got == NULL && want == NULL) ||
           (got && want && strcmp(got, want) == 0);
  if (!ok)
    printf("      got %s, want %s\n", got ? got : "(null)",
           want ? want : "(null)");
  check(ok, what);
}

static void eq_int(int got, int want, const char *what) {
  if (got != want)
    printf("      got %d, want %d\n", got, want);
  check(got == want, what);
}

// ---------------------------------------------------------------------------
// Pattern parsing (pure)
// ---------------------------------------------------------------------------

static void test_parse_patterns(void) {
  NameGuess g;

  check(nameguess_parse("Artist - Title.mp3", &g),
        "\"Artist - Title.mp3\" matches the two-part pattern");
  eq_str(g.artist, "Artist", "  artist");
  eq_str(g.title, "Title", "  title");
  eq_int(g.track, 0, "  no track");
  nameguess_free(&g);

  check(nameguess_parse("03 - Title.ogg", &g),
        "\"03 - Title.ogg\" matches the track+title pattern");
  eq_int(g.track, 3, "  track 3");
  eq_str(g.title, "Title", "  title");
  eq_str(g.artist, NULL, "  no artist");
  nameguess_free(&g);

  check(nameguess_parse("007 - Bond - Theme.flac", &g),
        "\"007 - Bond - Theme.flac\" matches the track+artist+title pattern");
  eq_int(g.track, 7, "  \"007\" is track 7");
  eq_str(g.artist, "Bond", "  artist");
  eq_str(g.title, "Theme", "  title");
  nameguess_free(&g);

  check(nameguess_parse("12 - A - B.mp3", &g), "\"12 - A - B.mp3\" matches");
  eq_int(g.track, 12, "  track 12");
  eq_str(g.artist, "A", "  artist");
  eq_str(g.title, "B", "  title");
  nameguess_free(&g);

  check(nameguess_parse("999 - A - B.mp3", &g), "the track range tops out at 999");
  eq_int(g.track, 999, "  track 999");
  nameguess_free(&g);

  // No-pattern cases: no suggestion rather than a garbage guess (§2).
  check(!nameguess_parse("No separator.mp3", &g),
        "a name without the separator matches nothing");
  check(!nameguess_parse("One.mp3", &g), "a single part matches nothing");
  check(!nameguess_parse("", &g), "an empty name matches nothing");
  check(!nameguess_parse("A - B - C - D.mp3", &g),
        "four parts match nothing");
  check(!nameguess_parse("A - B - C.mp3", &g),
        "three parts with a non-numeric first part match nothing");
  check(!nameguess_parse(" - Title.mp3", &g), "an empty first part matches nothing");
  check(!nameguess_parse("Artist - .mp3", &g), "an empty title part matches nothing");
  check(!nameguess_parse("A -  - B.mp3", &g), "an empty middle part matches nothing");
  check(!nameguess_parse("0 - Title.mp3", &g), "track 0 matches nothing");
  check(!nameguess_parse("12345 - Title.mp3", &g),
        "an out-of-range digit run is not a track number and matches nothing");
  check(!nameguess_parse("12345 - A - B.mp3", &g),
        "an out-of-range digit run in three parts matches nothing");
  check(!nameguess_parse("Artist-Title.mp3", &g),
        "a dash without surrounding spaces is not the separator");
  check(!nameguess_parse("Artist \342\200\223 Title.mp3", &g),
        "an en dash is not the separator");

  // Trimming and extension handling.
  check(nameguess_parse("Artist  -  Title.mp3", &g),
        "extra spaces around the separator trim");
  eq_str(g.artist, "Artist", "  artist trimmed");
  eq_str(g.title, "Title", "  title trimmed");
  nameguess_free(&g);

  check(nameguess_parse("AC.DC - Back in Black.mp3", &g),
        "\"AC.DC - Back in Black.mp3\" strips only the real extension");
  eq_str(g.artist, "AC.DC", "  the dotted artist stays whole");
  eq_str(g.title, "Back in Black", "  title");
  nameguess_free(&g);

  check(nameguess_parse("/some/dir/My Artist - My Title.flac", &g),
        "a full path is parsed by its basename");
  eq_str(g.artist, "My Artist", "  artist");
  eq_str(g.title, "My Title", "  title");
  nameguess_free(&g);

  check(nameguess_parse("Artist - Title", &g),
        "a name without an extension still parses");
  nameguess_free(&g);

  check(nameguess_parse("Se\303\261or - Canci\303\263n.mp3", &g),
        "UTF-8 passes through untouched"); /* Señor - Canción */
  eq_str(g.artist, "Se\303\261or", "  artist UTF-8");
  eq_str(g.title, "Canci\303\263n", "  title UTF-8");
  nameguess_free(&g);

  check(nameguess_parse("01 - Title (Remaster).mp3", &g),
        "a parenthesised title stays whole");
  eq_int(g.track, 1, "  track");
  eq_str(g.title, "Title (Remaster)", "  title keeps the parens");
  nameguess_free(&g);

  // A FALSE result leaves the struct zeroed (the dialog relies on it).
  NameGuess z;
  memset(&z, 0xAA, sizeof z);
  check(!nameguess_parse("No pattern.mp3", &z), "no match returns FALSE");
  check(z.title == NULL && z.artist == NULL && z.track == 0,
        "  and zeroes the struct");
}

// ---------------------------------------------------------------------------
// Blanks-only rule (§2 DoD: suggestions fill blanks only)
// ---------------------------------------------------------------------------

static void test_blanks_only(void) {
  NameGuess g;
  MetaTags have;

  memset(&have, 0, sizeof have);
  check(nameguess_suggest("Artist - Title.mp3", &have, &g),
        "an untagged file gets the full suggestion");
  eq_str(g.artist, "Artist", "  artist suggested");
  eq_str(g.title, "Title", "  title suggested");
  nameguess_free(&g);

  memset(&have, 0, sizeof have);
  have.title = g_strdup("Existing");
  check(nameguess_suggest("Artist - Title.mp3", &have, &g),
        "a stored title still lets the artist through");
  eq_str(g.title, NULL, "  the title is not suggested over the stored one");
  eq_str(g.artist, "Artist", "  the artist still is");
  nameguess_free(&g);
  g_free(have.title);

  memset(&have, 0, sizeof have);
  have.title = g_strdup("T");
  have.artist = g_strdup("A");
  check(!nameguess_suggest("A - B.mp3", &have, &g),
        "a fully tagged file is never proposed");
  g_free(have.title);
  g_free(have.artist);

  memset(&have, 0, sizeof have);
  have.title = g_strdup(""); /* present but empty: blank */
  check(nameguess_suggest("Artist - Title.mp3", &have, &g),
        "an empty title counts as blank");
  eq_str(g.title, "Title", "  the title is suggested into the blank");
  nameguess_free(&g);
  g_free(have.title);

  memset(&have, 0, sizeof have);
  have.track = 5;
  check(nameguess_suggest("05 - A - B.mp3", &have, &g),
        "a stored track drops only the track suggestion");
  eq_int(g.track, 0, "  the track is not suggested over the stored one");
  eq_str(g.artist, "A", "  artist suggested");
  eq_str(g.title, "B", "  title suggested");
  nameguess_free(&g);

  memset(&have, 0, sizeof have);
  check(!nameguess_suggest("No pattern.mp3", &have, &g),
        "a pattern miss gets no suggestion");

  NameGuess z;
  memset(&z, 0xAA, sizeof z);
  memset(&have, 0, sizeof have);
  have.title = g_strdup("T");
  have.artist = g_strdup("A");
  check(!nameguess_suggest("A - B.mp3", &have, &z), "no suggestion returns FALSE");
  check(z.title == NULL && z.artist == NULL && z.track == 0,
        "  and zeroes the struct");
  g_free(have.title);
  g_free(have.artist);
}

// ---------------------------------------------------------------------------
// Approve path: suggest → write → read back, through the §1 writers
// ---------------------------------------------------------------------------

// Strip every editable tag from a fixture copy, leaving it "untagged" the
// way a raw rip is: audio and unknown frames stay, the nine editable fields
// go. The writer's "" removes a field (meta_c.h).
static void strip_tags(const char *path) {
  MetaTagChanges ch = {};
  ch.title = ch.artist = ch.album = ch.album_artist = "";
  ch.track = ch.disc = ch.date = ch.genre = ch.comment = "";
  MetaTagWriteResult r = meta_write_tags(path, &ch);
  if (r != CASCARA_TAGWRITE_OK)
    printf("      strip failed: %s\n", meta_write_errstr(r));
  check(r == CASCARA_TAGWRITE_OK, "stripping a fixture copy's tags succeeds");
}

static void e2e(const char *fixture, const char *guess_name,
                const char *want_artist, const char *want_title,
                int want_track) {
  char tmpl[] = "/tmp/cascara-guess-XXXXXX";
  char *dir = g_mkdtemp(tmpl);
  if (!dir) {
    check(0, "mkdtemp");
    return;
  }
  char *src = g_strdup_printf("testaudio/%s", fixture);
  char *dst = g_strdup_printf("%s/%s", dir, guess_name);
  char *data = NULL;
  gsize len = 0;
  if (!g_file_get_contents(src, &data, &len, NULL)) {
    printf("      missing fixture %s\n", src);
    exit(2);
  }
  GError *err = NULL;
  g_file_set_contents(dst, data, len, &err);
  check(err == NULL, "fixture copy written");
  if (err) {
    g_error_free(err);
    g_free(data); g_free(src); g_free(dst);
    return;
  }
  g_free(data);

  char *what = g_strdup_printf("%s: the filename suggests %s / %s",
                               guess_name, want_artist, want_title);
  strip_tags(dst);

  MetaTags have;
  memset(&have, 0, sizeof have);
  meta_read_tags(dst, &have);
  check((!have.title || !have.title[0]) && (!have.artist || !have.artist[0]),
        "the stripped copy reads back untagged");
  meta_tags_free(&have);

  memset(&have, 0, sizeof have);
  NameGuess g;
  check(nameguess_suggest(dst, &have, &g), what);
  eq_str(g.artist, want_artist, "  artist suggestion");
  eq_str(g.title, want_title, "  title suggestion");
  eq_int(g.track, want_track, "  track suggestion");

  // Approve: exactly the dialog's write — one meta_write_tags() call with
  // only the suggested fields set (the rest NULL = untouched).
  MetaTagChanges ch = {};
  ch.title = g.title;
  ch.artist = g.artist;
  char tn[16];
  if (g.track > 0) {
    snprintf(tn, sizeof tn, "%d", g.track);
    ch.track = tn;
  }
  check(meta_write_tags(dst, &ch) == CASCARA_TAGWRITE_OK,
        "approving writes the suggestion");

  memset(&have, 0, sizeof have);
  meta_read_tags(dst, &have);
  eq_str(have.artist, want_artist, "  artist round-trips through the reader");
  eq_str(have.title, want_title, "  title round-trips through the reader");
  eq_int(have.track, want_track, "  track round-trips");
  meta_tags_free(&have);
  nameguess_free(&g);
  g_free(what);

  unlink(dst);
  rmdir(dir);
  g_free(src);
  g_free(dst);
}

// The reject half of the DoD: a row the user leaves unchecked never reaches
// the writer, so its file stays byte-identical to the pre-apply copy.
static void test_reject_leaves_bytes(void) {
  char tmpl[] = "/tmp/cascara-guess-XXXXXX";
  char *dir = g_mkdtemp(tmpl);
  if (!dir) {
    check(0, "mkdtemp");
    return;
  }
  char *a = g_strdup_printf("%s/A Artist - A Title.mp3", dir);
  char *b = g_strdup_printf("%s/B Artist - B Title.mp3", dir);
  char *data = NULL;
  gsize len = 0;
  g_file_get_contents("testaudio/alb_v23.mp3", &data, &len, NULL);
  g_file_set_contents(a, data, len, NULL);
  g_file_set_contents(b, data, len, NULL);
  g_free(data);
  strip_tags(a);
  strip_tags(b);

  char *before_a = NULL, *before_b = NULL;
  gsize la = 0, lb = 0;
  g_file_get_contents(a, &before_a, &la, NULL);
  g_file_get_contents(b, &before_b, &lb, NULL);

  // "Apply" only row A (row B is the rejected one).
  MetaTags have;
  memset(&have, 0, sizeof have);
  NameGuess g;
  check(nameguess_suggest(a, &have, &g), "row A suggests");
  MetaTagChanges ch = {};
  ch.title = g.title;
  ch.artist = g.artist;
  check(meta_write_tags(a, &ch) == CASCARA_TAGWRITE_OK, "row A applies");
  nameguess_free(&g);

  char *after_a = NULL, *after_b = NULL;
  gsize aa = 0, ab = 0;
  g_file_get_contents(a, &after_a, &aa, NULL);
  g_file_get_contents(b, &after_b, &ab, NULL);
  check(aa != la || memcmp(before_a, after_a, la) != 0,
        "the applied row's file changed");
  check(ab == lb && memcmp(before_b, after_b, lb) == 0,
        "the rejected row's file is byte-identical");

  g_free(before_a); g_free(before_b); g_free(after_a); g_free(after_b);
  unlink(a); unlink(b); rmdir(dir);
  g_free(a); g_free(b);
}

// Property pass over the committed fixtures: each is copied under a
// pattern-matching name ("Copy Artist - Copy Title.ext") that KEEPS the
// fixture's own tags, so the §2 DoD's overwrite rule is checked on real
// files: a suggestion never fills a field the file already carries, and a
// file carrying every field the pattern yields is not proposed at all.
static void test_invariant_over_fixtures(void) {
  static const char *const fixtures[] = {
    "alb_v23.mp3", "alb_v24.mp3", "alb_ogg.ogg", "alb_opus.ogg",
    "alb_flac.flac", "cov_mp3.mp3", "cov_ogg.ogg", "cov_flac.flac",
    "gen_v23_num.mp3", "gen_ogg_genre.ogg", "alpha.wav", "t1.wav",
  };
  char tmpl[] = "/tmp/cascara-guess-XXXXXX";
  char *dir = g_mkdtemp(tmpl);
  if (!dir) {
    check(0, "mkdtemp");
    return;
  }
  for (guint i = 0; i < G_N_ELEMENTS(fixtures); i++) {
    char *src = g_strdup_printf("testaudio/%s", fixtures[i]);
    char *dot = strrchr(src, '.');
    char *copy = g_strdup_printf("%s/Copy Artist - Copy Title%s", dir, dot);
    char *data = NULL;
    gsize len = 0;
    if (!g_file_get_contents(src, &data, &len, NULL)) {
      printf("      missing fixture %s\n", src);
      exit(2);
    }
    g_file_set_contents(copy, data, len, NULL);
    g_free(data);

    MetaTags have;
    memset(&have, 0, sizeof have);
    meta_read_tags(copy, &have);
    NameGuess g;
    int got = nameguess_suggest(copy, &have, &g);

    if (got) {
      check(!(g.title && have.title && have.title[0]),
            "a suggested title never sits on a stored one");
      check(!(g.artist && have.artist && have.artist[0]),
            "a suggested artist never sits on a stored one");
      check(!(g.track && have.track > 0),
            "a suggested track never sits on a stored one");
      nameguess_free(&g);
    }
    // The two-part name yields artist + title; a file carrying both is
    // never proposed (there would be nothing to fill).
    if (have.title && have.title[0] && have.artist && have.artist[0]) {
      char *what = g_strdup_printf(
          "%s: a pattern-named copy with both fields stored is not proposed",
          fixtures[i]);
      check(!got, what);
      g_free(what);
    }

    meta_tags_free(&have);
    unlink(copy);
    g_free(src);
    g_free(copy);
  }
  rmdir(dir);
}

int main(void) {
  test_parse_patterns();
  test_blanks_only();
  e2e("alb_v23.mp3", "Guessed Artist - Guessed Title.mp3",
      "Guessed Artist", "Guessed Title", 0);
  e2e("alb_ogg.ogg", "05 - Other Artist - Other Title.ogg",
      "Other Artist", "Other Title", 5);
  e2e("alb_flac.flac", "Flac Artist - Flac Title.flac",
      "Flac Artist", "Flac Title", 0);
  test_reject_leaves_bytes();
  test_invariant_over_fixtures();

  printf("\n%d failure(s)\n", failures);
  return failures;
}
