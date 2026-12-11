// Tag writer tests for RELEASE_GOALS 0.3.0 §1: meta_write_tags() round-trips
// through meta_read_tags() on fixture copies, byte-level preservation of
// unknown frames / blocks / pictures, the size-neutral OGG surgical path,
// the growing path's re-pagination (verified by recomputing every page's
// Ogg CRC in-test), refusals of exotic or corrupt tags, and the atomic-write
// failure paths (read-only directory, mode preservation, no temp litter).
// Fixtures: testaudio/* (see make_*.py); alb_opus.ogg was generated with
//   ffmpeg -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=2" \
//        -c:a libopus -b:a 32k testaudio/alb_opus.ogg
// Build (from repo root):
//   g++ -std=c++17 testaudio/test_tagwrite.cpp src/metadata.cpp src/tagwrite.cpp \
//       $(pkg-config --cflags --libs glib-2.0) -o build/test_tagwrite
#include "src/meta_c.h"

#include <glib.h>

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;

static void check(bool ok, const std::string& what) {
  std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
  if (!ok) failures++;
}

static bool eq(const char* got, const char* want, const std::string& what) {
  bool ok = (got == NULL && want == NULL) ||
            (got && want && std::strcmp(got, want) == 0);
  if (!ok) {
    std::printf("      got %s, want %s\n", got ? got : "(null)",
                want ? want : "(null)");
  }
  return ok;
}

// ---------------------------------------------------------------------------
// Fixture plumbing
// ---------------------------------------------------------------------------

static std::vector<std::string> g_tmpdirs;

static std::string fixture_bytes(const std::string& name) {
  std::string path = "testaudio/" + name;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) { std::fprintf(stderr, "missing fixture %s\n", path.c_str()); std::exit(2); }
  std::string out;
  char buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

static void write_bytes(const std::string& path, const std::string& data) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) { std::fprintf(stderr, "cannot write %s\n", path.c_str()); std::exit(2); }
  if (!data.empty()) std::fwrite(data.data(), 1, data.size(), f);
  std::fclose(f);
}

static std::string read_bytes(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return std::string();
  std::string out;
  char buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

// Copy a fixture into a fresh temp dir; returns the destination path.
static std::string copy_fixture(const std::string& name) {
  char tmpl[] = "/tmp/cascara-tw-XXXXXX";
  char* dir = mkdtemp(tmpl);
  if (!dir) { std::fprintf(stderr, "mkdtemp failed\n"); std::exit(2); }
  g_tmpdirs.push_back(dir);
  std::string dst = std::string(dir) + "/" + name;
  write_bytes(dst, fixture_bytes(name));
  return dst;
}

static void cleanup_tmp() {
  for (const std::string& d : g_tmpdirs) {
    DIR* dp = opendir(d.c_str());
    if (dp) {
      struct dirent* e;
      while ((e = readdir(dp)) != NULL) {
        if (e->d_name[0] == '.' && (!e->d_name[1] ||
            (e->d_name[1] == '.' && !e->d_name[2]))) continue;
        ::unlink((d + "/" + e->d_name).c_str());
      }
      closedir(dp);
    }
    rmdir(d.c_str());
  }
}

static bool file_exists(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}

static bool contains(const std::string& hay, const std::string& needle) {
  return hay.find(needle) != std::string::npos;
}

static int count_occurrences(const std::string& hay, const std::string& needle) {
  int n = 0;
  size_t pos = 0;
  while ((pos = hay.find(needle, pos)) != std::string::npos) { ++n; pos += needle.size(); }
  return n;
}

// ---------------------------------------------------------------------------
// Ogg page walking + CRC (test-local, independent of the writer's internals)
// ---------------------------------------------------------------------------

struct TPage {
  size_t off;
  uint8_t htype;
  long long granule;
  uint32_t seq;
  size_t pay_off;
  size_t pay_len;
  size_t total;
};

static long long le_bytes(const std::string& d, size_t off, int n) {
  long long v = 0;
  for (int i = 0; i < n; ++i)
    v |= static_cast<long long>(static_cast<unsigned char>(d[off + i])) << (8 * i);
  return v;
}

static bool walk_pages(const std::string& d, std::vector<TPage>* out) {
  out->clear();
  size_t off = 0;
  while (off + 27 <= d.size()) {
    if (d.compare(off, 4, "OggS") != 0) return false;
    TPage p;
    p.off = off;
    p.htype = static_cast<uint8_t>(d[off + 5]);
    uint64_t g = 0;
    for (int i = 0; i < 8; ++i)
      g |= static_cast<uint64_t>(static_cast<unsigned char>(d[off + 6 + i])) << (8 * i);
    p.granule = static_cast<long long>(g); // signed granule positions are legal
    p.seq = static_cast<uint32_t>(le_bytes(d, off + 18, 4));
    size_t nsegs = static_cast<unsigned char>(d[off + 26]);
    size_t pay_off = off + 27 + nsegs;
    size_t total = 0;
    for (size_t i = 0; i < nsegs; ++i) total += static_cast<unsigned char>(d[off + 27 + i]);
    if (pay_off + total > d.size()) return false;
    p.pay_off = pay_off;
    p.pay_len = total;
    p.total = pay_off + total - off;
    out->push_back(p);
    off = pay_off + total;
  }
  return off == d.size() && !out->empty();
}

// Ogg CRC-32 (poly 0x04c11db7, MSB-first, init 0, no final XOR).
static uint32_t ogg_crc(const std::string& d, size_t off, size_t len) {
  uint32_t table[256];
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t r = i << 24;
    for (int j = 0; j < 8; ++j)
      r = (r & 0x80000000u) ? ((r << 1) ^ 0x04c11db7u) : (r << 1);
    table[i] = r;
  }
  uint32_t crc = 0;
  for (size_t i = 0; i < len; ++i)
    crc = (crc << 8) ^ table[((crc >> 24) ^ static_cast<unsigned char>(d[off + i])) & 0xFF];
  return crc;
}

