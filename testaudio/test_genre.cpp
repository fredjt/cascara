// Genre-field validation for RELEASE_GOALS 0.3.0 §1 "Genre field"
// (metadata readers: ID3v2 TCON in every shape it ships in — bare and
// parenthesized numeric references, free text, stacked refs, the RX/CR
// single letters, out-of-range numbers — plus Vorbis GENRE verbatim).
// Fixtures come from testaudio/make_genre_fixtures.py; the numeric table is
// the extended ID3v1 list mutagen/taglib ship, so the expected names below
// are the same ones third-party tools resolve.
// Build (from repo root):
//   g++ -std=c++17 testaudio/test_genre.cpp src/metadata.cpp \
//       $(pkg-config --cflags --libs glib-2.0) -o build/test_genre
#include "src/metadata.hpp"

#include <cstdio>
#include <string>

static int failures = 0;

static void check(bool ok, const std::string& what) {
  std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
  if (!ok) failures++;
}

static void expect_genre(const char* file, const std::string& want) {
  meta::Tags t = meta::read_tags(file);
  check(t.genre == want,
        std::string(file) + ": genre '" + t.genre + "' == '" + want + "'");
}

int main() {
  // ID3v2.3: bare numeric reference (Latin-1 text) -> table name.
  expect_genre("testaudio/gen_v23_num.mp3", "Reggae");

  // ID3v2.4: parenthesized reference in a UTF-16 (BOM) frame.
  expect_genre("testaudio/gen_v24_paren.mp3", "Rock");

  // Free text passes through untouched (and is deliberately not a table
  // name, so pass-through is distinguishable from mapping).
  expect_genre("testaudio/gen_v24_text.mp3", "Vaporwave");

  // Stacked references with a trailing name that duplicates ref 17:
  // joined, de-duplicated.
  expect_genre("testaudio/gen_v24_refs.mp3", "Rock; Other");

  // ID3v1.1 single-letter reference.
  expect_genre("testaudio/gen_v24_rx.mp3", "Remix");

  // Out-of-table 192..255 reads back empty (no "Unknown" noise; a file
  // without a genre renders the same way today).
  expect_genre("testaudio/gen_v24_oob.mp3", "");

  // Numbers above the table pass through verbatim, matching mutagen.
  expect_genre("testaudio/gen_v24_big.mp3", "300");

  // Vorbis GENRE: verbatim text (OGG), and numeric on purpose in FLAC —
  // the Vorbis path never table-maps.
  expect_genre("testaudio/gen_ogg_genre.ogg", "Dubstep");
  expect_genre("testaudio/gen_flac_genre.flac", "16");

  // Untagged file: empty genre, rendered exactly as today (no label noise).
  expect_genre("testaudio/t1.wav", "");

  // Genre is additive: the album fixtures carry no TCON/GENRE, so they keep
  // an empty genre and their other fields read back unchanged.
  {
    meta::Tags t = meta::read_tags("testaudio/alb_v23.mp3");
    check(t.genre.empty(), "alb_v23.mp3: genre stays empty");
    check(t.title == "Long Way Round" && t.album == "Blue Skies" &&
              t.artist == "The Testtones" && t.track == 3 && t.disc == 1,
          "alb_v23.mp3: other fields unaffected by the genre addition");
  }

  std::printf(failures ? "\n%d FAILURE(S)\n" : "\nall passed\n", failures);
  return failures;
}
