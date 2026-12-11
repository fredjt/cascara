// Cover-art write tests for RELEASE_GOALS 0.3.0 §2 "Cover-art management":
// meta_write_cover() set/remove round-trips through meta_read_cover() on
// fixture copies — the image bytes come back byte-identical ("as-is", no
// re-encode) for every written format (ID3v2.3, ID3v2.4, OGG Vorbis, Opus,
// FLAC), a set replaces an existing picture instead of stacking a second
// one, text tags and unknown frames/blocks survive both operations, the
// removal-from-a-pictureless-file no-op leaves the file byte-identical,
// non-JPEG/PNG and corrupt input is refused with the original untouched,
// and the atomic-write failure path behaves like the §1 writer's.
// Fixtures: testaudio/cover_png.png + cover_jpg.jpg (make_cover_fixtures.py,
// both 64x48), cov_mp3.mp3 / cov_ogg*.ogg / cov_flac.flac / alb_* (existing).
// Build (from repo root):
//   g++ -std=c++17 testaudio/test_coverwrite.cpp src/metadata.cpp src/tagwrite.cpp \
//       $(pkg-config --cflags --libs glib-2.0) -o build/test_coverwrite
#include "src/meta_c.h"

#include <glib.h>

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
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

// ---------------------------------------------------------------------------
// Fixture plumbing (same conventions as test_tagwrite.cpp)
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