// Verify every page's CRC field against a fresh computation.
static bool all_page_crcs_ok(const std::string& d, const std::string& what) {
  std::vector<TPage> pages;
  if (!walk_pages(d, &pages)) { check(false, what + ": page walk"); return false; }
  bool ok = true;
  for (const TPage& p : pages) {
    std::string copy = d.substr(p.off, p.total);
    copy[22] = copy[23] = copy[24] = copy[25] = 0;
    uint32_t want = ogg_crc(copy, 0, copy.size());
    uint32_t got = static_cast<uint32_t>(le_bytes(d, p.off + 22, 4));
    if (want != got) { ok = false; break; }
  }
  check(ok, what + ": every page CRC valid");
  return ok;
}

// ---------------------------------------------------------------------------
// ID3 helpers
// ---------------------------------------------------------------------------

static long long synchsafe(const std::string& d, size_t off) {
  long long v = 0;
  for (int i = 0; i < 4; ++i) v = (v << 7) | (d[off + i] & 0x7F);
  return v;
}

static void put_synchsafe(std::string& d, size_t off, long long v) {
  for (int i = 3; i >= 0; --i) d[off + i] = static_cast<char>(v & 0x7F), v >>= 7;
}

static std::string utf16le(const std::string& ascii) {
  std::string out;
  for (char c : ascii) { out.push_back(c); out.push_back('\0'); }
  return out;
}

// ---------------------------------------------------------------------------
// The tests
// ---------------------------------------------------------------------------

// Build an ID3v2 header byte by byte: a string literal with embedded NULs
// is truncated by strlen (std::string(const char*) stops at the first NUL),
// so the craft files below cannot use literals for their headers.
static std::string id3_hdr(int ver, int flags, long long ts) {
  std::string h;
  h += "ID3";
  h += static_cast<char>(ver);
  h += '\0';
  h += static_cast<char>(flags);
  for (int i = 3; i >= 0; --i)
    h += static_cast<char>((ts >> (7 * i)) & 0x7F);
  return h;
}

// Convenience builder: NULL (default) = untouched, "" = clear, else write.
static MetaTagChanges ch(const char* title = NULL, const char* artist = NULL,
                         const char* album = NULL, const char* album_artist = NULL,
                         const char* track = NULL, const char* disc = NULL,
                         const char* date = NULL, const char* genre = NULL,
                         const char* comment = NULL) {
  MetaTagChanges c = {};
  c.title = title;
  c.artist = artist;
  c.album = album;
  c.album_artist = album_artist;
  c.track = track;
  c.disc = disc;
  c.date = date;
  c.genre = genre;
  c.comment = comment;
  return c;
}

