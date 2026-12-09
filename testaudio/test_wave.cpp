// Duration-reader validation for RELEASE_GOALS §5 "Test suite": the WAV
// RIFF fmt/data walk plus the "unknown" path. Fixture lengths are exact by
// construction (see the make scripts): 4 s @ 44.1 kHz, 60 s @ 22.05 kHz.
// Build (from repo root):
//   g++ -std=c++17 testaudio/test_wave.cpp src/metadata.cpp \
//       $(pkg-config --cflags --libs glib-2.0) -o build/test_wave
#include "src/metadata.hpp"

#include <cstdio>
#include <string>

static int failures = 0;

static void check(bool ok, const std::string& what) {
  std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
  if (!ok) failures++;
}

static void expect_dur(const std::string& file, double want) {
  double got = meta::duration_seconds(file);
  char buf[96];
  std::snprintf(buf, sizeof buf, "%s: duration %.2f == %.2f", file.c_str(), got, want);
  check(got > want - 0.01 && got < want + 0.01, buf);
}

int main() {
  expect_dur("testaudio/alpha.wav", 4.0);
  expect_dur("testaudio/beta.wav", 4.0);
  expect_dur("testaudio/gamma.wav", 4.0);
  expect_dur("testaudio/t1.wav", 4.0);
  expect_dur("testaudio/alpha60.wav", 60.0);
  expect_dur("testaudio/beta60.wav", 60.0);
  expect_dur("testaudio/gamma60.wav", 60.0);
  // Non-RIFF and missing files: the reader must say "unknown" rather than guess.
  check(meta::duration_seconds("testaudio/tiny.bmp") < 0, "tiny.bmp: duration < 0");
  // Fuzz regression (2026-12-09): an 8-byte "RIFF" + size stub used to read
  // the "WAVE" FourCC out of bounds (ASan heap-buffer-overflow in
  // duration_seconds, found by tests/fuzz_driver.c); the RIFF branch now
  // requires the full 12-byte header before comparing.
  check(meta::duration_seconds("testaudio/trunc_riff.wav") < 0,
        "trunc_riff.wav: duration < 0");
  check(meta::duration_seconds("testaudio/does_not_exist.wav") < 0,
        "missing file: duration < 0");
  std::printf(failures ? "\n%d FAILURE(S)\n" : "\nall passed\n", failures);
  return failures;
}
