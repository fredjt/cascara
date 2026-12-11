// tagwrite.cpp — the tag WRITER behind RELEASE_GOALS 0.3.0 §1.
//
// The reader (metadata.cpp) stays untouched: this module is self-contained
// (its own tiny integer/UTF helpers) so the proven parse path cannot regress.
// It implements the C ABI declared in meta_c.h: meta_write_tags() (text
// fields) and meta_write_cover() (artwork set/remove, §2 of the 0.3.0
// goals), covering the three containers Cascara reads:
//
//   MP3   ID3v2.3 / ID3v2.4 — frames are rewritten in place inside the tag
//         region; unknown frames (RVA2, TXXX, APIC, CHAP, PRIV, ...) are
//         preserved byte-for-byte; the tag keeps its original version, its
//         original padding when the new frames fit, and its file position.
//         A file with no tag gets a synthesized ID3v2.3 tag prepended.
//   OGG   Vorbis (\x03vorbis) and Opus (OpusTags) comment packets. Two
//         paths, mirroring what mutagen (the reference tagger) does:
//           * size-neutral edit (the common case: the new comment fits in
//             the old packet's zero padding) — the comment packet's bytes
//             are overwritten in place and only the affected pages' CRCs
//             are recomputed. Everything else in the file stays byte-for-
//             byte identical, so any Vorbis seektable survives valid and
//             the file size does not move.
//           * growing edit — the whole logical stream is re-paged from the
//             packet list (lacing per the Ogg spec: floor(n/255) 0xFF
//             segments + one remainder segment, a 0x00 terminator only
//             where the packet completes; granulepositions of every audio
//             packet preserved; BOS/continued/EOF flags and the stream
//             serial re-derived). A seektable packet, if one is present,
//             is preserved as a packet but its absolute stream offsets go
//             stale once the file grows — mutagen has the same limitation;
//             players rescan. Documented, not silent.
//   FLAC  metadata-block replacement: the VORBIS_COMMENT block (type 4) is
//         rewritten in place (vendor string kept, unknown keys kept, edited
//         keys replaced/removed in standard UPPER_CASE=form); every other
//         block — PICTURE, SEEKTABLE (sample-number based, so byte shifts
//         cannot stale it), CUESHEET — is copied verbatim. A file with no
//         comment block gets one inserted after STREAMINFO.
//
// Safety posture (the §1 "atomic-write discipline" bullet):
//   * Nothing is ever written in place. The serialized result goes to a
//     temp file in the target's directory (.cascara-tagwrite-XXXXXX), is
//     fsynced, chmod'd to the original's mode, then rename(2)d over the
//     original; the directory is fsynced best-effort. Any failure unlinks
//     the temp file and returns an error with the original untouched. A
//     killed writer leaves the original intact (rename is atomic) and a
//     recognizable temp file behind.
//   * Every parse failure maps to an error code; the file is never written
//     when the writer did not fully understand it.
//
// Refusals (CASCARA_TAGWRITE_ERR_REFUSED / _ERR_CORRUPT), by design:
//   ID3v2.2 and v2.5+ tags, tags with any header flag set (unsynchronisation,
//   extended header, experimental, footer, unknown bits), frames carrying
//   format flags (v2.3 compression/encryption/grouping; v2.4 grouping/
//   compression/encryption/unsync/DLI), truncated or oversized frame sizes,
//   non-zero garbage where padding must be. Rewriting those safely would
//   mean re-serializing unsynced/compressed payloads — out of scope, and
//   vanishingly rare in the wild; refusing is the honest choice.
//   OGG: streams that do not walk cleanly to EOF, mixed serial numbers, a
//   missing/unparseable comment packet. FLAC: a truncated block list.
//
// Text encoding decision (the §1 bullet's "probe and document"): frames we
// write use ID3 text encoding $01 — UTF-16 with BOM — for both v2.3 and
// v2.4. Rationale: $03 (UTF-8) is v2.4-only and $00 (Latin-1) is lossy, so
// UTF-16+BOM is the only choice that is spec-legal in both versions and
// lossless; it is what the repo's own fixtures and most taggers write, and
// the reader, mutagen, ffmpeg and GStreamer all decode it. Frames we write
// carry no trailing NUL (the fixtures' convention; every major reader
// tolerates it and it keeps the reader's decoded strings clean). The COMM
// frame is the exception: its description/text split is NUL-delimited per
// spec, so COMM text is terminated. Note ID3v2.3's comment frame is COMM —
// TCOM is the *composer* frame and is therefore preserved as unknown.
// Date frames follow the tag version: TDRC for v2.4, TYER for v2.3 (the
// spec-correct frame per version); any pre-existing TDRC/TYER/TDATE frames
// are removed so exactly one date frame remains.
//
// Known limitation: the reader's UTF-16 decoder is BMP-only, so astral
// characters (emoji) written here will not round-trip through
// meta_read_tags() even though third-party readers decode them fine. The
// writer itself emits correct surrogate pairs.

#include "meta_c.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