int main() {
  // -- 1. MP3 ID3v2.4 full round-trip ---------------------------------------
  {
    std::string p = copy_fixture("alb_v24.mp3");
    std::string before = read_bytes(p);
    MetaTagChanges c = ch("Caf\xe2\x80\x99 del Mar II", "Iberia Ensemble",
                          "Mediterr\xe2\x80\xa1neo", "Ensemble Nueve",
                          "7/12", "2", "2024-05-06", "Ambient",
                          "recorded live @ Sala Rex");
    MetaTagWriteResult r = meta_write_tags(p.c_str(), &c);
    check(r == CASCARA_TAGWRITE_OK, std::string("v24 write OK (") +
          meta_write_errstr(r) + ")");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.title, "Caf\xe2\x80\x99 del Mar II", "v24 title round-trip (UTF-16 encoded)") &&
          eq(t.artist, "Iberia Ensemble", "v24 artist") &&
          eq(t.album, "Mediterr\xe2\x80\xa1neo", "v24 album") &&
          eq(t.album_artist, "Ensemble Nueve", "v24 album_artist") &&
          eq(t.date, "2024-05-06", "v24 date") &&
          t.track == 7 && t.disc == 2, "v24 track/disc parsed");
    check(eq(t.comment, "recorded live @ Sala Rex", "v24 COMM"),
          "v24 comment round-trip (COMM text, NUL-terminated)");
    std::string after = read_bytes(p);
    check(contains(after, "TCON") && contains(after, "COMM"),
          "v24 genre/comment frames written (TCON/COMM present)");
    check(count_occurrences(after.substr(0, 10 + synchsafe(after, 6)), "TIT2") == 1,
          "v24 no duplicate TIT2");
    check(count_occurrences(after.substr(0, 10 + synchsafe(after, 6)), "TDRC") == 1 &&
          !contains(after.substr(0, 10 + synchsafe(after, 6)), "TYER"),
          "v24 exactly one TDRC, no TYER");
    meta_tags_free(&t);
    std::string after_null = read_bytes(p);
    check(meta_write_tags(p.c_str(), NULL) == CASCARA_TAGWRITE_OK, "NULL changes = no-op OK");
    check(read_bytes(p) == after_null, "NULL changes left file byte-identical");
  }

  // -- 1b. Comment read-back in every container -----------------------------
  // The tag editor (RELEASE_GOALS 0.3.0 §2) prefills its Comment field from
  // meta_read_tags, so COMM (ID3) and COMMENT (Vorbis) must come back the
  // way the writers emit them.
  {
    std::string p = copy_fixture("alb_ogg.ogg");
    MetaTagChanges c = ch(NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                          "first take, no retakes");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK,
          "ogg comment write OK");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.comment, "first take, no retakes", "ogg COMMENT"),
          "ogg comment round-trip (COMMENT key)");
    meta_tags_free(&t);
  }
  {
    std::string p = copy_fixture("alb_flac.flac");
    MetaTagChanges c = ch(NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                          "engineer's note");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK,
          "flac comment write OK");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.comment, "engineer's note", "flac COMMENT"),
          "flac comment round-trip (COMMENT key)");
    meta_tags_free(&t);
  }

  // -- 2. MP3 ID3v2.3: date frame is TYER, TDRC removed ----------------------
  {
    std::string p = copy_fixture("alb_v23.mp3");
    MetaTagChanges c = ch("Tercer Tema", NULL, NULL, NULL, NULL, NULL, "1999");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "v23 write OK");
    std::string after = read_bytes(p);
    std::string tagregion = after.substr(0, 10 + synchsafe(after, 6));
    check(contains(tagregion, "TYER") && !contains(tagregion, "TDRC"),
          "v23 wrote TYER, removed TDRC");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.title, "Tercer Tema", "v23 title") && eq(t.date, "1999", "v23 date via TYER"),
          "v23 round-trip");
    check(after[3] == 3, "v23 version byte preserved");
    meta_tags_free(&t);
  }

  // -- 3. RVA2 survives a title edit ------------------------------------------
  {
    std::string p = copy_fixture("rg_v24_rva2.mp3");
    MetaTags t0 = {};
    meta_read_tags(p.c_str(), &t0);
    bool had = t0.rg_has_gain;
    double g0 = t0.rg_gain_db;
    meta_tags_free(&t0);
    MetaTagChanges c = ch("Edited Title");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "rg file write OK");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(t.rg_has_gain == had && std::fabs(t.rg_gain_db - g0) < 0.001,
          "RVA2 gain preserved after title edit");
    std::string after = read_bytes(p);
    check(contains(after, "RVA2"), "RVA2 frame still present");
    check(eq(t.title, "Edited Title", "rg file title edited"), "title edit applied");
    meta_tags_free(&t);
  }

  // -- 4. APIC + TSSE + duration survive a title edit -------------------------
  {
    std::string p = copy_fixture("cov_mp3.mp3");
    char* mime0 = NULL; char* cov0 = NULL;
    meta_read_cover(p.c_str(), &mime0, &cov0);
    double dur0 = meta_duration_seconds(p.c_str());
    MetaTagChanges c = ch("Cover Edited");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "cover file write OK");
    char* mime1 = NULL; char* cov1 = NULL;
    meta_read_cover(p.c_str(), &mime1, &cov1);
    check(cov0 && cov1 && std::strcmp(cov0, cov1) == 0 &&
          mime0 && mime1 && std::strcmp(mime0, mime1) == 0,
          "APIC cover byte-identical after title edit");
    std::string after = read_bytes(p);
    check(contains(after, "APIC") && contains(after, "TSSE"),
          "APIC and unknown TSSE frame preserved");
    check(meta_duration_seconds(p.c_str()) == dur0,
          "duration unchanged after tag edit");
    g_free(cov0); g_free(mime0); g_free(cov1); g_free(mime1);
  }

  // -- 5. RVA2 + APIC + TXXX in one file survive a title edit (DoD bullet) ----
  {
    // Build the combined fixture in-test: cov_mp3's tag + the RVA2 frame
    // from rg_v24_rva2.mp3 + a handcrafted TXXX frame.
    std::string cov = fixture_bytes("cov_mp3.mp3");
    std::string rg = fixture_bytes("rg_v24_rva2.mp3");
    long long cov_tag = synchsafe(cov, 6);
    // Trim trailing padding zeros from cov's frame region: appended RVA2/TXXX
    // frames must sit directly after the last real frame, or the padding ends
    // the frame walk for readers and writers alike.
    size_t cov_frames = (size_t)cov_tag;
    while (cov_frames > 0 && cov[10 + cov_frames - 1] == '\0') cov_frames--;
    char cov_ver = cov[3]; // the combined tag uses cov_mp3's ID3 version
    // Locate the RVA2 frame in the rg file (v2.4: synchsafe sizes).
    std::string rva2_body, rva2_flags;
    {
      size_t off = 10, tag_end = 10 + synchsafe(rg, 6);
      while (off + 10 <= (size_t)tag_end && rg[off] != '\0') {
        long long fsz = synchsafe(rg, off + 4);
        if (rg.compare(off, 4, "RVA2") == 0) {
          rva2_body = rg.substr(off + 10, (size_t)fsz);
          rva2_flags = rg.substr(off + 8, 2);
          break;
        }
        off += 10 + (size_t)fsz;
      }
    }
    bool have_rva2 = !rva2_body.empty();
    // Re-encode the RVA2 frame under the combined tag's version.
    std::string rva2 = "RVA2";
    if (cov_ver >= 4) {
      for (int i = 3; i >= 0; --i)
        rva2.push_back(static_cast<char>((rva2_body.size() >> (7 * i)) & 0x7F));
    } else {
      long long sz = (long long)rva2_body.size();
      for (int i = 3; i >= 0; --i) rva2.push_back(static_cast<char>((sz >> (8 * i)) & 0xFF));
    }
    rva2 += rva2_flags;
    rva2 += rva2_body;
    // Handcrafted TXXX frame (UTF-16 body, size per the combined version).
    std::string txxx_body;
    txxx_body.push_back('\x01');
    txxx_body += "\xFF\xFE";
    txxx_body += utf16le("TxxxDesc");
    txxx_body.push_back(0); txxx_body.push_back(0); // UTF-16 separator
    txxx_body += "\xFF\xFE";
    txxx_body += utf16le("custom value");
    std::string txxx = "TXXX";
    if (cov_ver >= 4) {
      for (int i = 3; i >= 0; --i)
        txxx.push_back(static_cast<char>((txxx_body.size() >> (7 * i)) & 0x7F));
    } else {
      long long sz = (long long)txxx_body.size();
      for (int i = 3; i >= 0; --i) txxx.push_back(static_cast<char>((sz >> (8 * i)) & 0xFF));
    }
    txxx.push_back(0); txxx.push_back(0); // flags
    txxx += txxx_body;

    std::string combined = "ID3";
    combined.push_back(cov_ver);
    combined.push_back('\0');
    combined.push_back('\0');
    long long new_size = (long long)cov_frames + rva2.size() + txxx.size();
    for (int i = 3; i >= 0; --i) combined.push_back(static_cast<char>((new_size >> (7 * i)) & 0x7F));
    combined += cov.substr(10, cov_frames);
    combined += rva2;
    combined += txxx;
    combined += cov.substr(10 + (size_t)cov_tag); // audio
    std::string p = copy_fixture("alb_v24.mp3"); // placeholder path
    write_bytes(p, combined);
    check(have_rva2, "combined fixture has RVA2 frame");

    MetaTags t0 = {};
    meta_read_tags(p.c_str(), &t0);
    bool rg_ok = t0.rg_has_gain;
    double g0 = t0.rg_gain_db;
    meta_tags_free(&t0);
    char* m0 = NULL; char* c0 = NULL;
    meta_read_cover(p.c_str(), &m0, &c0);
    check(rg_ok && c0 != NULL, "combined fixture reads RVA2 gain + cover");

    MetaTagChanges c = ch("All Three Edit");
    int rc5 = meta_write_tags(p.c_str(), &c);
    if (rc5 != CASCARA_TAGWRITE_OK)
      std::printf("combined write rc=%d: %s\n", rc5,
                  meta_write_errstr((MetaTagWriteResult)rc5));
    check(rc5 == CASCARA_TAGWRITE_OK, "combined write OK");
    std::string after = read_bytes(p);
    check(contains(after, "RVA2") && contains(after, "APIC") && contains(after, "TXXX"),
          "RVA2 + APIC + TXXX all survive title edit");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(t.rg_has_gain == rg_ok && std::fabs(t.rg_gain_db - g0) < 0.001,
          "combined: gain intact");
    char* m1 = NULL; char* c1 = NULL;
    meta_read_cover(p.c_str(), &m1, &c1);
    check(c0 && c1 && std::strcmp(c0, c1) == 0, "combined: cover intact");
    check(eq(t.title, "All Three Edit", "combined: title edited"), "combined: title");
    meta_tags_free(&t);
    g_free(m0); g_free(c0); g_free(m1); g_free(c1);
  }

  // -- 6. Synthesize a tag for an untagged MP3 --------------------------------
  {
    std::string mp3 = fixture_bytes("alb_v23.mp3");
    long long ts = synchsafe(mp3, 6);
    std::string untagged = mp3.substr(10 + (size_t)ts);
    // alb_v23.mp3 stacks a second ID3 tag after the first; strip them all so
    // the untagged fixture really has no tag left.
    while (untagged.size() >= 10 && untagged.compare(0, 3, "ID3") == 0) {
      long long ts2 = synchsafe(untagged, 6);
      if (10 + (size_t)ts2 > untagged.size()) break;
      untagged = untagged.substr(10 + (size_t)ts2);
    }
    std::string p = copy_fixture("alb_v23.mp3");
    write_bytes(p, untagged);
    MetaTags t0 = {};
    meta_read_tags(p.c_str(), &t0);
    check(t0.title == NULL && t0.artist == NULL, "untagged file reads empty");
    meta_tags_free(&t0);
    MetaTagChanges c = ch("Fresh", "Nobody", "Nowhere");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "synthesize write OK");
    std::string after = read_bytes(p);
    check(after.compare(0, 3, "ID3") == 0 && after[3] == 3, "synthesized v2.3 tag");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.title, "Fresh", "synth title") && eq(t.artist, "Nobody", "synth artist") &&
          eq(t.album, "Nowhere", "synth album"), "synth round-trip");
    check(after.substr(after.size() - untagged.size()) == untagged,
          "synth: audio bytes verbatim");
    meta_tags_free(&t);
  }

  // -- 7. Refusals: v2.2, unsync flag, ext header -----------------------------
  {
    std::string p = copy_fixture("alb_v24.mp3");
    std::string v22 = id3_hdr(2, 0x00, 0);
    v22 += "\x00\x00\x00\x00"; // synchsafe size 0
    v22 += "junkjunk";
    write_bytes(p, v22);
    std::string before = read_bytes(p);
    MetaTagChanges c = ch("X");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_REFUSED,
          "v2.2 tag refused");
    check(read_bytes(p) == before, "v2.2 refusal left file untouched");

    std::string unsync = id3_hdr(3, 0x80, 0);
    unsync += "\x00\x00\x00\x00";
    unsync += "junkjunk";
    write_bytes(p, unsync);
    before = read_bytes(p);
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_REFUSED,
          "unsynchronisation flag refused");
    check(read_bytes(p) == before, "unsync refusal left file untouched");

    std::string ext = id3_hdr(4, 0x40, 0);
    ext += "\x00\x00\x00\x00";
    ext += "junkjunk";
    write_bytes(p, ext);
    before = read_bytes(p);
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_REFUSED,
          "extended header flag refused");
    check(read_bytes(p) == before, "ext refusal left file untouched");
  }

  // -- 8. Corrupt: oversized tag size ------------------------------------------
  {
    std::string p = copy_fixture("alb_v24.mp3");
    std::string bad = id3_hdr(3, 0x00, 268435455);
    bad += "\x7F\x7F\x7F\x7F"; // synchsafe 268435455 > file size
    bad += "junk";
    write_bytes(p, bad);
    std::string before = read_bytes(p);
    MetaTagChanges c = ch("X");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_CORRUPT,
          "oversized tag size = corrupt");
    check(read_bytes(p) == before, "corrupt file left untouched");
  }

  // -- 9. OGG size-neutral surgical edit ---------------------------------------
  {
    std::string p = copy_fixture("alb_ogg.ogg");
    std::string before = read_bytes(p);
    std::vector<TPage> pb;
    check(walk_pages(before, &pb), "alb_ogg page walk (before)");
    // Locate the comment packet to know which payload region may change.
    size_t cmagic = before.find("\x03vorbis");
    check(cmagic != std::string::npos, "alb_ogg has comment packet");
    // Parse its size: magic(7) vlen(4) vendor cnt(4) entries.
    size_t pos = cmagic + 7;
    long long vlen = le_bytes(before, pos, 4); pos += 4 + vlen;
    long long cnt = le_bytes(before, pos, 4); pos += 4;
    for (long long i = 0; i < cnt; ++i) {
      long long len = le_bytes(before, pos, 4); pos += 4 + len;
    }
    // The fixture packet ends with a 0x01 terminator byte; the writer's
    // surgical padding zeroes it, so the "rest of page" comparison must start
    // after the full packet, not after the parsed entries.
    if (pos < before.size() && before[pos] == '\x01') pos += 1;
    // The fixture packet ends with a 0x01 terminator; the writer pads
    // it out, so the "rest of page" comparison starts after it.
    if (pos < before.size() && before[pos] == '\x01') pos += 1;
    size_t cmt_size = pos - cmagic;
    // Which page holds it?
    int cpage = -1;
    for (size_t i = 0; i < pb.size(); ++i)
      if (cmagic >= pb[i].pay_off && cmagic < pb[i].pay_off + pb[i].pay_len) { cpage = (int)i; break; }

    // alb_ogg's comment packet carries no padding, so the surgical (in-place)
    // path needs new <= old size: keep values short or equal.
    MetaTagChanges c = ch("Nit", "Test", "Nite", "Test",
                          "11/12", "2", "2021", "Jazz", "ok");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "ogg write OK");
    std::string after = read_bytes(p);
    check(after.size() == before.size(), "surgical edit kept file size");
    std::vector<TPage> pa;
    check(walk_pages(after, &pa) && pa.size() == pb.size(), "page count unchanged");
    bool granules_same = true, others_same = true, comment_page_rest_same = true;
    for (size_t i = 0; i < pb.size() && i < pa.size(); ++i) {
      if (pb[i].granule != pa[i].granule || pb[i].htype != pa[i].htype) granules_same = false;
      if ((int)i != cpage) {
        if (before.compare(pb[i].off, pb[i].total, after, pa[i].off, pa[i].total) != 0)
          others_same = false;
      } else {
        // header identical except CRC; payload identical except comment region
        std::string h0 = before.substr(pb[i].off, pb[i].pay_off - pb[i].off);
        std::string h1 = after.substr(pa[i].off, pa[i].pay_off - pa[i].off);
        for (int k = 22; k < 26; ++k) { h0[k] = 'x'; h1[k] = 'x'; }
        if (h0 != h1) others_same = false;
        size_t cstart = cmagic - pb[i].pay_off; // comment starts at payload offset
        std::string r0 = before.substr(pb[i].pay_off + cstart + cmt_size,
                                       pb[i].pay_len - cstart - cmt_size);
        std::string r1 = after.substr(pa[i].pay_off + cstart + cmt_size,
                                      pa[i].pay_len - cstart - cmt_size);
        if (r0 != r1) comment_page_rest_same = false;
      }
    }
    check(granules_same, "surgical edit preserved page granules/flags");
    check(others_same, "surgical edit left all other pages byte-identical");
    check(comment_page_rest_same, "surgical edit touched only the comment bytes");
    all_page_crcs_ok(after, "surgically edited file");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.title, "Nit", "ogg title") &&
          eq(t.artist, "Test", "ogg artist") &&
          eq(t.album, "Nite", "ogg album") &&
          eq(t.album_artist, "Test", "ogg albumartist") &&
          eq(t.date, "2021", "ogg date") && t.track == 11 && t.disc == 2,
          "ogg full round-trip");
    check(contains(after, "GENRE=Jazz") && contains(after, "COMMENT=ok"),
          "ogg genre/comment written in UPPER_CASE=form");
    meta_tags_free(&t);
  }

  // -- 10. OGG growing edit re-pages correctly ----------------------------------
  {
    std::string p = copy_fixture("cov_ogg_plain.ogg");
    std::string before = read_bytes(p);
    MetaTags t0 = {};
    meta_read_tags(p.c_str(), &t0);
    std::string artist0 = t0.artist ? t0.artist : "";
    double dur0 = meta_duration_seconds(p.c_str());
    meta_tags_free(&t0);
    std::string big(2000, 'x');
    big.replace(0, 11, "Blue Heron ");
    MetaTagChanges c = ch(big.c_str());
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "ogg grow write OK");
    std::string after = read_bytes(p);
    check(after.size() > before.size(), "grow edit enlarged the file");
    all_page_crcs_ok(after, "grown file");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(t.title && t.title == big, "grown: 2000-char title round-trip");
    check(eq(t.artist, artist0.c_str(), "grown: artist preserved"), "grown artist");
    if (dur0 > 0)
      check(meta_duration_seconds(p.c_str()) == dur0, "grown: duration unchanged");
    meta_tags_free(&t);
    // Second write of the same value: packet now fits exactly -> surgical,
    // size stable.
    std::string size1 = std::to_string(after.size());
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "second grow write OK");
    check(std::to_string(read_bytes(p).size()) == size1, "second write size-stable");
    meta_tags_free(&t);
  }

  // -- 11. OGG picture survives an artist edit (DoD bullet) ---------------------
  {
    std::string p = copy_fixture("cov_ogg.ogg");
    char* m0 = NULL; char* c0 = NULL;
    meta_read_cover(p.c_str(), &m0, &c0);
    check(c0 != NULL, "cov_ogg has cover before edit");
    MetaTagChanges c = ch(NULL, "Blue Heron Quintet");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "ogg picture file write OK");
    char* m1 = NULL; char* c1 = NULL;
    meta_read_cover(p.c_str(), &m1, &c1);
    check(c0 && c1 && std::strcmp(c0, c1) == 0,
          "picture byte-identical after artist edit");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.artist, "Blue Heron Quintet", "picture file artist"), "artist edited");
    all_page_crcs_ok(read_bytes(p), "picture file pages valid");
    meta_tags_free(&t);
    g_free(m0); g_free(c0); g_free(m1); g_free(c1);
  }

  // -- 12. OGG clear field -------------------------------------------------------
  {
    std::string p = copy_fixture("alb_ogg.ogg");
    MetaTagChanges c = ch();
    c.artist = ""; // clear
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "ogg clear write OK");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check((t.artist == NULL || t.artist[0] == '\0') && t.title != NULL,
          "ogg artist cleared, title kept");
    meta_tags_free(&t);
  }

  // -- 13. OGG crafted-corrupt rejections ----------------------------------------
  {
    std::string p = copy_fixture("alb_ogg.ogg");
    // Truncated page: header claims 10 segments but the file ends.
    std::string trunc = "OggS\x00\x02";
    trunc += "\x00\x00\x00\x00\x00\x00\x00\x00"; // granule
    trunc += "\x01\x00\x00\x00";                  // serial
    trunc += "\x00\x00\x00\x00";                  // seq
    trunc += "\x00\x00\x00\x00";                  // crc
    trunc += "\x0A";                              // nsegs = 10 (lies)
    write_bytes(p, trunc);
    std::string before = read_bytes(p);
    MetaTagChanges c = ch("X");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_CORRUPT,
          "truncated ogg page = corrupt");
    check(read_bytes(p) == before, "corrupt ogg untouched");

    // No comment packet: ident page + audio page only.
    auto mkpage = [](uint8_t htype, const std::string& payload) {
      std::string pg = "OggS\x00";
      pg.push_back(htype);
      pg += "\x00\x00\x00\x00\x00\x00\x00\x00";
      pg += "\x01\x00\x00\x00";
      pg += "\x00\x00\x00\x00";
      pg += "\x00\x00\x00\x00";
      pg.push_back(static_cast<char>(payload.size() < 255 ? payload.size() : 255));
      pg += payload;
      return pg;
    };
    std::string ident = "\x01vorbis";
    ident += std::string(23, '\0');
    std::string nocomment = mkpage(0x02, ident) + mkpage(0x04, std::string(9, 'a'));
    write_bytes(p, nocomment);
    before = read_bytes(p);
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_CORRUPT,
          "ogg without comment packet = corrupt");
    check(read_bytes(p) == before, "commentless ogg untouched");
  }

  // -- 14. FLAC round-trip --------------------------------------------------------
  {
    std::string p = copy_fixture("alb_flac.flac");
    MetaTagChanges c = ch("Caf\xe2\x80\x99 del Mar II", "Iberia Ensemble",
                          "Mediterr\xe2\x80\xa1neo", "Ensemble Nueve",
                          "7/12", "2", "2024-05-06", "Ambient", "flac note");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "flac write OK");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.title, "Caf\xe2\x80\x99 del Mar II", "flac title (UTF-8)") &&
          eq(t.artist, "Iberia Ensemble", "flac artist") &&
          eq(t.album, "Mediterr\xe2\x80\xa1neo", "flac album") &&
          eq(t.album_artist, "Ensemble Nueve", "flac albumartist") &&
          eq(t.date, "2024-05-06", "flac date") && t.track == 7 && t.disc == 2,
          "flac full round-trip");
    std::string after = read_bytes(p);
    check(contains(after, "GENRE=Ambient") && contains(after, "COMMENT=flac note"),
          "flac genre/comment written");
    meta_tags_free(&t);
  }

  // -- 15. FLAC picture block survives an album edit ------------------------------
  {
    std::string p = copy_fixture("cov_flac.flac");
    char* m0 = NULL; char* c0 = NULL;
    meta_read_cover(p.c_str(), &m0, &c0);
    check(c0 != NULL, "cov_flac has picture block");
    MetaTagChanges c = ch(NULL, NULL, "Covered Album");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "flac picture write OK");
    char* m1 = NULL; char* c1 = NULL;
    meta_read_cover(p.c_str(), &m1, &c1);
    check(c0 && c1 && std::strcmp(c0, c1) == 0,
          "FLAC PICTURE block byte-identical after album edit");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.album, "Covered Album", "flac album edited"), "flac album edited");
    meta_tags_free(&t);
    g_free(m0); g_free(c0); g_free(m1); g_free(c1);
  }

  // -- 16. FLAC without a comment block gets one inserted --------------------------
  {
    std::string flac = fixture_bytes("alb_flac.flac");
    // Surgery: rebuild the file without its VORBIS_COMMENT block.
    std::string out = "fLaC";
    size_t off = 4;
    size_t audio_off = flac.size();
    std::vector<std::string> blocks;
    while (off + 4 <= flac.size()) {
      uint8_t hdr = static_cast<uint8_t>(flac[off]);
      long long len = (flac[off + 1] << 16) | (flac[off + 2] << 8) | flac[off + 3];
      if (off + 4 + len > flac.size()) break;
      if ((hdr & 0x7F) != 4) blocks.push_back(flac.substr(off, 4 + (size_t)len));
      off += 4 + (size_t)len;
      if (hdr & 0x80) { audio_off = off; break; }
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
      std::string b = blocks[i];
      b[0] = static_cast<char>((i + 1 == blocks.size() ? 0x80 : 0) |
                               (static_cast<uint8_t>(b[0]) & 0x7F));
      out += b;
    }
    out += flac.substr(audio_off);
    std::string p = copy_fixture("alb_flac.flac");
    write_bytes(p, out);
    MetaTags t0 = {};
    meta_read_tags(p.c_str(), &t0);
    check(t0.title == NULL, "commentless FLAC reads empty");
    meta_tags_free(&t0);
    MetaTagChanges c = ch("Inserted");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "flac insert write OK");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.title, "Inserted", "flac inserted-comment round-trip"), "flac insert");
    std::string after = read_bytes(p);
    // Block list: STREAMINFO then the new VORBIS_COMMENT.
    check(static_cast<uint8_t>(after[4]) == 0 && static_cast<uint8_t>(after[4 + 4 + ((after[5] << 16) | (after[6] << 8) | after[7])]) == 4,
          "inserted block sits after STREAMINFO with type 4");
    check(after.substr(after.size() - flac.size() + audio_off) == flac.substr(audio_off),
          "flac audio frames verbatim");
    meta_tags_free(&t);
  }

  // -- 17. FLAC corrupt (truncated block) -------------------------------------------
  {
    std::string p = copy_fixture("alb_flac.flac");
    std::string flac = read_bytes(p);
    write_bytes(p, flac.substr(0, 12)); // mid-block truncation
    std::string before = read_bytes(p);
    MetaTagChanges c = ch("X");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_CORRUPT,
          "truncated FLAC block = corrupt");
    check(read_bytes(p) == before, "corrupt FLAC untouched");
  }

  // -- 18. Opus: OpusTags packet via the shared path --------------------------------
  {
    std::string p = copy_fixture("alb_opus.ogg");
    std::string before = read_bytes(p);
    check(contains(before, "OpusHead") && contains(before, "OpusTags"),
          "opus fixture has OpusHead/OpusTags");
    MetaTagChanges c = ch("Opus Title", "Opus Artist", "Opus Album",
                          "Opus AA", "3", "1", "2024", "Electronic", "opus note");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "opus write OK");
    std::string after = read_bytes(p);
    all_page_crcs_ok(after, "opus file");
    check(contains(after, "OpusHead"), "OpusHead packet preserved");
    check(contains(before, "libopus") == contains(after, "libopus"),
          "OpusTags vendor string preserved");
    MetaTags t = {};
    meta_read_tags(p.c_str(), &t);
    check(eq(t.title, "Opus Title", "opus title via OpusTags reader path") &&
          eq(t.artist, "Opus Artist", "opus artist") && t.track == 3 && t.disc == 1,
          "opus round-trip through meta_read_tags");
    meta_tags_free(&t);
  }

  // -- 19. Unsupported + unreadable --------------------------------------------------
  {
    std::string p = copy_fixture("t1.wav");
    std::string before = read_bytes(p);
    MetaTagChanges c = ch("X");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_UNSUPPORTED,
          "WAV = unsupported");
    check(read_bytes(p) == before, "unsupported file untouched");

    std::string empty_p = copy_fixture("alb_v24.mp3");
    write_bytes(empty_p, std::string());
    check(meta_write_tags(empty_p.c_str(), &c) == CASCARA_TAGWRITE_ERR_UNSUPPORTED,
          "empty file = unsupported");

    check(meta_write_tags("/tmp/cascara-tw-does-not-exist/x.mp3", &c) ==
              CASCARA_TAGWRITE_ERR_READ, "missing file = read error");
  }

  // -- 20. Atomic-write failure paths --------------------------------------------------
  if (geteuid() != 0) {
    char tmpl[] = "/tmp/cascara-tw-ro-XXXXXX";
    char* dir = mkdtemp(tmpl);
    g_tmpdirs.push_back(dir);
    std::string p = std::string(dir) + "/locked.mp3";
    write_bytes(p, fixture_bytes("alb_v24.mp3"));
    std::string before = read_bytes(p);
    chmod(dir, 0500); // read-only directory: mkstemp must fail
    MetaTagChanges c = ch("Nope");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_ERR_IO,
          "read-only dir = IO error");
    check(read_bytes(p) == before, "read-only dir: original untouched");
    DIR* dp = opendir(dir);
    bool litter = false;
    if (dp) {
      struct dirent* e;
      while ((e = readdir(dp)) != NULL)
        if (contains(e->d_name, ".cascara-tagwrite-")) litter = true;
      closedir(dp);
    }
    check(!litter, "failed write left no temp litter");
    chmod(dir, 0700);
  } else {
    std::printf("SKIP  read-only dir test (running as root)\n");
  }

  // -- 21. Mode preservation -------------------------------------------------------------
  {
    std::string p = copy_fixture("alb_v24.mp3");
    chmod(p.c_str(), 0640);
    MetaTagChanges c = ch("Mode Check");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "mode-test write OK");
    struct stat st;
    stat(p.c_str(), &st);
    check((st.st_mode & 07777) == 0640, "file mode preserved across atomic write");
  }

  // -- 22. Idempotence ----------------------------------------------------------------------
  {
    std::string p = copy_fixture("alb_v24.mp3");
    MetaTagChanges c = ch("Same Title", "Same Artist");
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "idempotent write 1 OK");
    std::string first = read_bytes(p);
    check(meta_write_tags(p.c_str(), &c) == CASCARA_TAGWRITE_OK, "idempotent write 2 OK");
    check(read_bytes(p) == first, "second identical write is byte-stable");
  }

  cleanup_tmp();
  std::printf("\n%s (%d failures)\n", failures ? "FAILURES" : "all tag-write tests passed",
              failures);
  return failures ? 1 : 0;
}
