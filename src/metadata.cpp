#include "metadata.hpp"

#include <glib.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

namespace meta {

namespace {

std::vector<uint8_t> read_file(const std::string& path, size_t limit = 4 * 1024 * 1024) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  in.seekg(0, std::ios::end);
  auto size = in.tellg();
  if (size < 0) return {};
  in.seekg(0, std::ios::beg);
  std::vector<uint8_t> data(static_cast<size_t>(std::min<long long>(size, static_cast<long long>(limit))));
  in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
  return data;
}

// Big-endian integer of `bytes` length at offset `off`. Returns -1 if out of range.
long long be_int(const std::vector<uint8_t>& d, size_t off, size_t bytes) {
  if (off + bytes > d.size()) return -1;
  long long v = 0;
  for (size_t i = 0; i < bytes; ++i) v = (v << 8) | d[off + i];
  return v;
}

// Little-endian integer of `bytes` length at offset `off`. Returns -1 if out of range.
long long le_int(const std::vector<uint8_t>& d, size_t off, size_t bytes) {
  if (off + bytes > d.size()) return -1;
  long long v = 0;
  for (size_t i = 0; i < bytes; ++i) v |= static_cast<long long>(d[off + i]) << (8 * i);
  return v;
}

// Sync-safe integer (ID3v2.4): each byte holds only 7 bits.
long long syncsafe_int(const std::vector<uint8_t>& d, size_t off, size_t bytes) {
  if (off + bytes > d.size()) return -1;
  long long v = 0;
  for (size_t i = 0; i < bytes; ++i)
    v = (v << 7) | (d[off + i] & 0x7F);
  return v;
}

std::string utf16be_to_utf8(const uint8_t* p, size_t n) {
  std::string out;
  for (size_t i = 0; i + 1 < n; i += 2) {
    uint32_t cp = (p[i] << 8) | p[i + 1];
    if (cp == 0xFEFF) continue; // BOM
    if (cp < 0x80)
      out += static_cast<char>(cp);
    else if (cp < 0x800) {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }
  return out;
}

std::string decode_id3_text(uint8_t enc, const uint8_t* p, size_t n) {
  if (n == 0) return {};
  switch (enc) {
    case 0: { // Latin-1 / ISO-8859-1 -> UTF-8
      std::string out;
      for (size_t i = 0; i < n && p[i]; ++i) {
        uint32_t cp = p[i];
        if (cp < 0x80)
          out += static_cast<char>(cp);
        else {
          out += static_cast<char>(0xC0 | (cp >> 6));
          out += static_cast<char>(0x80 | (cp & 0x3F));
        }
      }
      return out;
    }
    case 1: // UTF-16 with BOM
      if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) return utf16be_to_utf8(p + 2, n - 2);
      return utf16be_to_utf8(p, n);
    case 2: // UTF-16BE
      return utf16be_to_utf8(p, n);
    default:
      break; // UTF-8 (3) and others: pass through
  }
  std::string out(p, p + n);
  size_t nul = out.find('\0');
  if (nul != std::string::npos) out.erase(nul);
  return out;
}

// ID3v2 frame IDs are 4 chars from [A-Z0-9].
bool valid_frame_id(const uint8_t* p) {
  for (int i = 0; i < 4; ++i)
    if (!((p[i] >= 'A' && p[i] <= 'Z') || (p[i] >= '0' && p[i] <= '9')))
      return false;
  return true;
}

void read_id3v2(const std::vector<uint8_t>& d, Tags& t) {
  if (d.size() < 10 || d[0] != 'I' || d[1] != 'D' || d[2] != '3') return;
  // Header: "ID3" ver(1) flags(1) size(4, sync-safe). Frames start at byte 10.
  uint8_t ver = d[3];
  long long tag_size = syncsafe_int(d, 6, 4);
  if (tag_size < 0) return;
  size_t end = std::min<size_t>(d.size(), 10 + static_cast<size_t>(tag_size));
  size_t off = 10;
  while (off + 10 <= end && d[off] != '\0') {
    if (!valid_frame_id(d.data() + off)) break; // padding or extended header: stop
    char id[5] = {(char)d[off], (char)d[off + 1], (char)d[off + 2], (char)d[off + 3], 0};
    // v2.4 frame sizes are sync-safe; v2.3 uses plain big-endian.
    long long fsz = (ver >= 4) ? syncsafe_int(d, off + 4, 4) : be_int(d, off + 4, 4);
    if (fsz < 0 || off + 10 + static_cast<size_t>(fsz) > end) break;
    uint8_t enc = d[off + 10];
    // The first byte of a text-frame body is the text-encoding selector; the
    // actual text starts one byte later. (Decoding from byte 0 would prepend a
    // control character, which GTK renders as a tofu box.)
    const uint8_t* body = d.data() + off + 11;
    size_t blen = static_cast<size_t>(fsz) - 1;
    if (std::strcmp(id, "TIT2") == 0)
      t.title = decode_id3_text(enc, body, blen);
    else if (std::strcmp(id, "TPE1") == 0)
      t.artist = decode_id3_text(enc, body, blen);
    off += 10 + static_cast<size_t>(fsz);
  }
}

// Parse a Vorbis comment header packet (first byte is the 0x03 marker).
// Ogg Vorbis comment header packet layout (all integers little-endian):
//   [0]     packet type (0x03)
//   [1..6]  "vorbis" codec string
//   [7..10] vendor string length (4, LE)
//   [11..]  vendor string
//   then    number of user comments (4, LE), each "KEY=VALUE" with a
//           4-byte LE length prefix, and finally a 4-byte checksum.
void parse_vorbis_comment(const std::vector<uint8_t>& p, Tags& t) {
  if (p.size() < 11 || p[0] != 0x03 ||
      std::memcmp(p.data() + 1, "vorbis", 6) != 0)
    return;
  size_t pos = 7; // after type + "vorbis"
  long long vlen = le_int(p, pos, 4); // vendor string length
  if (vlen < 0 || pos + 4 + static_cast<size_t>(vlen) > p.size()) return;
  pos += 4 + static_cast<size_t>(vlen);
  long long cnt = le_int(p, pos, 4); // number of user comments
  if (cnt < 0) return;
  pos += 4;
  for (long long i = 0; i < cnt && pos + 4 <= p.size(); ++i) {
    long long len = le_int(p, pos, 4);
    if (len < 0 || pos + 4 + static_cast<size_t>(len) > p.size()) break;
    std::string c(reinterpret_cast<const char*>(p.data() + pos + 4), static_cast<size_t>(len));
    auto eq = c.find('=');
    if (eq != std::string::npos) {
      std::string k = c.substr(0, eq), v = c.substr(eq + 1);
      for (auto& ch : k) ch = static_cast<char>(::tolower(ch));
      if (k == "title" && t.title.empty())
        t.title = v;
      else if (k == "artist" && t.artist.empty())
        t.artist = v;
    }
    pos += 4 + static_cast<size_t>(len);
  }
}

// Walk the Ogg pages, reconstruct packets via the lacing table, and feed any
// Vorbis comment header (packet starting with 0x03) to parse_vorbis_comment.
void read_vorbis_comments(const std::vector<uint8_t>& d, Tags& t) {
  size_t off = 0;
  std::vector<uint8_t> pending; // packet carried across page boundaries
  for (int page = 0; page < 8 && off + 27 <= d.size(); ++page) {
    if (std::memcmp(d.data() + off, "OggS", 4) != 0) return;
    uint8_t ptype = d[off + 5];
    size_t nsegs = d[off + 26];
    size_t seg_off = off + 27;
    size_t data_off = seg_off + nsegs;
    // If the "continued" flag is set, the first segment continues a packet
    // from the previous page; otherwise it starts a fresh one.
    bool new_packet = !(ptype & 0x01);
    for (size_t i = 0; i < nsegs; ++i) {
      if (seg_off + i >= d.size()) return;
      uint8_t L = d[seg_off + i];
      if (data_off + L > d.size()) return; // truncated
      if (new_packet) pending.clear();
      pending.insert(pending.end(), d.data() + data_off, d.data() + data_off + L);
      data_off += L;
      if (L < 255) { // end of packet
        parse_vorbis_comment(pending, t);
        new_packet = true;
      }
    }
    // Advance to the next Ogg page.
    size_t psize = 0;
    for (size_t i = 0; i < nsegs; ++i) {
      if (seg_off + i >= d.size()) return;
      psize += d[seg_off + i];
    }
    off += 27 + nsegs + psize;
  }
}

} // namespace