namespace {

using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------
// Field plumbing
// ---------------------------------------------------------------------------

enum Field {
  F_TITLE, F_ARTIST, F_ALBUM, F_ALBUMARTIST, F_TRACK, F_DISC,
  F_DATE, F_GENRE, F_COMMENT, F_COUNT
};

// NULL-safe per-field accessor: NULL means "leave this field untouched".
const char* field_value(const MetaTagChanges* ch, int f) {
  if (!ch) return NULL;
  switch (f) {
    case F_TITLE: return ch->title;
    case F_ARTIST: return ch->artist;
    case F_ALBUM: return ch->album;
    case F_ALBUMARTIST: return ch->album_artist;
    case F_TRACK: return ch->track;
    case F_DISC: return ch->disc;
    case F_DATE: return ch->date;
    case F_GENRE: return ch->genre;
    case F_COMMENT: return ch->comment;
    default: return NULL;
  }
}

bool any_change_requested(const MetaTagChanges* ch) {
  for (int f = 0; f < F_COUNT; ++f)
    if (field_value(ch, f) != NULL) return true;
  return false;
}

std::string lower_ascii(std::string s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return s;
}

// ---------------------------------------------------------------------------
// Byte helpers (deliberately local copies: the writer must not depend on
// the reader's internals)
// ---------------------------------------------------------------------------

long long be_int(const Bytes& d, size_t off, size_t n) {
  if (off + n > d.size() || n > 8) return -1;
  long long v = 0;
  for (size_t i = 0; i < n; ++i) v = (v << 8) | d[off + i];
  return v;
}

long long le_int(const Bytes& d, size_t off, size_t n) {
  if (off + n > d.size() || n > 8) return -1;
  long long v = 0;
  for (size_t i = 0; i < n; ++i) v |= static_cast<long long>(d[off + i]) << (8 * i);
  return v;
}

// ID3v2 synchsafe integer: 7 bits per byte.
// MPEG frame-sync sniff: an untagged MP3 starts with audio frames, so
// detect it by a plausible MPEG sync word within the first 4 KiB. WAV is
// rejected by container magic before this runs; FLAC/OGG never reach it.
bool looks_like_mp3(const Bytes& in) {
  size_t lim = std::min<size_t>(in.size(), 4096);
  for (size_t i = 0; i + 4 <= lim; ++i) {
    if (in[i] != 0xFF || (in[i + 1] & 0xE0) != 0xE0) continue;
    int ver = (in[i + 1] >> 3) & 3;    // 01 = reserved
    int layer = (in[i + 1] >> 1) & 3;  // 00 = reserved
    int br = (in[i + 2] >> 4) & 0x0F;  // 0000 = free, 1111 = invalid
    int sr = (in[i + 2] >> 2) & 3;     // 11 = invalid
    if (ver == 1 || layer == 0 || br == 0x0F || br == 0 || sr == 3) continue;
    return true;
  }
  return false;
}

long long syncsafe_int(const Bytes& d, size_t off) {
  if (off + 4 > d.size()) return -1;
  long long v = 0;
  for (int i = 0; i < 4; ++i) v = (v << 7) | (d[off + i] & 0x7F);
  return v;
}

void put_be(Bytes& d, long long v, int n) {
  for (int i = n - 1; i >= 0; --i) d.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void put_le(Bytes& d, long long v, int n) {
  for (int i = 0; i < n; ++i) d.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void put_synchsafe(Bytes& d, long long v) {
  // v must fit in 28 bits; the callers guarantee it (tag/frame sizes).
  for (int i = 3; i >= 0; --i) d.push_back(static_cast<uint8_t>((v >> (7 * i)) & 0x7F));
}

bool read_file_full(const std::string& path, Bytes* out) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
  long sz = ftell(f);
  if (sz < 0) { fclose(f); return false; }
  if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
  out->assign(static_cast<size_t>(sz), 0);
  size_t got = out->empty() ? 0 : fread(out->data(), 1, out->size(), f);
  fclose(f);
  return got == out->size();
}

// Ogg CRC-32: poly 0x04c11db7, MSB-first, init 0, no final XOR (the Ogg
// convention — NOT zlib's reflected CRC-32).
uint32_t ogg_crc(const uint8_t* d, size_t n) {
  uint32_t table[256];
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t r = i << 24;
    for (int j = 0; j < 8; ++j)
      r = (r & 0x80000000u) ? ((r << 1) ^ 0x04c11db7u) : (r << 1);
    table[i] = r;
  }
  uint32_t crc = 0;
  for (size_t i = 0; i < n; ++i)
    crc = (crc << 8) ^ table[((crc >> 24) ^ d[i]) & 0xFF];
  return crc;
}

// ---------------------------------------------------------------------------
// UTF-8 -> UTF-16LE (BMP fast path + surrogate pairs for astral planes;
// invalid UTF-8 becomes U+FFFD). No BOM — callers prepend it.
// ---------------------------------------------------------------------------

Bytes utf8_to_utf16le(const std::string& s) {
  Bytes out;
  auto push_unit = [&](uint32_t u) {
    out.push_back(static_cast<uint8_t>(u & 0xFF));
    out.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
  };
  size_t i = 0;
  while (i < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    uint32_t cp = 0;
    int len = 0;
    if (c < 0x80) { cp = c; len = 1; }
    else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
    else { push_unit(0xFFFD); ++i; continue; }
    if (i + static_cast<size_t>(len) > s.size()) { push_unit(0xFFFD); break; }
    bool ok = true;
    for (int k = 1; k < len; ++k) {
      unsigned char cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xC0) != 0x80) { ok = false; break; }
      cp = (cp << 6) | (cc & 0x3F);
    }
    if (!ok || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      push_unit(0xFFFD);
      i += ok ? 1 : 1;
      continue;
    }
    i += static_cast<size_t>(len);
    if (cp < 0x10000) {
      push_unit(cp);
    } else {
      uint32_t v = cp - 0x10000;
      push_unit(0xD800 | (v >> 10));
      push_unit(0xDC00 | (v & 0x3FF));
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Vorbis comment structure — shared by the OGG packet and the FLAC block.
// Layout (all integers LE): vendor_len, vendor, count, count * (len, "K=V").
// Trailing bytes (the 0x01 packet terminator some writers emit, zero
// padding, anything else) are tolerated on parse and dropped on serialize.
// ---------------------------------------------------------------------------

struct VComment {
  std::string vendor;
  std::vector<std::string> entries; // raw "KEY=VALUE" pairs, original order
};

bool parse_vcomment(const uint8_t* p, size_t n, VComment* vc) {
  vc->vendor.clear();
  vc->entries.clear();
  size_t pos = 0;
  auto u32 = [&](size_t off, long long* v) -> bool {
    if (off + 4 > n) return false;
    *v = static_cast<long long>(p[off]) |
         (static_cast<long long>(p[off + 1]) << 8) |
         (static_cast<long long>(p[off + 2]) << 16) |
         (static_cast<long long>(p[off + 3]) << 24);
    return true;
  };
  long long vlen = 0;
  if (!u32(pos, &vlen) || vlen < 0 || pos + 4 + static_cast<size_t>(vlen) > n)
    return false;
  vc->vendor.assign(reinterpret_cast<const char*>(p + pos + 4), static_cast<size_t>(vlen));
  pos += 4 + static_cast<size_t>(vlen);
  long long cnt = 0;
  if (!u32(pos, &cnt) || cnt < 0) return false;
  pos += 4;
  for (long long i = 0; i < cnt; ++i) {
    long long len = 0;
    if (!u32(pos, &len) || len < 0) return false;
    if (pos + 4 + static_cast<size_t>(len) > n) return false;
    vc->entries.emplace_back(reinterpret_cast<const char*>(p + pos + 4),
                             static_cast<size_t>(len));
    pos += 4 + static_cast<size_t>(len);
  }
  return true;
}

Bytes serialize_vcomment(const VComment& vc) {
  Bytes out;
  put_le(out, static_cast<long long>(vc.vendor.size()), 4);
  out.insert(out.end(), vc.vendor.begin(), vc.vendor.end());
  put_le(out, static_cast<long long>(vc.entries.size()), 4);
  for (const auto& e : vc.entries) {
    put_le(out, static_cast<long long>(e.size()), 4);
    out.insert(out.end(), e.begin(), e.end());
  }
  // Trailing 0x01 framing byte: every Vorbis tool writes it and
  // mutagen hard-requires it (reads it unconditionally after the
  // last entry); without it the packet fails to parse.
  out.push_back('\x01');
  return out;
}

// Canonical Vorbis key per field (Xiph convention: UPPER_CASE=form).
const char* vorbis_key(int f) {
  switch (f) {
    case F_TITLE: return "TITLE";
    case F_ARTIST: return "ARTIST";
    case F_ALBUM: return "ALBUM";
    case F_ALBUMARTIST: return "ALBUMARTIST";
    case F_TRACK: return "TRACKNUMBER";
    case F_DISC: return "DISCNUMBER";
    case F_DATE: return "DATE";
    case F_GENRE: return "GENRE";
    case F_COMMENT: return "COMMENT";
    default: return NULL;
  }
}

void apply_vorbis_changes(VComment* vc, const MetaTagChanges* ch) {
  for (int f = 0; f < F_COUNT; ++f) {
    const char* val = field_value(ch, f);
    if (val == NULL) continue; // untouched: keep every existing entry
    std::string key = lower_ascii(vorbis_key(f));
    // Drop all existing entries for this key (case-insensitive): the edited
    // field becomes exactly one canonical entry (or none, when cleared).
    vc->entries.erase(
        std::remove_if(vc->entries.begin(), vc->entries.end(),
                       [&](const std::string& e) {
                         auto eq = e.find('=');
                         if (eq == std::string::npos) return false; // keyless: keep
                         return lower_ascii(e.substr(0, eq)) == key;
                       }),
        vc->entries.end());
    if (*val != '\0')
      vc->entries.emplace_back(std::string(vorbis_key(f)) + "=" + val);
  }
}

// ---------------------------------------------------------------------------
// Atomic write: temp file in the target's directory -> fsync -> fchmod to the
// original's mode -> rename over the original -> best-effort directory fsync.
// On any failure the temp file is unlinked and the original is untouched.
// ---------------------------------------------------------------------------

bool write_file_atomic(const std::string& path, const Bytes& data, std::string* err) {
  mode_t mode = static_cast<mode_t>(0644);
  struct stat st;
  if (stat(path.c_str(), &st) == 0) mode = st.st_mode & 07777;

  std::string dir = path;
  size_t slash = dir.find_last_of('/');
  dir = (slash == std::string::npos) ? std::string(".") : dir.substr(0, slash);
  std::string tmpl = dir + "/.cascara-tagwrite-XXXXXX";
  std::vector<char> tbuf(tmpl.begin(), tmpl.end());
  tbuf.push_back('\0');
  int fd = mkstemp(tbuf.data());
  if (fd < 0) { *err = strerror(errno); return false; }
  std::string tmp = tbuf.data();

  bool ok = true;
  size_t off = 0;
  while (off < data.size()) {
    ssize_t w = write(fd, data.data() + off, data.size() - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      ok = false;
      *err = strerror(errno);
      break;
    }
    off += static_cast<size_t>(w);
  }
  if (ok && fchmod(fd, mode) != 0) { ok = false; *err = strerror(errno); }
  if (ok && fsync(fd) != 0) { ok = false; *err = strerror(errno); }
  if (close(fd) != 0 && ok) { ok = false; *err = strerror(errno); }
  if (ok) {
    if (rename(tmp.c_str(), path.c_str()) != 0) {
      ok = false;
      *err = strerror(errno);
    } else {
      int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
      if (dfd >= 0) {
        fsync(dfd); // best effort; failure here cannot corrupt the rename
        close(dfd);
      }
    }
  }
  if (!ok) unlink(tmp.c_str());
  return ok;
}

// ---------------------------------------------------------------------------
// Cover art (RELEASE_GOALS 0.3.0 §2 "Cover-art management")
//
// meta_write_cover() embeds or removes the artwork of one file through the
// same containers meta_write_tags() handles: ID3v2 APIC frames, the Vorbis
// METADATA_BLOCK_PICTURE comment (base64 of the FLAC picture structure) and
// the native FLAC PICTURE block. The image bytes are embedded as-is — no
// re-encode, no downscale — but the FLAC picture structure needs width,
// height and depth, so both formats are sniffed from their magic bytes and
// their dimensions parsed from the image headers (PNG IHDR / JPEG SOF).
// Anything else is refused rather than embedded with fabricated numbers.
// ---------------------------------------------------------------------------

enum CoverMode { COVER_NONE = 0, COVER_SET = 1, COVER_REMOVE = 2 };

struct CoverOp {
  int mode = COVER_NONE;
  std::string mime;      // sniffed: image/jpeg | image/png
  Bytes data;            // raw image bytes, embedded verbatim
  int width = 0, height = 0, depth = 24; // for the FLAC picture structure
};

// Standard base64 (RFC 4648), decode and encode. The decode rejects any
// byte outside the alphabet (padding only at the end) — input that is not
// base64 is a caller bug and maps to ERR_IMAGE, never to garbage.
std::string base64_encode(const Bytes& in) {
  static const char T[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  while (i + 2 < in.size()) {
    uint32_t v = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
    out += {T[(v >> 18) & 63], T[(v >> 12) & 63], T[(v >> 6) & 63], T[v & 63]};
    i += 3;
  }
  size_t rem = in.size() - i;
  if (rem == 1) {
    uint32_t v = in[i] << 16;
    out += {T[(v >> 18) & 63], T[(v >> 12) & 63], '=', '='};
  } else if (rem == 2) {
    uint32_t v = (in[i] << 16) | (in[i + 1] << 8);
    out += {T[(v >> 18) & 63], T[(v >> 12) & 63], T[(v >> 6) & 63], '='};
  }
  return out;
}

bool base64_decode(const std::string& in, Bytes* out) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  out->clear();
  uint32_t acc = 0;
  int nbits = 0;
  size_t i = 0;
  for (; i < in.size(); ++i) {
    if (in[i] == '=') break;
    int v = val(in[i]);
    if (v < 0) return false;
    acc = (acc << 6) | static_cast<uint32_t>(v);
    nbits += 6;
    if (nbits >= 8) {
      nbits -= 8;
      out->push_back(static_cast<uint8_t>((acc >> nbits) & 0xFF));
    }
  }
  // Padding: only '=' may follow the last data character.
  for (; i < in.size(); ++i)
    if (in[i] != '=') return false;
  // Strict RFC 4648: the encoded length is always a multiple of 4 (the UI
  // encodes with g_base64_encode, which pads); empty or padding-only input
  // decodes to nothing and is rejected — there is no image to embed.
  if ((in.size() % 4) != 0 || out->empty()) return false;
  return true;
}

// Sniff + dimension-parse a JPEG or PNG. PNG: IHDR carries width/height
// (BE), bit depth and color type; the FLAC depth is bits per pixel
// (bit depth x channels). JPEG: scan the segment list for the first SOFn
// marker (SOF0..SOF15 except the line-art/DNL/DAC-adjacent ones); a
// truncated file with no SOF before the scan data is refused — a picture
// with fabricated dimensions would be spec-invalid.
bool sniff_image(const Bytes& raw, CoverOp* cv) {
  static const uint8_t kPNG[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  if (raw.size() >= 33 && !memcmp(raw.data(), kPNG, 8) &&
      !memcmp(raw.data() + 12, "IHDR", 4)) {
    long long w = be_int(raw, 16, 4);
    long long h = be_int(raw, 20, 4);
    if (w <= 0 || w > 65535 || h <= 0 || h > 65535) return false;
    uint8_t bit_depth = raw[24];
    uint8_t ctype = raw[25];
    int channels;
    switch (ctype) {
      case 0: case 3: channels = 1; break; // grayscale / palette
      case 2: channels = 3; break;         // truecolor
      case 4: channels = 2; break;         // grayscale + alpha
      case 6: channels = 4; break;         // truecolor + alpha
      default: return false;
    }
    if (bit_depth == 0 || bit_depth > 16) return false;
    cv->width = static_cast<int>(w);
    cv->height = static_cast<int>(h);
    cv->depth = static_cast<int>(bit_depth) * channels;
    cv->mime = "image/png";
    cv->data = raw;
    return true;
  }
  if (raw.size() >= 4 && raw[0] == 0xFF && raw[1] == 0xD8 && raw[2] == 0xFF) {
    size_t i = 2;
    while (i + 4 <= raw.size()) {
      if (raw[i] != 0xFF) return false; // lost marker sync
      uint8_t m = raw[i + 1];
      if (m == 0xFF) { ++i; continue; } // fill bytes before a marker
      // Standalone markers (no payload): RSTn, TEM, SOI, EOUI, XMP-free.
      if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) { ++i; continue; }
      long long len = be_int(raw, i + 2, 2);
      if (len < 2 || i + 2 + static_cast<size_t>(len) > raw.size())
        return false; // truncated segment
      if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
        // SOF: precision(1) height(2 BE) width(2 BE) components(1) ...
        if (i + 10 > raw.size()) return false;
        long long h = be_int(raw, i + 5, 2);
        long long w = be_int(raw, i + 7, 2);
        long long prec = raw[i + 4];
        if (w <= 0 || h <= 0 || prec <= 0 || prec > 16) return false;
        int ncomp = raw[i + 9];
        if (ncomp < 1 || ncomp > 4) ncomp = 3; // color is the sane default
        cv->width = static_cast<int>(w);
        cv->height = static_cast<int>(h);
        cv->depth = static_cast<int>(prec) * ncomp;
        cv->mime = "image/jpeg";
        cv->data = raw;
        return true;
      }
      if (m == 0xDA) return false; // start of scan: no SOF seen
      i += 2 + static_cast<size_t>(len);
    }
  }
  return false;
}

// ID3v2 APIC body: text encoding $00 (ISO-8559-1) — the MIME type is
// Latin-1 by spec in every version — then the NUL-terminated MIME, the
// picture type (3 = front cover), an empty NUL-terminated description and
// the image bytes. This is the layout every major tagger writes and the
// one parse_apic() in the reader decodes.
Bytes apic_body(const CoverOp& cv) {
  Bytes b;
  b.push_back(0x00);
  b.insert(b.end(), cv.mime.begin(), cv.mime.end());
  b.push_back(0x00);
  b.push_back(0x03); // front cover
  b.push_back(0x00); // empty description
  b.insert(b.end(), cv.data.begin(), cv.data.end());
  return b;
}

// The FLAC picture structure, shared by the Vorbis METADATA_BLOCK_PICTURE
// comment (base64-encoded) and the native FLAC PICTURE block. All integers
// are big-endian; the layout matches parse_flac_picture() in the reader and
// the FLAC/mutagen convention:
//   type(4) | mime-len(4) mime | desc-len(4) desc |
//   width(4) height(4) depth(4) colors(4) | picture-len(4) picture
Bytes flac_picture_struct(const CoverOp& cv) {
  Bytes b;
  put_be(b, 3, 4); // picture type: front cover
  put_be(b, static_cast<long long>(cv.mime.size()), 4);
  b.insert(b.end(), cv.mime.begin(), cv.mime.end());
  put_be(b, 0, 4); // empty description
  put_be(b, cv.width, 4);
  put_be(b, cv.height, 4);
  put_be(b, cv.depth, 4);
  put_be(b, 0, 4); // colors used: not an indexed image
  put_be(b, static_cast<long long>(cv.data.size()), 4);
  b.insert(b.end(), cv.data.begin(), cv.data.end());
  return b;
}

// Vorbis comment: the artwork lives in METADATA_BLOCK_PICTURE (Xiph writes
// UPPER_CASE; the reader matches case-insensitively, and so does this — a
// set replaces every casing variant, a remove drops them all).
void apply_cover_vorbis(VComment* vc, const CoverOp* cover) {
  if (!cover || cover->mode == COVER_NONE) return;
  vc->entries.erase(
      std::remove_if(vc->entries.begin(), vc->entries.end(),
                     [](const std::string& e) {
                       auto eq = e.find('=');
                       if (eq == std::string::npos) return false; // keyless: keep
                       return lower_ascii(e.substr(0, eq)) ==
                              "metadata_block_picture";
                     }),
      vc->entries.end());
  if (cover->mode == COVER_SET)
    vc->entries.emplace_back(
        std::string("METADATA_BLOCK_PICTURE=") +
        base64_encode(flac_picture_struct(*cover)));
}

// ---------------------------------------------------------------------------
// ID3v2 (MP3)
// ---------------------------------------------------------------------------

struct Id3Frame {
  std::string id;      // 4 chars [A-Z0-9]
  uint8_t f1 = 0;      // status flags, preserved verbatim on kept frames
  uint8_t f2 = 0;      // format flags (must be 0 for anything we keep)
  Bytes body;
};

bool valid_frame_id(const uint8_t* p) {
  for (int i = 0; i < 4; ++i)
    if (!((p[i] >= 'A' && p[i] <= 'Z') || (p[i] >= '0' && p[i] <= '9')))
      return false;
  return true;
}

// Which editable field an ID3v2 frame belongs to, or -1 to preserve verbatim.
// Note: TCOM is the *composer* frame (ID3v2.3 §4.2) and comments live in
// COMM — TCOM is therefore unmanaged and preserved byte-for-byte.
int id3_field_of(const std::string& id) {
  if (id == "TIT2") return F_TITLE;
  if (id == "TPE1") return F_ARTIST;
  if (id == "TALB") return F_ALBUM;
  if (id == "TPE2") return F_ALBUMARTIST;
  if (id == "TRCK") return F_TRACK;
  if (id == "TPOS") return F_DISC;
  if (id == "TCON") return F_GENRE;
  if (id == "TDRC" || id == "TYER" || id == "TDATE") return F_DATE;
  if (id == "COMM") return F_COMMENT;
  return -1;
}

// Canonical frame id for a field under the tag's version.
std::string id3_canonical_id(int f, int ver) {
  switch (f) {
    case F_TITLE: return "TIT2";
    case F_ARTIST: return "TPE1";
    case F_ALBUM: return "TALB";
    case F_ALBUMARTIST: return "TPE2";
    case F_TRACK: return "TRCK";
    case F_DISC: return "TPOS";
    case F_GENRE: return "TCON";
    case F_DATE: return ver >= 4 ? "TDRC" : "TYER";
    case F_COMMENT: return "COMM";
    default: return "";
  }
}

// Text frame body: encoding $01 (UTF-16 with BOM), no trailing NUL.
Bytes id3_text_body(const std::string& v) {
  Bytes b;
  b.push_back(0x01);
  b.push_back(0xFF);
  b.push_back(0xFE);
  Bytes u = utf8_to_utf16le(v);
  b.insert(b.end(), u.begin(), u.end());
  return b;
}

// COMM body: encoding $01, language "XXX", empty NUL-terminated UTF-16
// description, then the text NUL-terminated (COMM is NUL-delimited per spec).
Bytes id3_comm_body(const std::string& v) {
  Bytes b;
  b.push_back(0x01);
  b.push_back('X');
  b.push_back('X');
  b.push_back('X');
  b.insert(b.end(), {0xFF, 0xFE, 0x00, 0x00}); // empty description
  Bytes u = utf8_to_utf16le(v);
  b.insert(b.end(), {0xFF, 0xFE});
  b.insert(b.end(), u.begin(), u.end());
  b.insert(b.end(), {0x00, 0x00});
  return b;
}

Bytes id3_new_body(int f, int ver, const std::string& v) {
  return f == F_COMMENT ? id3_comm_body(v) : id3_text_body(v);
}

// Serialize one frame: ID(4) + SIZE(4) + FLAGS(2) + body. Size encoding
// follows the tag version (synchsafe for v2.4, plain BE for v2.3).
void put_id3_frame(Bytes& out, const std::string& id, uint8_t f1, uint8_t f2,
                   const Bytes& body, int ver) {
  out.insert(out.end(), id.begin(), id.end());
  if (ver >= 4) put_synchsafe(out, static_cast<long long>(body.size()));
  else put_be(out, static_cast<long long>(body.size()), 4);
  out.push_back(f1);
  out.push_back(f2);
  out.insert(out.end(), body.begin(), body.end());
}

// Returns OK / REFUSED / CORRUPT; fills `out` with the complete new file.
// `cover` NULL leaves APIC frames unmanaged (preserved verbatim, as before
// cover-art support); a SET/REMOVE op replaces or drops them instead.
int write_id3(const Bytes& in, const MetaTagChanges* ch,
              const CoverOp* cover, Bytes* out) {
  if (in.size() < 10) return CASCARA_TAGWRITE_ERR_CORRUPT;
  bool have_tag = in[0] == 'I' && in[1] == 'D' && in[2] == '3';

  int ver = 3;
  size_t tag_size = 0; // frame region size (excludes the 10-byte header)
  std::vector<Id3Frame> frames;
  size_t audio_off = in.size();

  if (have_tag) {
    ver = in[3];
    if (ver != 3 && ver != 4) return CASCARA_TAGWRITE_ERR_REFUSED; // v2.2 / v2.5+
    if (in[5] != 0) return CASCARA_TAGWRITE_ERR_REFUSED; // unsync/ext/exp/footer/unknown
    long long ts = syncsafe_int(in, 6);
    if (ts < 0 || 10 + static_cast<size_t>(ts) > in.size())
      return CASCARA_TAGWRITE_ERR_CORRUPT;
    tag_size = static_cast<size_t>(ts);
    audio_off = 10 + tag_size;

    size_t off = 10;
    size_t tag_end = 10 + tag_size;
    while (true) {
      if (off + 10 > tag_end) break;
      if (in[off] == '\0') break; // padding (or garbage — checked below)
      if (!valid_frame_id(in.data() + off)) return CASCARA_TAGWRITE_ERR_CORRUPT;
      long long fsz = (ver >= 4) ? syncsafe_int(in, off + 4)
                                 : be_int(in, off + 4, 4);
      if (fsz < 0 || off + 10 + static_cast<size_t>(fsz) > tag_end)
        return CASCARA_TAGWRITE_ERR_CORRUPT;
      uint8_t f1 = in[off + 8], f2 = in[off + 9];
      // Format flags: compression/encryption/grouping (v2.3: %ijk00000 in
      // byte 2) or grouping/compression/encryption/unsync/DLI (v2.4:
      // %0h00kmnp). Preserving those byte-for-byte is only safe if we also
      // re-apply whatever transform they imply — refuse instead.
      if (ver >= 4) {
        if (f2 & 0x4F) return CASCARA_TAGWRITE_ERR_REFUSED;
      } else {
        if (f2 & 0xE0) return CASCARA_TAGWRITE_ERR_REFUSED;
      }
      Id3Frame fr;
      fr.id.assign(reinterpret_cast<const char*>(in.data() + off), 4);
      fr.f1 = f1;
      fr.f2 = f2;
      fr.body.assign(in.begin() + off + 10, in.begin() + off + 10 + static_cast<size_t>(fsz));
      frames.push_back(std::move(fr));
      off += 10 + static_cast<size_t>(fsz);
    }
    // Whatever follows the last frame must be zero padding.
    for (size_t i = off; i < tag_end; ++i)
      if (in[i] != '\0') return CASCARA_TAGWRITE_ERR_CORRUPT;
  }

  // ---- Build the new frame list -------------------------------------------
  // Managed frames whose field is untouched, and all unmanaged frames, are
  // preserved verbatim. For each managed field with a change: all its
  // existing frames are dropped and (unless cleared) one canonical frame is
  // emitted at the position of the first dropped frame, else appended in
  // canonical order.
  std::vector<Id3Frame> result;
  std::vector<int> first_pos(F_COUNT, -1);
  for (int f = 0; f < F_COUNT; ++f) {
    const char* val = field_value(ch, f);
    if (val == NULL) continue;
    for (size_t i = 0; i < frames.size(); ++i)
      if (id3_field_of(frames[i].id) == f) { first_pos[f] = static_cast<int>(i); break; }
  }
  // Canonical append order for fields that had no existing frame.
  const int append_order[] = {F_TITLE, F_ARTIST, F_ALBUM, F_ALBUMARTIST,
                              F_TRACK, F_DISC, F_GENRE, F_DATE, F_COMMENT};

  // Cover op: every APIC frame is dropped (a set re-inserts one canonical
  // frame at the first dropped position; a remove simply leaves none).
  bool cover_active = cover != NULL && cover->mode != COVER_NONE;
  int apic_result_pos = -1;

  for (size_t i = 0; i < frames.size(); ++i) {
    const Id3Frame& fr = frames[i];
    if (cover_active && fr.id == "APIC") {
      if (apic_result_pos < 0) apic_result_pos = static_cast<int>(result.size());
      continue;
    }
    int f = id3_field_of(fr.id);
    if (f < 0) { result.push_back(fr); continue; } // unknown: verbatim
    const char* val = field_value(ch, f);
    if (val == NULL) { result.push_back(fr); continue; } // untouched: verbatim
    if (*val == '\0') continue; // cleared: drop every frame of this field
    if (first_pos[f] != static_cast<int>(i)) continue; // duplicate: dropped
    Id3Frame nf;
    nf.id = id3_canonical_id(f, ver);
    nf.f1 = 0;
    nf.f2 = 0;
    nf.body = id3_new_body(f, ver, val);
    result.push_back(std::move(nf));
  }
  for (int f : append_order) {
    const char* val = field_value(ch, f);
    if (val == NULL || *val == '\0' || first_pos[f] >= 0) continue;
    Id3Frame nf;
    nf.id = id3_canonical_id(f, ver);
    nf.f1 = 0;
    nf.f2 = 0;
    nf.body = id3_new_body(f, ver, val);
    result.push_back(std::move(nf));
  }
  // The new APIC goes where the first dropped one stood — or, for a file
  // that had none, after every text frame (the canonical order).
  if (cover_active && cover->mode == COVER_SET) {
    Id3Frame nf;
    nf.id = "APIC";
    nf.f1 = 0;
    nf.f2 = 0;
    nf.body = apic_body(*cover);
    size_t at = (apic_result_pos >= 0)
                    ? static_cast<size_t>(apic_result_pos)
                    : result.size();
    result.insert(result.begin() + at, std::move(nf));
  }

  // ---- Serialize -----------------------------------------------------------
  Bytes body;
  for (const Id3Frame& fr : result)
    put_id3_frame(body, fr.id, fr.f1, fr.f2, fr.body, ver);

  size_t new_tag_size = body.size();
  if (!have_tag) {
    if (result.empty()) return CASCARA_TAGWRITE_OK; // nothing to synthesize
    ver = 3; // synthesized tags are v2.3: the widest player compatibility
    new_tag_size = body.size();
  } else if (new_tag_size <= tag_size) {
    new_tag_size = tag_size; // keep the original tag region size (padding
                             // absorbs the edit; the file size does not move)
  } else {
    new_tag_size = body.size(); // grew: no padding
  }

  Bytes header;
  header.insert(header.end(), {'I', 'D', '3'});
  header.push_back(static_cast<uint8_t>(ver));
  header.push_back(0); // revision
  header.push_back(0); // flags: none
  put_synchsafe(header, static_cast<long long>(new_tag_size));

  out->clear();
  out->insert(out->end(), header.begin(), header.end());
  out->insert(out->end(), body.begin(), body.end());
  if (new_tag_size > body.size())
    out->insert(out->end(), new_tag_size - body.size(), '\0'); // padding
  if (have_tag)
    out->insert(out->end(), in.begin() + audio_off, in.end()); // audio verbatim
  else
    out->insert(out->end(), in.begin(), in.end()); // synthesize: tag + whole file
  return CASCARA_TAGWRITE_OK;
}


// ---------------------------------------------------------------------------
// OGG (Vorbis + Opus comment packets)
// ---------------------------------------------------------------------------

struct OggSlice {
  uint32_t page;    // index into the page list
  uint32_t pay_off; // offset of this chunk within the page payload
  uint32_t len;     // chunk length
};

struct OggPacket {
  Bytes data;
  long long granule = 0;         // granuleposition where the packet completes
  std::vector<OggSlice> locs;    // where its bytes live in the file
};

struct OggPageInfo {
  size_t off = 0;          // file offset of the page header
  uint8_t htype = 0;
  long long granule = 0;
  uint32_t seq = 0;
  size_t payload_off = 0;  // file offset of the payload
  size_t payload_len = 0;
  size_t total_len = 0;    // header + segment table + payload
};

// Walk every page, reconstruct packets via the lacing table, and record each
// packet's completion granule plus the file slices its bytes occupy. Fails on
// anything that does not parse cleanly to EOF (bad capture pattern, truncated
// pages, packets left open at EOF, mixed serial numbers). Granule positions
// are signed and -1 ("unknown") is legal, so they are not range-checked.
bool walk_ogg(const Bytes& d, std::vector<OggPacket>* packets,
              std::vector<OggPageInfo>* pages, uint32_t* serial) {
  *serial = 0;
  bool have_serial = false;
  size_t off = 0;
  Bytes cur;
  std::vector<OggSlice> cur_locs;
  bool cur_open = false;

  while (off + 27 <= d.size()) {
    if (memcmp(d.data() + off, "OggS", 4) != 0) return false;
    OggPageInfo pg;
    pg.off = off;
    pg.htype = d[off + 5];
    pg.granule = le_int(d, off + 6, 8);
    uint32_t ser = static_cast<uint32_t>(le_int(d, off + 14, 4));
    pg.seq = static_cast<uint32_t>(le_int(d, off + 18, 4));
    if (!have_serial) { *serial = ser; have_serial = true; }
    else if (ser != *serial) return false; // multi-stream: out of scope
    size_t nsegs = d[off + 26];
    size_t seg_off = off + 27;
    if (seg_off + nsegs > d.size()) return false;
    size_t payload_off = seg_off + nsegs;
    size_t total = 0;
    for (size_t i = 0; i < nsegs; ++i) total += d[seg_off + i];
    if (payload_off + total > d.size()) return false;
    pg.payload_off = payload_off;
    pg.payload_len = total;
    pg.total_len = payload_off + total - off;
    pages->push_back(pg);
    uint32_t pidx = static_cast<uint32_t>(pages->size() - 1);

    size_t p = payload_off;
    for (size_t i = 0; i < nsegs; ++i) {
      uint8_t L = d[seg_off + i];
      bool first = (i == 0);
      if (first && !(pg.htype & 0x01)) {
        if (cur_open) return false; // previous page ended mid-packet
        cur.clear();
        cur_locs.clear();
        cur_open = true;
      }
      if (first && (pg.htype & 0x01) && !cur_open) return false;
      if (p + L > d.size()) return false;
      cur.insert(cur.end(), d.begin() + p, d.begin() + p + L);
      cur_locs.push_back(OggSlice{pidx, static_cast<uint32_t>(p - payload_off), L});
      p += L;
      if (L < 255) { // packet complete
        OggPacket pk;
        pk.data.swap(cur);
        pk.granule = pg.granule;
        pk.locs.swap(cur_locs);
        packets->push_back(std::move(pk));
        cur_open = false;
      }
    }
    off = payload_off + total;
  }
  if (cur_open) return false; // file ends mid-packet
  if (off != d.size()) return false;
  return !packets->empty() && have_serial;
}

// Recompute one page's CRC in place: zero the field, CRC the whole page,
// store LE at offset 22.
void fix_page_crc(Bytes& file, const OggPageInfo& pg) {
  for (int i = 0; i < 4; ++i) file[pg.off + 22 + i] = 0;
  uint32_t crc = ogg_crc(file.data() + pg.off, pg.total_len);
  for (int i = 0; i < 4; ++i)
    file[pg.off + 22 + i] = static_cast<uint8_t>((crc >> (8 * i)) & 0xFF);
}

// Full re-pagination for growing edits. Phase 1 expands every packet into its
// lacing segments: floor(n/255) 0xFF segments plus one remainder segment; a
// zero-length packet is a single 0x00; a packet whose length is an exact
// multiple of 255 gets an explicit 0x00 terminator (unambiguous even when a
// page cut splits it — the reader simply sees the terminator on the next
// page under the continued flag). Phase 2 cuts pages of at most 255 segments
// and ~4 KiB payload. A page's granule is the completion granule of the last
// packet finishing on it, else the previous page's (carry). Flags: BOS on
// page 0, continued when the previous page ended on a 0xFF segment, EOF on
// the last page. The stream serial is preserved; sequence numbers restart at
// 0. A seektable packet, if present, survives as a packet — but its absolute
// stream offsets are stale once the file grew (mutagen has the same
// limitation; players rescan). Documented, not silent.
Bytes repack_ogg(const std::vector<OggPacket>& packets, uint32_t serial,
                 size_t meta_end) {
  const size_t TARGET = 255 * 255; // canonical: pages up to 255 segments

  // Phase 1: flat lacing expansion.
  struct Seg { uint8_t v; uint32_t pkt; uint32_t bytes; };
  std::vector<Seg> flat;
  for (uint32_t p = 0; p < packets.size(); ++p) {
    size_t n = packets[p].data.size();
    if (n == 0) { flat.push_back(Seg{0, p, 0}); continue; }
    for (size_t k = 0; k < n / 255; ++k) flat.push_back(Seg{255, p, 255});
    if (n % 255 != 0) flat.push_back(Seg{static_cast<uint8_t>(n % 255), p,
                                         static_cast<uint32_t>(n % 255)});
    else flat.push_back(Seg{0, p, 0}); // explicit terminator
  }

  // Phase 2: cut pages and serialize.
  Bytes out;
  size_t si = 0;
  uint32_t seq = 0;
  long long carry = 0;
  // Packet cursor persists across pages: a packet split over several pages
  // continues at `pos` on the next page (resetting per page would re-insert
  // the packet head instead of its continuation bytes).
  uint32_t cur_pkt = 0;
  size_t pos = 0;
  while (si < flat.size()) {
    std::vector<uint8_t> page_segs;
    Bytes payload;
    long long granule = carry;
    // Continued flag: the previous page's last segment was 0xFF, so this
    // page's first segment completes that packet.
    uint8_t htype = 0;
    if (si > 0 && flat[si - 1].v == 255) htype |= 0x01;
    if (seq == 0) htype |= 0x02; // BOS

    while (si < flat.size() && page_segs.size() < 255 &&
           payload.size() + flat[si].bytes <= TARGET) {
      const Seg& s = flat[si];
      // A metadata packet (vorbis stream header / comment / setup, OpusHead /
      // OpusTags) starts on a fresh page: mutagen's comment reader takes the
      // first packet of the first page after the stream header as the comment,
      // so metadata packets must not share pages with each other. Audio packs
      // greedily as before.
      if (!page_segs.empty() && s.pkt < meta_end && flat[si - 1].pkt != s.pkt)
        break;
      if (s.pkt != cur_pkt) { cur_pkt = s.pkt; pos = 0; }
      payload.insert(payload.end(),
                     packets[s.pkt].data.begin() + pos,
                     packets[s.pkt].data.begin() + pos + s.bytes);
      pos += s.bytes;
      page_segs.push_back(s.v);
      if (s.v < 255) granule = packets[s.pkt].granule; // packet completed here
      si += 1;
    }
    if (si >= flat.size()) htype |= 0x04; // EOF on the last page

    // Serialize the page.
    Bytes page;
    page.reserve(27 + page_segs.size() + payload.size());
    page.insert(page.end(), {'O', 'g', 'g', 'S'});
    page.push_back(0); // version
    page.push_back(htype);
    put_le(page, granule, 8);
    put_le(page, static_cast<long long>(serial), 4);
    put_le(page, static_cast<long long>(seq), 4);
    put_le(page, 0, 4); // CRC placeholder
    page.push_back(static_cast<uint8_t>(page_segs.size()));
    page.insert(page.end(), page_segs.begin(), page_segs.end());
    page.insert(page.end(), payload.begin(), payload.end());
    uint32_t crc = ogg_crc(page.data(), page.size());
    for (int i = 0; i < 4; ++i)
      page[22 + i] = static_cast<uint8_t>((crc >> (8 * i)) & 0xFF);
    out.insert(out.end(), page.begin(), page.end());
    seq += 1;
    carry = granule;
  }
  return out;
}

int write_ogg(const Bytes& in, const MetaTagChanges* ch,
              const CoverOp* cover, Bytes* out) {
  if (in.size() < 27 || memcmp(in.data(), "OggS", 4) != 0)
    return CASCARA_TAGWRITE_ERR_CORRUPT;
  std::vector<OggPacket> pkts;
  std::vector<OggPageInfo> pages;
  uint32_t serial = 0;
  if (!walk_ogg(in, &pkts, &pages, &serial))
    return CASCARA_TAGWRITE_ERR_CORRUPT;

  // Locate the comment packet: Vorbis (\x03vorbis) or Opus (OpusTags).
  int ci = -1;
  size_t magic = 0;
  for (size_t i = 0; i < pkts.size(); ++i) {
    if (pkts[i].data.size() >= 7 && pkts[i].data[0] == 0x03 &&
        memcmp(pkts[i].data.data() + 1, "vorbis", 6) == 0) { ci = (int)i; magic = 7; break; }
    if (pkts[i].data.size() >= 8 &&
        memcmp(pkts[i].data.data(), "OpusTags", 8) == 0) { ci = (int)i; magic = 8; break; }
  }
  if (ci < 0) return CASCARA_TAGWRITE_ERR_CORRUPT; // no comment header

  VComment vc;
  if (!parse_vcomment(pkts[ci].data.data() + magic,
                      pkts[ci].data.size() - magic, &vc))
    return CASCARA_TAGWRITE_ERR_CORRUPT;
  apply_vorbis_changes(&vc, ch);
  apply_cover_vorbis(&vc, cover);
  Bytes body = serialize_vcomment(vc);

  Bytes newpkt;
  if (magic == 7) {
    newpkt.push_back(0x03);
    newpkt.insert(newpkt.end(), "vorbis", "vorbis" + 6);
  } else {
    newpkt.insert(newpkt.end(), "OpusTags", "OpusTags" + 8);
  }
  newpkt.insert(newpkt.end(), body.begin(), body.end());

  if (newpkt.size() <= pkts[ci].data.size()) {
    // Size-neutral edit (the common case): zero-pad the new comment to the
    // old packet's size and overwrite it in place through the packet's file
    // slices. Segment tables are unchanged (same sizes -> same lacing), so
    // only the affected pages' CRCs need recomputing. Everything else —
    // including any seektable and the file size — survives byte-identical.
    newpkt.resize(pkts[ci].data.size(), 0);
    Bytes res = in;
    std::vector<uint8_t> touched(pages.size(), 0);
    size_t src = 0;
    for (const OggSlice& sl : pkts[ci].locs) {
      memcpy(res.data() + pages[sl.page].payload_off + sl.pay_off,
             newpkt.data() + src, sl.len);
      src += sl.len;
      touched[sl.page] = 1;
    }
    for (size_t pi = 0; pi < pages.size(); ++pi)
      if (touched[pi]) fix_page_crc(res, pages[pi]);
    *out = std::move(res);
    return CASCARA_TAGWRITE_OK;
  }

  // Growing edit: swap the packet in the list and re-page the whole stream.
  pkts[ci].data = std::move(newpkt);
  size_t meta_end = 0;
  auto is_meta = [](const Bytes& p) {
    return (p.size() >= 7 && p[0] >= 0x01 && p[0] <= 0x05 &&
            memcmp(p.data() + 1, "vorbis", 6) == 0) ||
           (p.size() >= 8 && (memcmp(p.data(), "OpusTags", 8) == 0 ||
                              memcmp(p.data(), "OpusHead", 8) == 0));
  };
  while (meta_end < pkts.size() && is_meta(pkts[meta_end].data)) meta_end += 1;
  *out = repack_ogg(pkts, serial, meta_end);
  return CASCARA_TAGWRITE_OK;
}

// ---------------------------------------------------------------------------
// FLAC (metadata-block replacement)
// ---------------------------------------------------------------------------

struct FlacBlock {
  uint8_t type;
  size_t body_off; // body position within `in`
  size_t body_len;
};

int write_flac(const Bytes& in, const MetaTagChanges* ch,
               const CoverOp* cover, Bytes* out) {
  if (in.size() < 8 || memcmp(in.data(), "fLaC", 4) != 0)
    return CASCARA_TAGWRITE_ERR_CORRUPT;

  // Walk the metadata block list: [last-flag|type][24-bit BE length][body].
  std::vector<FlacBlock> blocks;
  size_t off = 4;
  bool last_seen = false;
  while (off + 4 <= in.size()) {
    uint8_t hdr = in[off];
    long long len = be_int(in, off + 1, 3);
    if (len < 0 || off + 4 + static_cast<size_t>(len) > in.size())
      return CASCARA_TAGWRITE_ERR_CORRUPT;
    FlacBlock b;
    b.type = static_cast<uint8_t>(hdr & 0x7F);
    b.body_off = off + 4;
    b.body_len = static_cast<size_t>(len);
    blocks.push_back(b);
    off += 4 + static_cast<size_t>(len);
    if (hdr & 0x80) { last_seen = true; break; }
  }
  if (!last_seen || blocks.empty())
    return CASCARA_TAGWRITE_ERR_CORRUPT; // truncated or empty block list

  // VORBIS_COMMENT is block type 4. Replace it in place when present, or
  // insert a canonical one after the first block (STREAMINFO) when absent.
  // Every other block — PICTURE, SEEKTABLE (sample-number based, so byte
  // shifts cannot stale it), CUESHEET, ... — is copied verbatim.
  //
  // A cover-only edit (meta_write_cover passes all-NULL changes) leaves the
  // comment block — present or absent — exactly as it is; the ensure-a-
  // comment-block behavior belongs to text edits.
  int ci = -1;
  for (size_t i = 0; i < blocks.size(); ++i)
    if (blocks[i].type == 4) { ci = static_cast<int>(i); break; }

  bool cover_active = cover != NULL && cover->mode != COVER_NONE;
  bool comment_verbatim = cover_active && !any_change_requested(ch);

  Bytes new_body;
  if (ci >= 0 && !comment_verbatim) {
    VComment vc;
    if (!parse_vcomment(in.data() + blocks[ci].body_off,
                        blocks[ci].body_len, &vc))
      return CASCARA_TAGWRITE_ERR_CORRUPT;
    apply_vorbis_changes(&vc, ch);
    new_body = serialize_vcomment(vc);
  } else if (ci < 0 && !comment_verbatim) {
    VComment vc;
    vc.vendor = "cascara";
    apply_vorbis_changes(&vc, ch);
    new_body = serialize_vcomment(vc);
  }
  if (new_body.size() > 0xFFFFFF)
    return CASCARA_TAGWRITE_ERR_REFUSED; // 24-bit block length limit

  struct OutBlock { uint8_t type; Bytes body; };
  std::vector<OutBlock> out_blocks;
  size_t insert_at = (ci >= 0) ? static_cast<size_t>(ci)
                               : std::min<size_t>(1, blocks.size());

  // PICTURE blocks (type 6): a cover op replaces the whole set — the new
  // block takes the first old one's position, or is appended when the file
  // carried no picture at all.
  int first_pic = -1;
  if (cover_active)
    for (size_t i = 0; i < blocks.size(); ++i)
      if (blocks[i].type == 6) { first_pic = static_cast<int>(i); break; }
  bool pic_placed = false;

  auto verbatim = [&](size_t i) {
    OutBlock b;
    b.type = blocks[i].type;
    b.body.assign(in.begin() + blocks[i].body_off,
                  in.begin() + blocks[i].body_off + blocks[i].body_len);
    out_blocks.push_back(std::move(b));
  };

  for (size_t i = 0; i < blocks.size(); ++i) {
    if (ci < 0 && !comment_verbatim && i == insert_at)
      out_blocks.push_back(OutBlock{4, new_body});
    if (static_cast<int>(i) == ci) {
      if (comment_verbatim) verbatim(i);
      else out_blocks.push_back(OutBlock{4, new_body});
    } else if (cover_active && blocks[i].type == 6) {
      if (!pic_placed && first_pic == static_cast<int>(i) &&
          cover->mode == COVER_SET) {
        Bytes pic = flac_picture_struct(*cover);
        if (pic.size() > 0xFFFFFF)
          return CASCARA_TAGWRITE_ERR_REFUSED; // 24-bit block length limit
        out_blocks.push_back(OutBlock{6, std::move(pic)});
        pic_placed = true;
      }
      // else: dropped (a remove, or a duplicate picture under a set)
    } else {
      verbatim(i);
    }
  }
  if (ci < 0 && !comment_verbatim && insert_at >= blocks.size())
    out_blocks.push_back(OutBlock{4, new_body});
  if (cover_active && cover->mode == COVER_SET && !pic_placed) {
    Bytes pic = flac_picture_struct(*cover);
    if (pic.size() > 0xFFFFFF)
      return CASCARA_TAGWRITE_ERR_REFUSED; // 24-bit block length limit
    out_blocks.push_back(OutBlock{6, std::move(pic)});
  }

  Bytes result;
  result.insert(result.end(), {'f', 'L', 'a', 'C'});
  for (size_t i = 0; i < out_blocks.size(); ++i) {
    bool is_last = (i + 1 == out_blocks.size());
    result.push_back(static_cast<uint8_t>((is_last ? 0x80 : 0) | out_blocks[i].type));
    put_be(result, static_cast<long long>(out_blocks[i].body.size()), 3);
    result.insert(result.end(), out_blocks[i].body.begin(), out_blocks[i].body.end());
  }
  // Audio frames after the metadata region: verbatim.
  result.insert(result.end(), in.begin() + off, in.end());
  *out = std::move(result);
  return CASCARA_TAGWRITE_OK;
}

} // namespace

