// Test harness for meta::read_cover / meta::read_tags against the fixtures
// in testaudio/. Build (from repo root):
//   g++ -std=c++17 testaudio/test_cover.cpp src/metadata.cpp \
//       $(pkg-config --cflags --libs glib-2.0) -o build/test_cover
// This machine's gdk-pixbuf has no PNG/JPEG loader modules, so the embedded
// covers are BMP; the reader is container/format agnostic.
#include "src/metadata.hpp"

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

static int failures = 0;

static std::vector<unsigned char> slurp(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return std::vector<unsigned char>((std::istreambuf_iterator<char>(f)),
                                    std::istreambuf_iterator<char>());
}

static void check(bool ok, const std::string& what) {
  std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
  if (!ok) failures++;
}

static void expect_cover(const std::string& file, const std::string& coverfile) {
  std::vector<unsigned char> want = slurp(coverfile);
  meta::Cover c = meta::read_cover(file);
  check(c.mime == "image/bmp", file + ": mime == image/bmp (got '" + c.mime + "')");
  check(c.data == want, file + ": cover bytes identical to " + coverfile +
            " (got " + std::to_string(c.data.size()) + " of " +
            std::to_string(want.size()) + ")");
}

int main() {
  // Embedded BMP covers must round-trip byte-identically through all three
  // containers the reader supports.
  expect_cover("testaudio/cov_mp3.mp3", "testaudio/cover_blue.bmp");
  expect_cover("testaudio/cov_flac.flac", "testaudio/cover_blue.bmp");
  expect_cover("testaudio/cov_ogg.ogg", "testaudio/cover_blue.bmp");

  // Tracks without artwork report an empty cover.
  meta::Cover none = meta::read_cover("testaudio/t1.wav");
  check(none.empty(), "t1.wav: no cover");

  // read_tags regression: title/artist still parsed alongside the cover.
  struct { const char* file; const char* title; const char* artist; } tags[] = {
    {"testaudio/cov_mp3.mp3", "Blue Sky", "The Testtones"},
    {"testaudio/cov_flac.flac", "Deep Blue", "Flac Trio"},
    {"testaudio/cov_ogg.ogg", "Blue Horizon", "BMP Ensemble"},
  };
  for (auto& t : tags) {
    meta::Tags got = meta::read_tags(t.file);
    check(got.title == t.title,
          std::string(t.file) + ": title == '" + t.title + "' (got '" + got.title + "')");
    check(got.artist == t.artist,
          std::string(t.file) + ": artist == '" + t.artist + "' (got '" + got.artist + "')");
  }

  std::printf(failures ? "\n%d FAILURE(S)\n" : "\nall passed\n", failures);
  return failures;
}