Tags read_tags(const std::string& path) {
  Tags t;
  auto d = read_file(path, 1024 * 1024);
  if (d.size() < 4) return t;
  if (d[0] == 'I' && d[1] == 'D' && d[2] == '3')
    read_id3v2(d, t);
  else if (std::memcmp(d.data(), "OggS", 4) == 0)
    read_vorbis_comments(d, t);
  return t;
}

// ---------------------------------------------------------------------------
// C ABI used by the GTK4 UI (main.c)
// ---------------------------------------------------------------------------
double duration_seconds(const std::string& path); // fwd decl

extern "C" void meta_read_tags(const char* path, char** title, char** artist) {
  Tags t = read_tags(path ? path : "");
  if (title) *title = g_strdup(t.title.c_str());
  if (artist) *artist = g_strdup(t.artist.c_str());
}

extern "C" double meta_duration_seconds(const char* path) {
  return duration_seconds(path ? path : "");
}

// ---------------------------------------------------------------------------

double duration_seconds(const std::string& path) {
  auto d = read_file(path, 65536);
  if (d.size() < 4) return -1;
  // FLAC: "fLaC" + metadata blocks; STREAMINFO is usually the first block.
  // Block header (4 bytes): last(1b) type(7b) size(24b).
  if (std::memcmp(d.data(), "fLaC", 4) == 0 && d.size() >= 4 + 4 + 34) {
    uint8_t btype = d[4] & 0x7F;
    long long len = be_int(d, 5, 3);
    if (btype == 0 && len == 34) {
      const uint8_t* p = d.data() + 8; // start of STREAMINFO
      // STREAMINFO layout:
      //   [0..1] min block size (16b)
      //   [2..3] max block size (16b)
      //   [4..6] min frame size (24b)
      //   [7..9] max frame size (24b)
      //   [10..17] packed 64-bit field:
      //            sample_rate(20) | channels(3) | bps(5) | total_samples(36)
      long long sr = ((p[10] << 12) | (p[11] << 4) | (p[12] >> 4));
      long long total = ((static_cast<long long>(p[13] & 0x0F) << 32)
                         | (static_cast<long long>(p[14]) << 24)
                         | (static_cast<long long>(p[15]) << 16)
                         | (static_cast<long long>(p[16]) << 8)
                         | p[17]);
      if (sr > 0 && total >= 0)
        return static_cast<double>(total) / static_cast<double>(sr);
    }
  }
  // WAV: RIFF....WAVE, find fmt + data chunks.
  if (std::memcmp(d.data(), "RIFF", 4) == 0 && std::memcmp(d.data() + 8, "WAVE", 4) == 0) {
    size_t off = 12;
    long long sr = 0, bytes = 0, blockalign = 0;
    while (off + 8 <= d.size()) {
      char id[5] = {(char)d[off], (char)d[off + 1], (char)d[off + 2], (char)d[off + 3], 0};
      long long clen = le_int(d, off + 4, 4);
      if (clen < 0) break;
      if (std::strcmp(id, "fmt ") == 0 && off + 8 + 16 <= d.size()) {
        // fmt chunk data: format(2) channels(2) sample_rate(4) byte_rate(4) block_align(2)
        sr = le_int(d, off + 8 + 4, 4);   // sample rate at data offset 4
        blockalign = le_int(d, off + 8 + 12, 2); // block align at data offset 12
      } else if (std::strcmp(id, "data") == 0)
        bytes = clen;
      off += 8 + static_cast<size_t>(clen) + (clen & 1);
    }
    if (sr > 0 && blockalign > 0)
      return static_cast<double>(bytes) / (static_cast<double>(sr) * static_cast<double>(blockalign));
  }
  return -1;
}

} // namespace meta