// ---------------------------------------------------------------------------
// C ABI
// ---------------------------------------------------------------------------

MetaTagWriteResult meta_write_tags(const char* path, const MetaTagChanges* changes) {
  if (path == NULL || *path == '\0') return CASCARA_TAGWRITE_ERR_READ;
  // NULL changes (or all-NULL fields) is a no-op success: nothing to write.
  if (!any_change_requested(changes)) return CASCARA_TAGWRITE_OK;

  Bytes in;
  if (!read_file_full(path, &in)) return CASCARA_TAGWRITE_ERR_READ;

  Bytes out;
  int rc;
  if (in.size() >= 3 && in[0] == 'I' && in[1] == 'D' && in[2] == '3')
    rc = write_id3(in, changes, NULL, &out);
  else if (in.size() >= 4 && memcmp(in.data(), "OggS", 4) == 0)
    rc = write_ogg(in, changes, NULL, &out);
  else if (in.size() >= 4 && memcmp(in.data(), "fLaC", 4) == 0)
    rc = write_flac(in, changes, NULL, &out);
  else if (in.size() >= 4 && memcmp(in.data(), "RIFF", 4) == 0)
    rc = CASCARA_TAGWRITE_ERR_UNSUPPORTED; // WAV: not a write target
  else if (looks_like_mp3(in))
    // Untagged MP3 (audio from offset 0): synthesize a fresh v2.3 tag.
    rc = write_id3(in, changes, NULL, &out);
  else
    rc = CASCARA_TAGWRITE_ERR_UNSUPPORTED;
  if (rc != CASCARA_TAGWRITE_OK) return static_cast<MetaTagWriteResult>(rc);

  // Nothing actually changed (e.g. cleared a field that was absent): leave
  // the file — and its mtime — alone.
  if (out == in) return CASCARA_TAGWRITE_OK;

  std::string err;
  if (!write_file_atomic(path, out, &err)) return CASCARA_TAGWRITE_ERR_IO;
  return CASCARA_TAGWRITE_OK;
}

