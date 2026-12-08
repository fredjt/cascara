// Album-tag validation for RELEASE_GOALS §2 "Album column / grouping"
// (metadata readers: ID3v2.3, ID3v2.4 incl. UTF-16 text frames, Vorbis
// comments, FLAC). Fixtures come from testaudio/make_album_fixtures.py.
// Build (from repo root):
//   g++ -std=c++17 testaudio/test_album.cpp src/metadata.cpp \
//       $(pkg-config --cflags --libs glib-2.0) -o build/test_album
#include "src/metadata.hpp"

#include <cstdio>
#include <string>

static int failures = 0;

static void check(bool ok, const std::string& what) {
  std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
  if (!ok) failures++;
}

static void expect(const meta::Tags& got, const std::string& file,
                   const std::string& title, const std::string& artist,
                   const std::string& album, const std::string& album_artist,
                   const std::string& date, int track, int disc) {
  auto eq = [&](const std::string& a, const std::string& b) { return a == b; };
  check(eq(got.title, title), file + ": title '" + got.title + "' == '" + title + "'");
  check(eq(got.artist, artist), file + ": artist '" + got.artist + "' == '" + artist + "'");
  check(eq(got.album, album), file + ": album '" + got.album + "' == '" + album + "'");
  check(eq(got.album_artist, album_artist),
        file + ": album artist '" + got.album_artist + "' == '" + album_artist + "'");
  check(eq(got.date, date), file + ": date '" + got.date + "' == '" + date + "'");
  char buf[64];
  std::snprintf(buf, sizeof buf, " (%d, expected %d)", got.track, track);
  check(got.track == track, file + ": track" + buf);
  std::snprintf(buf, sizeof buf, " (%d, expected %d)", got.disc, disc);
  check(got.disc == disc, file + ": disc" + buf);
}

int main() {
  // ID3v2.3: plain big-endian frame sizes, Latin-1 text, legacy TYER date.
  expect(meta::read_tags("testaudio/alb_v23.mp3"), "alb_v23.mp3",
         "Long Way Round", "The Testtones", "Blue Skies", "Testtones, The",
         "2019", 3, 1);

  // ID3v2.4: sync-safe frame sizes, TDRC date, UTF-16 (BOM) album/album artist.
  expect(meta::read_tags("testaudio/alb_v24.mp3"), "alb_v24.mp3",
         "Café del Mar", "Iberia Ensemble", "Mediterráneo", "Ensemble Ibérico",
         "2021-05-04", 10, 2);

  // Vorbis comments (OGG) and the FLAC VORBIS_COMMENT block: same keys.
  const char* vorbis_files[] = {"testaudio/alb_ogg.ogg", "testaudio/alb_flac.flac"};
  for (const char* f : vorbis_files)
    expect(meta::read_tags(f), f, "Night Bus Reprise", "The Testtones",
           "Night Bus", "The Testtones", "2020", 10, 2);

  // Track/disc strings with a "/total" part and a group where only some
  // tracks carry an album artist: the reader must still report the fields.
  expect(meta::read_tags("testaudio/grp_n03_noalbumartist.mp3"),
         "grp_n03_noalbumartist.mp3", "Third Stop", "The Testtones", "Night Bus",
         "", "2020", 3, 0);
  expect(meta::read_tags("testaudio/grp_n10.mp3"), "grp_n10.mp3", "Tenth Stop",
         "The Testtones", "Night Bus", "The Testtones", "2020", 10, 0);

  // Untagged file: every field empty, numbers 0.
  expect(meta::read_tags("testaudio/t1.wav"), "t1.wav", "", "", "", "", "", 0, 0);

  std::printf(failures ? "\n%d FAILURE(S)\n" : "\nall passed\n", failures);
  return failures;
}
