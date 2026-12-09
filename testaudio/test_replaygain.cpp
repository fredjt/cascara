// ReplayGain tag parsing for RELEASE_GOALS 0.2.0 §2 "ReplayGain": the RVA2
// frame (both identification forms), TXXX:ReplayGain (shibby style) and the
// TXXX:replaygain_* / Vorbis REPLAYGAIN_* keys, plus the resolution order
// (track over album, RVA2 over TXXX) and the peak-clipping guard. Fixtures
// come from testaudio/make_rg_fixtures.py.
// Build (from repo root):
//   g++ -std=c++17 testaudio/test_replaygain.cpp src/metadata.cpp \
//       $(pkg-config --cflags --libs glib-2.0) -o build/test_replaygain
#include "src/metadata.hpp"

#include <cmath>
#include <cstdio>
#include <string>

static int failures = 0;

static void check(bool ok, const std::string& what) {
  std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
  if (!ok) failures++;
}

static void expect_gain(const std::string& file, bool has, double gain_db,
                        double peak = 0) {
  meta::Tags t = meta::read_tags("testaudio/" + file);
  char buf[192];
  std::snprintf(buf, sizeof buf, "%s: gain %s%.3f dB (peak %.3f)",
                file.c_str(), has ? "" : "no ", t.rg_gain_db, t.rg_peak);
  check(t.rg_has_gain == has && std::fabs(t.rg_gain_db - gain_db) < 0.01 &&
            (!peak || std::fabs(t.rg_peak - peak) < 0.005),
        buf);
}

int main() {
  // RVA2 with the foobar2000 identifications: track gain wins over album.
  expect_gain("rg_v24_rva2.mp3", true, -6.0, 0.98);
  // The bare "track"/"album" identifications GStreamer's id3demux matches.
  expect_gain("rg_v24_rva2_bareid.mp3", true, -6.0, 0.98);
  // Album-only RVA2: the album fallback (0.1.0's loudnorm order).
  expect_gain("rg_v24_rva2_albumonly.mp3", true, -3.0, 0.95);
  // Positive gain with a peak: capped so the peak stays below 0 dBFS, the
  // same policy rgvolume/rglimiter apply (0.1.0 §1).
  expect_gain("rg_v24_rva2_boost.mp3", true, -20 * std::log10(0.99), 0.99);
  // Positive gain with no peak tag: no boost at all (rgvolume's policy).
  expect_gain("rg_v24_rva2_boost_nopeak.mp3", true, 0.0);
  // Negative gain needs no peak: applied as written (rgvolume probe 2026-12).
  expect_gain("rg_v24_txxx_legacy_nopeak.mp3", true, -9.0);
  // The shibby-style single TXXX frame: "<gain> dB / <peak>".
  expect_gain("rg_v24_txxx_shibby.mp3", true, -6.5, 0.98);
  // The legacy per-key TXXX frames: gain and peak arrive separately.
  expect_gain("rg_v24_txxx_legacy.mp3", true, -9.0, 0.99);
  // RVA2 outranks the TXXX fallback inside the same file.
  expect_gain("rg_v24_rva2_precedence.mp3", true, -6.0, 0.98);
  // Vorbis comments: FLAC block and Ogg page, same four keys.
  expect_gain("rg_flac_rg.flac", true, -6.0, 0.98);
  expect_gain("rg_ogg_rg.ogg", true, -6.0, 0.98);
  // Untagged files carry no gain: the toggle stays inert for them.
  expect_gain("alpha.wav", false, 0.0);
  expect_gain("alb_v24.mp3", false, 0.0);

  std::printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures;
}