static std::string copy_fixture(const std::string& name) {
  char tmpl[] = "/tmp/cascara-cw-XXXXXX";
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

static bool contains(const std::string& hay, const std::string& needle) {
  return hay.find(needle) != std::string::npos;
}

// ---------------------------------------------------------------------------
// base64 + cover-read helpers
// ---------------------------------------------------------------------------

static std::string b64_of(const std::string& bytes) {
  char* e = g_base64_encode(reinterpret_cast<const guchar*>(bytes.data()),
                            bytes.size());
  std::string s(e ? e : "");
  g_free(e);
  return s;
}

static std::string b64_to_str(const std::string& s) {
  if (s.empty()) return std::string();
  gsize n = 0;
  guchar* raw = g_base64_decode(s.c_str(), &n);
  std::string out;
  if (raw) { out.assign(reinterpret_cast<char*>(raw), n); g_free(raw); }
  return out;
}

struct Cover {
  bool present = false;
  std::string mime;
  std::string data;
};

static Cover read_cover(const std::string& path) {
  Cover c;
  char* mime = NULL;
  char* b64 = NULL;
  meta_read_cover(path.c_str(), &mime, &b64);
  if (mime) { c.mime = mime; g_free(mime); }
  if (b64) {
    c.data = b64_to_str(b64);
    c.present = !c.data.empty();
    g_free(b64);
  }
  return c;
}

// ---------------------------------------------------------------------------
// Container walkers (test-local, independent of the writer's internals)
// ---------------------------------------------------------------------------

static long long synchsafe(const std::string& d, size_t off) {
  long long v = 0;
  for (int i = 0; i < 4; ++i) v = (v << 7) | (static_cast<unsigned char>(d[off + i]) & 0x7F);
  return v;
}

static long long be32(const std::string& d, size_t off) {
  long long v = 0;
  for (int i = 0; i < 4; ++i)
    v = (v << 8) | static_cast<unsigned char>(d[off + i]);
  return v;
}

// Frame ids of an ID3v2 tag, in file order.
static std::vector<std::string> id3_frame_ids(const std::string& d) {
  std::vector<std::string> ids;
  if (d.size() < 10 || d.compare(0, 3, "ID3") != 0) return ids;
  int ver = static_cast<unsigned char>(d[3]);
  long long tag_size = synchsafe(d, 6);
  if (tag_size < 0 || 10 + (size_t)tag_size > d.size()) return ids;
  size_t off = 10;
  size_t end = 10 + (size_t)tag_size;
  while (off + 10 <= end && d[off] != '\0') {
    long long fsz = (ver >= 4) ? synchsafe(d, off + 4) : be32(d, off + 4);
    if (fsz < 0 || off + 10 + (size_t)fsz > end) break;
    ids.emplace_back(d, off, 4);
    off += 10 + (size_t)fsz;
  }
  return ids;
}

static int count_apics(const std::string& d) {
  std::vector<std::string> ids = id3_frame_ids(d);
  return (int)std::count(ids.begin(), ids.end(), std::string("APIC"));
}

// Metadata-block types of a FLAC file, in file order.
static std::vector<int> flac_block_types(const std::string& d) {
  std::vector<int> types;
  if (d.size() < 8 || d.compare(0, 4, "fLaC") != 0) return types;
  size_t off = 4;
  while (off + 4 <= d.size()) {
    uint8_t hdr = static_cast<unsigned char>(d[off]);
    long long len = (static_cast<unsigned char>(d[off + 1]) << 16) |
                    (static_cast<unsigned char>(d[off + 2]) << 8) |
                    static_cast<unsigned char>(d[off + 3]);
    if (len < 0 || off + 4 + (size_t)len > d.size()) break;
    types.push_back(hdr & 0x7F);
    off += 4 + (size_t)len;
    if (hdr & 0x80) break;
  }
  return types;
}

static int count_pictures(const std::string& d) {
  std::vector<int> t = flac_block_types(d);
  return (int)std::count(t.begin(), t.end(), 6);
}

// Ogg page walk + CRC verification (copied from test_tagwrite.cpp).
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
    p.granule = static_cast<long long>(g);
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

// Text-tag snapshot for "the cover op touched nothing else" assertions.
static std::string tags_snapshot(const std::string& path) {
  MetaTags t;
  meta_read_tags(path.c_str(), &t);
  std::string s;
  auto add = [&](const char* v) { s += (v ? v : "(null)"); s += '|'; };
  add(t.title); add(t.artist); add(t.album); add(t.album_artist);
  add(t.date); add(t.genre); add(t.comment);
  s += std::to_string(t.track); s += '/'; s += std::to_string(t.disc);
  meta_tags_free(&t);
  return s;
}

int main() {
  std::string png = fixture_bytes("cover_png.png");
  std::string jpg = fixture_bytes("cover_jpg.jpg");
  std::string png_b64 = b64_of(png);
  std::string jpg_b64 = b64_of(jpg);

  // -- 1. MP3 v2.3: set replaces the existing BMP APIC, byte-identical -------
  {
    std::string p = copy_fixture("cov_mp3.mp3");
    std::string before = read_bytes(p);
    std::string tags_before = tags_snapshot(p);
    check(read_cover(p).present, "cov_mp3 carries a picture before the test");

    check(meta_write_cover(p.c_str(), png_b64.c_str(), 0) == CASCARA_TAGWRITE_OK,
          "mp3 v2.3: set PNG OK");
    Cover c = read_cover(p);
    check(c.present && c.mime == "image/png", "mp3: mime reads back image/png");
    check(c.data == png, "mp3: PNG embedded byte-identically (as-is, no re-encode)");
    check(count_apics(read_bytes(p)) == 1, "mp3: exactly one APIC (old BMP replaced)");
    check(contains(read_bytes(p), "TSSE"), "mp3: unknown TSSE frame preserved");
    check(tags_snapshot(p) == tags_before, "mp3: text tags untouched by a cover set");

    // Set -> remove -> set round-trips byte-identically (§2 DoD).
    check(meta_write_cover(p.c_str(), NULL, 1) == CASCARA_TAGWRITE_OK,
          "mp3: remove OK");
    check(!read_cover(p).present, "mp3: no cover after remove");
    check(count_apics(read_bytes(p)) == 0, "mp3: no APIC frames after remove");
    check(tags_snapshot(p) == tags_before, "mp3: text tags untouched by a cover remove");

    check(meta_write_cover(p.c_str(), png_b64.c_str(), 0) == CASCARA_TAGWRITE_OK,
          "mp3: re-set OK");
    check(read_cover(p).data == png, "mp3: set->remove->set is byte-identical");
    (void)before;
  }

  // -- 2. MP3: a title edit coexists with the embedded cover -----------------
  {
    std::string p = copy_fixture("alb_v24.mp3");
    check(meta_write_cover(p.c_str(), jpg_b64.c_str(), 0) == CASCARA_TAGWRITE_OK,
          "mp3 v2.4: set JPEG OK");
    Cover c = read_cover(p);
    check(c.present && c.mime == "image/jpeg", "mp3 v2.4: mime reads back image/jpeg");
    check(c.data == jpg, "mp3 v2.4: JPEG embedded byte-identically");

    MetaTagChanges t = {};
    t.title = "Cover Coexist";
    check(meta_write_tags(p.c_str(), &t) == CASCARA_TAGWRITE_OK, "mp3: title edit OK");
    check(read_cover(p).data == jpg, "mp3: cover survives a text edit byte-identically");
    MetaTags back;
    meta_read_tags(p.c_str(), &back);
    check(back.title && std::strcmp(back.title, "Cover Coexist") == 0,
          "mp3: title edit round-trips");
    meta_tags_free(&back);
    check(count_apics(read_bytes(p)) == 1, "mp3 v2.4: still exactly one APIC");
  }

  // -- 3. OGG Vorbis: grow (set), shrink (remove), keys preserved ------------
  {
    std::string p = copy_fixture("cov_ogg_plain.ogg");
    std::string tags_before = tags_snapshot(p);
    check(!read_cover(p).present, "cov_ogg_plain has no picture to start");

    check(meta_write_cover(p.c_str(), png_b64.c_str(), 0) == CASCARA_TAGWRITE_OK,
          "ogg: set PNG OK (growing repack path)");
    Cover c = read_cover(p);
    check(c.present && c.data == png && c.mime == "image/png",
          "ogg: picture reads back byte-identical");
    all_page_crcs_ok(read_bytes(p), "ogg after set");
    check(tags_snapshot(p) == tags_before, "ogg: comment keys untouched by a set");

    // The remove path on a picture-bearing file is size-neutral (in-place).
    std::string size_after_set = std::to_string(read_bytes(p).size());
    check(meta_write_cover(p.c_str(), NULL, 1) == CASCARA_TAGWRITE_OK, "ogg: remove OK");
    check(!read_cover(p).present, "ogg: no picture after remove");
    all_page_crcs_ok(read_bytes(p), "ogg after remove");
    check(tags_snapshot(p) == tags_before, "ogg: comment keys untouched by a remove");
    check(std::to_string(read_bytes(p).size()) == size_after_set,
          "ogg: size-neutral remove keeps the file size");
  }

  // -- 4. OGG: a set replaces an existing (BMP) picture -----------------------
  {
    std::string p = copy_fixture("cov_ogg.ogg");
    std::string tags_before = tags_snapshot(p);
    check(read_cover(p).present, "cov_ogg carries a picture before the test");
    check(meta_write_cover(p.c_str(), png_b64.c_str(), 0) == CASCARA_TAGWRITE_OK,
          "ogg with picture: set OK");
    check(read_cover(p).data == png, "ogg: old BMP picture replaced byte-identically");
    check(tags_snapshot(p) == tags_before, "ogg: keys untouched by the replacement");
    all_page_crcs_ok(read_bytes(p), "ogg replacement");
  }

  // -- 5. Opus rides the same comment path ------------------------------------
  {
    std::string p = copy_fixture("alb_opus.ogg");
    std::string tags_before = tags_snapshot(p);
    check(meta_write_cover(p.c_str(), jpg_b64.c_str(), 0) == CASCARA_TAGWRITE_OK,
          "opus: set JPEG OK");
    Cover c = read_cover(p);
    check(c.present && c.data == jpg && c.mime == "image/jpeg",
          "opus: picture reads back byte-identical");
    check(tags_snapshot(p) == tags_before, "opus: tags untouched by a set");
    all_page_crcs_ok(read_bytes(p), "opus after set");
    check(meta_write_cover(p.c_str(), NULL, 1) == CASCARA_TAGWRITE_OK, "opus: remove OK");
    check(!read_cover(p).present, "opus: no picture after remove");
  }

  // -- 6. FLAC: native PICTURE block replaced, comment block verbatim ---------
  {
    std::string p = copy_fixture("cov_flac.flac");
    std::string tags_before = tags_snapshot(p);
    check(count_pictures(read_bytes(p)) == 1, "cov_flac carries one PICTURE block");

    check(meta_write_cover(p.c_str(), png_b64.c_str(), 0) == CASCARA_TAGWRITE_OK,
          "flac: set PNG OK");
    std::string after = read_bytes(p);
    check(count_pictures(after) == 1, "flac: exactly one PICTURE block after set");
    Cover c = read_cover(p);
    check(c.present && c.data == png && c.mime == "image/png",
          "flac: picture reads back byte-identical");
    std::vector<int> types = flac_block_types(after);
    check(!types.empty() && types[0] == 0, "flac: STREAMINFO still first");
    check(std::find(types.begin(), types.end(), 4) != types.end(),
          "flac: VORBIS_COMMENT block still present");
    check(tags_snapshot(p) == tags_before, "flac: comment keys untouched by a set");

    check(meta_write_cover(p.c_str(), NULL, 1) == CASCARA_TAGWRITE_OK, "flac: remove OK");
    after = read_bytes(p);
    check(count_pictures(after) == 0, "flac: no PICTURE block after remove");
    check(tags_snapshot(p) == tags_before, "flac: comment keys untouched by a remove");
  }

  // -- 7. FLAC without a picture block: set appends one -----------------------
  {
    std::string p = copy_fixture("alb_flac.flac");
    std::string tags_before = tags_snapshot(p);
    check(meta_write_cover(p.c_str(), png_b64.c_str(), 0) == CASCARA_TAGWRITE_OK,
          "flac no-picture: set OK");
    check(count_pictures(read_bytes(p)) == 1, "flac: one PICTURE block appended");
    check(read_cover(p).data == png, "flac: appended picture byte-identical");
    check(tags_snapshot(p) == tags_before, "flac: no picture block invented for keys");
  }

  // -- 8. Refusals leave the original byte-identical --------------------------
  {
    std::string p = copy_fixture("alb_v24.mp3");
    std::string before = read_bytes(p);

    check(meta_write_cover(p.c_str(), b64_of(fixture_bytes("cover_blue.bmp")).c_str(),
                           0) == CASCARA_TAGWRITE_ERR_IMAGE,
          "bmp input = ERR_IMAGE (JPEG/PNG only)");
    std::string trunc_jpeg = std::string("\xFF\xD8\xFF\xE0", 4) + std::string(64, 'x');
    check(meta_write_cover(p.c_str(), b64_of(trunc_jpeg).c_str(),
                           0) == CASCARA_TAGWRITE_ERR_IMAGE,
          "truncated JPEG (no SOF) = ERR_IMAGE");
    check(meta_write_cover(p.c_str(), "not-base64!!", 0) == CASCARA_TAGWRITE_ERR_IMAGE,
          "invalid base64 = ERR_IMAGE");
    check(meta_write_cover(p.c_str(), NULL, 0) == CASCARA_TAGWRITE_ERR_IMAGE,
          "NULL data with remove=0 = ERR_IMAGE");
    check(read_bytes(p) == before, "refusals: original byte-identical");

    std::string w = copy_fixture("alpha.wav");
    std::string w_before = read_bytes(w);
    check(meta_write_cover(w.c_str(), png_b64.c_str(), 0) == CASCARA_TAGWRITE_ERR_UNSUPPORTED,
          "wav = ERR_UNSUPPORTED");
    check(read_bytes(w) == w_before, "wav: untouched");

    // Remove on a pictureless file: OK no-op, file (and its bytes) unchanged.
    std::string q = copy_fixture("alb_v23.mp3");
    check(!read_cover(q).present, "alb_v23 has no picture to start");
    std::string q_before = read_bytes(q);
    check(meta_write_cover(q.c_str(), NULL, 1) == CASCARA_TAGWRITE_OK,
          "pictureless remove = OK no-op");
    check(read_bytes(q) == q_before, "pictureless remove: byte-identical");
  }

  // -- 9. Atomic-write failure path (same discipline as §1) -------------------
  if (geteuid() != 0) {
    char tmpl[] = "/tmp/cascara-cw-ro-XXXXXX";
    char* dir = mkdtemp(tmpl);
    g_tmpdirs.push_back(dir);
    std::string p = std::string(dir) + "/locked.mp3";
    write_bytes(p, fixture_bytes("alb_v24.mp3"));
    std::string before = read_bytes(p);
    chmod(dir, 0500); // read-only directory: mkstemp must fail
    check(meta_write_cover(p.c_str(), png_b64.c_str(), 0) == CASCARA_TAGWRITE_ERR_IO,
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
    check(!litter, "failed cover write left no temp litter");
    chmod(dir, 0700);
  } else {
    std::printf("SKIP  read-only dir test (running as root)\n");
  }

  cleanup_tmp();
  std::printf("\n%s (%d failures)\n", failures ? "FAILURES" : "all cover-write tests passed",
              failures);
  return failures ? 1 : 0;
}