MetaTagWriteResult meta_write_cover(const char* path, const char* data_b64,
                                    int remove) {
  if (path == NULL || *path == '\0') return CASCARA_TAGWRITE_ERR_READ;

  CoverOp cv;
  cv.mode = remove ? COVER_REMOVE : COVER_SET;
  if (!remove) {
    if (data_b64 == NULL) return CASCARA_TAGWRITE_ERR_IMAGE;
    Bytes raw;
    if (!base64_decode(data_b64, &raw) || raw.empty())
      return CASCARA_TAGWRITE_ERR_IMAGE; // not base64 of image bytes
    if (!sniff_image(raw, &cv))
      return CASCARA_TAGWRITE_ERR_IMAGE; // not an intact JPEG/PNG
  }

  Bytes in;
  if (!read_file_full(path, &in)) return CASCARA_TAGWRITE_ERR_READ;

  Bytes out;
  int rc;
  if (in.size() >= 3 && in[0] == 'I' && in[1] == 'D' && in[2] == '3')
    rc = write_id3(in, NULL, &cv, &out);
  else if (in.size() >= 4 && memcmp(in.data(), "OggS", 4) == 0)
    rc = write_ogg(in, NULL, &cv, &out);
  else if (in.size() >= 4 && memcmp(in.data(), "fLaC", 4) == 0)
    rc = write_flac(in, NULL, &cv, &out);
  else if (in.size() >= 4 && memcmp(in.data(), "RIFF", 4) == 0)
    rc = CASCARA_TAGWRITE_ERR_UNSUPPORTED; // WAV: not a write target
  else if (looks_like_mp3(in))
    // Untagged MP3: synthesize a fresh v2.3 tag carrying just the APIC.
    rc = write_id3(in, NULL, &cv, &out);
  else
    rc = CASCARA_TAGWRITE_ERR_UNSUPPORTED;
  if (rc != CASCARA_TAGWRITE_OK) return static_cast<MetaTagWriteResult>(rc);

  // Removing artwork from a file that carries none changes nothing: leave
  // the file — and its mtime — alone.
  if (out == in) return CASCARA_TAGWRITE_OK;

  std::string err;
  if (!write_file_atomic(path, out, &err)) return CASCARA_TAGWRITE_ERR_IO;
  return CASCARA_TAGWRITE_OK;
}

const char* meta_write_errstr(MetaTagWriteResult result) {
  switch (result) {
    case CASCARA_TAGWRITE_OK:
      return "success";
    case CASCARA_TAGWRITE_ERR_UNSUPPORTED:
      return "unsupported audio format — only MP3 (ID3v2), OGG (Vorbis/Opus) and FLAC tags can be written";
    case CASCARA_TAGWRITE_ERR_READ:
      return "could not read the file";
    case CASCARA_TAGWRITE_ERR_CORRUPT:
      return "the file's tag structure could not be parsed; nothing was written";
    case CASCARA_TAGWRITE_ERR_REFUSED:
      return "the file cannot be safely rewritten (exotic or unsupported tag features); nothing was written";
    case CASCARA_TAGWRITE_ERR_IO:
      return "could not write the file (permissions, disk or rename failure); the original is untouched";
    case CASCARA_TAGWRITE_ERR_IMAGE:
      return "the cover image could not be embedded (only intact JPEG or PNG files, with readable dimensions); nothing was written";
    default:
      return "unknown tag-write error";
  }
}
