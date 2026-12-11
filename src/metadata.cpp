#include "metadata.hpp"
#include "meta_c.h" /* C ABI implemented below */

#include <glib.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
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

// Same, over a raw byte span of `size` bytes.
long long le_int_span(const uint8_t* p, size_t size, size_t off, size_t bytes) {
  if (off + bytes > size) return -1;
  long long v = 0;
  for (size_t i = 0; i < bytes; ++i) v |= static_cast<long long>(p[off + i]) << (8 * i);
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

// UTF-16 -> UTF-8. `be` picks the byte order; the caller resolves it from the
// BOM (or assumes big-endian when there is none, per the ID3v2 "$02 - UTF-16BE"
// convention). Only the BMP is handled, as before.
std::string utf16_to_utf8(const uint8_t* p, size_t n, bool be) {
  std::string out;
  for (size_t i = 0; i + 1 < n; i += 2) {
    uint32_t cp = be ? ((p[i] << 8) | p[i + 1]) : ((p[i + 1] << 8) | p[i]);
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
    case 1: // UTF-16 with BOM: the BOM decides the byte order. Taggers write
      // the little-endian BOM (FF FE) far more often than the big-endian one,
      // so honouring it is what makes real-world UTF-16 titles legible.
      if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) return utf16_to_utf8(p + 2, n - 2, false);
      if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) return utf16_to_utf8(p + 2, n - 2, true);
      return utf16_to_utf8(p, n, true); /* no BOM: big-endian */
    case 2: // UTF-16BE
      return utf16_to_utf8(p, n, true);
    default:
      break; // UTF-8 (3) and others: pass through
  }
  std::string out(p, p + n);
  size_t nul = out.find('\0');
  if (nul != std::string::npos) out.erase(nul);
  return out;
}

// Leading integer of a track/disc string: "3" -> 3, "03" -> 3, "3/12" -> 3,
// "" or "abc" -> 0. 0 means "unknown" everywhere it is used (callers sort
// numerically and fall back to insertion order when it is 0).
int parse_track_number(const std::string& s) {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
  long v = 0;
  bool any = false;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
    if (v < 10000) v = v * 10 + (s[i] - '0'); // clamp: only used for ordering
    ++i;
    any = true;
  }
  return any ? static_cast<int>(v) : 0;
}

// Extended ID3v1 genre table, indices 0..191 — the Winamp-era list
// mutagen (mutagen._constants.GENRES) and taglib ship, i.e. what taggers
// and players agree on. Kept verbatim from that source so numeric TCON
// references read back identically across tools.
static const char* const kId3v1Genres[] = {
    "Blues",        "Classic Rock", "Country",      "Dance",
    "Disco",   "Funk",    "Grunge",  "Hip-Hop",
    "Jazz",    "Metal",   "New Age", "Oldies",
    "Other", "Pop",   "R&B",   "Rap",
    "Reggae",     "Rock",       "Techno",     "Industrial",
    "Alternative", "Ska",         "Death Metal", "Pranks",
    "Soundtrack",  "Euro-Techno", "Ambient",     "Trip-Hop",
    "Vocal",     "Jazz+Funk", "Fusion",    "Trance",
    "Classical",    "Instrumental", "Acid",         "House",
    "Game",       "Sound Clip", "Gospel",     "Noise",
    "Alt. Rock", "Bass",      "Soul",      "Punk",
    "Space",             "Meditative",        "Instrumental Pop",  "Instrumental Rock",
    "Ethnic",            "Gothic",            "Darkwave",          "Techno-Industrial",
    "Electronic", "Pop-Folk",   "Eurodance",  "Dream",
    "Southern Rock", "Comedy",        "Cult",          "Gangsta Rap",
    "Top 40",        "Christian Rap", "Pop/Funk",      "Jungle",
    "Native American", "Cabaret",         "New Wave",        "Psychedelic",
    "Rave",      "Showtunes", "Trailer",   "Lo-Fi",
    "Tribal",    "Acid Punk", "Acid Jazz", "Polka",
    "Retro",       "Musical",     "Rock & Roll", "Hard Rock",
    "Folk",          "Folk-Rock",     "National Folk", "Swing",
    "Fast-Fusion", "Bebop",       "Latin",       "Revival",
    "Celtic",      "Bluegrass",   "Avantgarde",  "Gothic Rock",
    "Progressive Rock", "Psychedelic Rock", "Symphonic Rock",   "Slow Rock",
    "Big Band",       "Chorus",         "Easy Listening", "Acoustic",
    "Humour",  "Speech",  "Chanson", "Opera",
    "Chamber Music", "Sonata",        "Symphony",      "Booty Bass",
    "Primus",      "Porn Groove", "Satire",      "Slow Jam",
    "Club",     "Tango",    "Samba",    "Folklore",
    "Ballad",        "Power Ballad",  "Rhythmic Soul", "Freestyle",
    "Duet",       "Punk Rock",  "Drum Solo",  "A Cappella",
    "Euro-House",  "Dance Hall",  "Goa",         "Drum & Bass",
    "Club-House", "Hardcore",   "Terror",     "Indie",
    "BritPop",    "Afro-Punk",  "Polsk Punk", "Beat",
    "Christian Gangsta Rap", "Heavy Metal",           "Black Metal",           "Crossover",
    "Contemporary Christian", "Christian Rock",         "Merengue",               "Salsa",
    "Thrash Metal", "Anime",        "JPop",         "Synthpop",
    "Abstract", "Art Rock", "Baroque",  "Bhangra",
    "Big Beat",  "Breakbeat", "Chillout",  "Downtempo",
    "Dub",      "EBM",      "Eclectic", "Electro",
    "Electroclash", "Emo",          "Experimental", "Garage",
    "Global",        "IDM",           "Illbient",      "Industro-Goth",
    "Jam Band",  "Krautrock", "Leftfield", "Lounge",
    "Math Rock",    "New Romantic", "Nu-Breakz",    "Post-Punk",
    "Post-Rock",  "Psytrance",  "Shoegaze",   "Space Rock",
    "Trop Rock",    "World Music",  "Neoclassical", "Audiobook",
    "Audio Theatre",       "Neue Deutsche Welle", "Podcast",             "Indie Rock",
    "G-Funk",      "Dubstep",     "Garage Rock", "Psybient",
};

// Trim leading/trailing whitespace (space, tab, CR, LF).
std::string trim_ws(const std::string& s) {
  const char* ws = " \t\r\n";
  size_t b = s.find_first_not_of(ws);
  if (b == std::string::npos) return {};
  size_t e = s.find_last_not_of(ws);
  return s.substr(b, e - b + 1);
}

// Map one ID3v2 TCON value to a display name (RELEASE_GOALS 0.3.0 §1
// "Genre field"). ID3 genres come in three shapes: free text ("Shoegaze"),
// bare or parenthesized numeric ID3v1 references ("17", "(17)") into the
// extended table above, and the ID3v1.1 single-letter references "RX"/"CR"
// (Remix/Cover). A value may also stack references in front of free text —
// "(17)(12)Rock" — which resolves to the joined, de-duplicated names.
// Numbers inside the table map to their names; 192..255 have no name worth
// showing, so they read back empty (mutagen would say "Unknown", but a
// genre column reading "Unknown" is noise, and empty renders exactly like
// a file without a genre); numbers above 255 and everything else pass
// through trimmed, matching mutagen. Vorbis GENRE never reaches this: that
// key is text by convention and is taken verbatim instead.
std::string parse_genre(const std::string& raw) {
  // ID3v2.4 text frames may stack several NUL-separated values; the first
  // one is the genre. The Latin-1/UTF-8 decoders already stop at the first
  // NUL; the UTF-16 ones keep them, so cut here.
  std::string v = raw;
  size_t nul = v.find('\0');
  if (nul != std::string::npos) v.erase(nul);
  v = trim_ws(v);
  if (v.empty()) return {};

  auto table_name = [](long n) -> std::string {
    if (n >= 0 &&
        n < static_cast<long>(sizeof(kId3v1Genres) / sizeof(*kId3v1Genres)))
      return kId3v1Genres[n];
    return {};
  };
  // A reference number: at most 9 digits so the stol() below cannot overflow.
  auto all_digits = [](const std::string& s) {
    if (s.empty() || s.size() > 9) return false;
    for (char c : s)
      if (c < '0' || c > '9') return false;
    return true;
  };

  if (all_digits(v)) {
    long n = std::stol(v);
    std::string name = table_name(n);
    if (!name.empty()) return name; /* 0..191: the table name */
    if (n <= 255) return {};        /* 192..255: no name worth showing */
    return v;                       /* above the table: verbatim, as mutagen */
  }
  if (v == "RX") return "Remix";
  if (v == "CR") return "Cover";

  // Stacked parenthesized references, each exactly "(digits|RX|CR)", with
  // optional trailing free text — the shape the ID3v2.3 spec describes for
  // multiple genres ("(17)(RX)Live"). A parenthesis that does not open a
  // valid reference starts the free text instead, matching mutagen.
  if (v.front() == '(') {
    std::vector<std::string> names;
    size_t i = 0;
    while (i < v.size() && v[i] == '(') {
      size_t close = v.find(')', i);
      if (close == std::string::npos) break;
      std::string ref = v.substr(i + 1, close - i - 1);
      bool valid = all_digits(ref) || ref == "RX" || ref == "CR";
      if (!valid) break; /* not a reference: free text starts here */
      if (ref == "RX")
        names.push_back("Remix");
      else if (ref == "CR")
        names.push_back("Cover");
      else {
        std::string name = table_name(std::stol(ref));
        if (!name.empty()) names.push_back(name);
      }
      i = close + 1;
    }
    if (i > 0) {
      std::string tail = trim_ws(v.substr(i));
      if (!tail.empty()) {
        if (tail.size() >= 2 && tail[0] == '(' && tail[1] == '(')
          tail.erase(0, 1); /* unescape a literal leading parenthesis */
        bool dup = false;
        for (const std::string& n : names)
          if (n == tail) dup = true;
        if (!dup) names.push_back(tail);
      }
      if (names.empty()) return {}; /* only unrecognizable references */
      std::string joined;
      for (size_t k = 0; k < names.size(); ++k) {
        if (k) joined += "; ";
        joined += names[k];
      }
      return joined;
    }
  }
  return v; /* plain text, verbatim (trimmed) */
}

// ReplayGain (RELEASE_GOALS 0.2.0 §2). One gain/peak pair from whichever tag
// source wrote it; peaks are linear (1.0 = full scale), gains in dB.
struct RgSlot {
  bool has_gain = false;
  double gain_db = 0;
  bool has_peak = false;
  double peak = 0;
};

// All ReplayGain sources a file may carry. Sources do not mix across
// containers (RVA2/TXXX are ID3v2; the REPLAYGAIN_* keys live in Vorbis
// comments), so the order only matters within ID3v2.
struct RgSources {
  RgSlot rva2_track, rva2_album;     // RVA2 frame, master channel
  RgSlot shibby;                     // TXXX:ReplayGain "<gain> dB / <peak>"
  RgSlot legacy_track, legacy_album; // TXXX:replaygain_* / REPLAYGAIN_* keys
};

// Leading float of a ReplayGain value: "-6.40 dB" -> -6.4, "0.980000" -> 0.98.
// False when the string starts with no number at all.
bool rg_parse_double(const std::string& s, double* out) {
  char* end = nullptr;
  double v = std::strtod(s.c_str(), &end);
  if (end == s.c_str()) return false;
  *out = v;
  return true;
}

// RVA2 ("Relative volume adjustment (2)", ID3v2.4): identification string
// (NUL-terminated, no text-encoding byte), then per-channel entries
//   type(1) | gain(2, signed BE, dB * 512) | peak_bits(1) | peak(ceil(bits/8), BE)
// Only the master-volume channel (type 1) carries ReplayGain. Identifications
// are matched with or without the "ReplayGain&" prefix foobar2000 writes;
// peaks decode with the XMMS-era convention GStreamer documents (integer /
// 2^(round_up_8(bits) - 1)); bits 0 or > 64 mean "no peak".
void parse_rva2(const uint8_t* body, size_t blen, RgSources& s) {
  size_t i = 0;
  while (i < blen && body[i]) ++i;
  if (i >= blen) return; // unterminated identification
  std::string lid(reinterpret_cast<const char*>(body), i);
  for (auto& c : lid)
    c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
  const std::string pfx = "replaygain&";
  if (lid.compare(0, pfx.size(), pfx) == 0) lid.erase(0, pfx.size());
  RgSlot* slot = nullptr;
  if (lid == "track") slot = &s.rva2_track;
  else if (lid == "album") slot = &s.rva2_album;
  if (!slot || slot->has_gain) return; // first frame per identification wins
  size_t pos = i + 1; // skip the NUL
  bool got = false;
  while (pos + 4 <= blen) {
    uint8_t chan = body[pos];
    uint8_t bits = body[pos + 3];
    size_t nbytes = (bits + 7) / 8;
    size_t next = pos + 4 + nbytes;
    if (next > blen) break; // truncated entry: stop here
    if (chan == 1 && !got) {
      int16_t raw = static_cast<int16_t>(
          (static_cast<uint16_t>(body[pos + 1]) << 8) | body[pos + 2]);
      got = true;
      slot->has_gain = true;
      slot->gain_db = raw / 512.0;
      if (bits > 0 && bits <= 64) {
        uint64_t v = 0;
        for (size_t k = 0; k < nbytes; ++k) v = (v << 8) | body[pos + 4 + k];
        unsigned exp = ((bits + 7) / 8) * 8 - 1;
        slot->has_peak = true;
        slot->peak = static_cast<double>(v) / static_cast<double>(1ULL << exp);
      }
    }
    pos = next;
  }
}

// TXXX frames carrying ReplayGain: the shibby-style single frame
// (description "ReplayGain", value "<gain> dB / <peak>") and the v2.3-era
// per-key frames ("replaygain_track_gain" and friends, what foobar2000
// writes into ID3v2.3 tags).
void parse_txxx_rg(const uint8_t* body, size_t blen, RgSources& s) {
  if (blen < 2) return;
  uint8_t enc = body[0];
  size_t i = 1;
  if (enc == 1 || enc == 2) { // UTF-16: description ends at a 0x0000 pair
    while (i + 1 < blen && !(body[i] == 0 && body[i + 1] == 0)) i += 2;
    if (i + 1 >= blen) return;
    i += 2;
  } else {
    while (i < blen && body[i]) ++i;
    if (i >= blen) return;
    ++i;
  }
  std::string desc = decode_id3_text(enc, body + 1, i - 2);
  std::string val = decode_id3_text(enc, body + i, blen - i);
  std::string lid = desc;
  for (auto& c : lid)
    c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
  double gain = 0, peak = 0;
  if (lid == "replaygain") {
    if (!rg_parse_double(val, &gain)) return;
    auto slash = val.find('/');
    if (slash != std::string::npos) rg_parse_double(val.substr(slash + 1), &peak);
    if (s.shibby.has_gain) return;
    s.shibby.has_gain = true;
    s.shibby.gain_db = gain;
    if (peak > 0) {
      s.shibby.has_peak = true;
      s.shibby.peak = peak;
    }
    return;
  }
  RgSlot* slot = nullptr;
  bool is_peak = false;
  if (lid == "replaygain_track_gain") { slot = &s.legacy_track; is_peak = false; }
  else if (lid == "replaygain_track_peak") { slot = &s.legacy_track; is_peak = true; }
  else if (lid == "replaygain_album_gain") { slot = &s.legacy_album; is_peak = false; }
  else if (lid == "replaygain_album_peak") { slot = &s.legacy_album; is_peak = true; }
  else return;
  double v = 0;
  if (!rg_parse_double(val, &v)) return;
  if (is_peak) {
    if (slot->has_peak) return;
    slot->has_peak = true;
    slot->peak = v;
  } else {
    if (slot->has_gain) return;
    slot->has_gain = true;
    slot->gain_db = v;
  }
}

// Pick the effective ReplayGain: track gain before album gain (0.1.0's
// loudnorm fallback order), sources scanned in spec order: RVA2 frame, then
// the shibby TXXX, then the legacy/vorbis keys. Positive gains are capped by
// the peak-clipping guard, the same policy rgvolume and rglimiter apply
// (0.1.0 §1): a boost may not push the declared peak past 0 dBFS, and with no
// peak tag no boost is applied at all.
void resolve_replaygain(const RgSources& s, Tags& t) {
  const RgSlot* order[] = {&s.rva2_track, &s.shibby, &s.legacy_track,
                           &s.rva2_album, &s.legacy_album};
  for (const RgSlot* slot : order) {
    if (!slot->has_gain) continue;
    double gain = slot->gain_db;
    double peak = slot->has_peak ? slot->peak : 0.0;
    if (gain > 0)
      gain = peak > 0 ? std::min(gain, -20.0 * std::log10(peak)) : 0.0;
    t.rg_has_gain = true;
    t.rg_gain_db = gain;
    t.rg_peak = peak;
    return;
  }
}

// ID3v2 frame IDs are 4 chars from [A-Z0-9].
bool valid_frame_id(const uint8_t* p) {
  for (int i = 0; i < 4; ++i)
    if (!((p[i] >= 'A' && p[i] <= 'Z') || (p[i] >= '0' && p[i] <= '9')))
      return false;
  return true;
}

// ID3v2 APIC frame body: <text-encoding byte> <MIME string, NUL-terminated,
// always Latin-1> <picture type byte> <description, NUL-terminated per the
// text encoding (1 NUL for 0/3, 2 for the UTF-16 encodings 1/2; optional in
// v2.4)> <image bytes to end of frame>. Truncated bodies are rejected rather
// than yielding a corrupt picture.
void parse_apic(const uint8_t* body, size_t blen, Tags& t) {
  if (blen < 2 || !t.cover.empty()) return;
  uint8_t enc = body[0];
  size_t i = 1;
  while (i < blen && body[i]) ++i; // MIME, NUL-terminated
  if (i >= blen) return;
  std::string mime(reinterpret_cast<const char*>(body) + 1, i - 1);
  i += 2; // skip the MIME NUL and the picture-type byte
  if (enc == 1 || enc == 2) { // UTF-16: description ends at a 0x0000 pair
    while (i + 1 < blen) {
      if (body[i] == 0 && body[i + 1] == 0) { i += 2; break; }
      i += 2;
    }
  } else {
    while (i < blen && body[i]) ++i;
    if (i < blen) ++i; // skip the NUL when present
  }
  if (i >= blen) return;
  // An empty MIME is legal in ID3v2.4 ("image type is not known"); callers
  // that sniff the bytes themselves do not care, but keep a sane default.
  t.cover.mime = mime.empty() ? std::string("image/jpeg") : mime;
  t.cover.data.assign(body + i, body + blen);
}

// ID3v2 COMM frame body: <text-encoding byte> <language, 3 bytes>
// <description, NUL-terminated per the text encoding> <text, NUL-terminated
// per the encoding>. The language precedes the description here — unlike the
// TXXX frames above, and the way mutagen, taglib and the ID3v2 spec lay the
// frame out (verified empirically against mutagen 1.48). The terminator is
// what the writers emit; a frame without one simply has nothing to strip.
// Returns the text, empty when the body is truncated or carries none.
std::string comm_text(const uint8_t* body, size_t blen) {
  if (blen < 4) return {}; // encoding byte + 3-byte language code at least
  uint8_t enc = body[0];
  size_t i = 4; // skip the language
  if (enc == 1 || enc == 2) { // UTF-16: description ends at a 0x0000 pair
    while (i + 1 < blen && !(body[i] == 0 && body[i + 1] == 0)) i += 2;
    if (i + 1 >= blen) return {};
    i += 2;
  } else {
    while (i < blen && body[i]) ++i;
    if (i >= blen) return {};
    ++i; // skip the NUL
  }
  // Strip one trailing NUL terminator before the shared decoder, which only
  // trims NULs for the 8-bit encodings (UTF-16: a 0x0000 pair).
  size_t n = blen - i;
  if ((enc == 1 || enc == 2) && n >= 2 && body[i + n - 2] == 0 &&
      body[i + n - 1] == 0)
    n -= 2;
  return decode_id3_text(enc, body + i, n);
}

void read_id3v2(const std::vector<uint8_t>& d, Tags& t, RgSources& s) {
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
    if (std::strcmp(id, "APIC") == 0) {
      // parse_apic() consumes the text-encoding byte itself: hand it the
      // complete frame body.
      parse_apic(d.data() + off + 10, static_cast<size_t>(fsz), t);
    } else if (std::strcmp(id, "RVA2") == 0) {
      // ReplayGain frame (RELEASE_GOALS 0.2.0 §2): binary body, no
      // text-encoding byte, so it must not fall into the text branch below.
      parse_rva2(d.data() + off + 10, static_cast<size_t>(fsz), s);
    } else if (std::strcmp(id, "TXXX") == 0) {
      parse_txxx_rg(d.data() + off + 10, static_cast<size_t>(fsz), s);
    } else if (std::strcmp(id, "COMM") == 0) {
      // Comment frame (RELEASE_GOALS 0.3.0 §2 "Edit Tags dialog"): not a
      // plain text frame — description and language come first, so it must
      // not fall into the text branch below. Multiple COMM frames (one per
      // description/language) are legal; the first non-empty one wins.
      if (t.comment.empty()) {
        std::string c = comm_text(d.data() + off + 10, static_cast<size_t>(fsz));
        if (!c.empty()) t.comment = c;
      }
    } else if (fsz >= 1) {
      // Text frames: the first body byte is the encoding selector; the text
      // starts one byte later. (Decoding from byte 0 would prepend a control
      // character, which GTK renders as a tofu box.)
      uint8_t enc = d[off + 10];
      const uint8_t* body = d.data() + off + 11;
      size_t blen = static_cast<size_t>(fsz) - 1;
      if (std::strcmp(id, "TIT2") == 0)
        t.title = decode_id3_text(enc, body, blen);
      else if (std::strcmp(id, "TPE1") == 0)
        t.artist = decode_id3_text(enc, body, blen);
      else if (std::strcmp(id, "TALB") == 0)
        t.album = decode_id3_text(enc, body, blen);
      else if (std::strcmp(id, "TPE2") == 0)
        t.album_artist = decode_id3_text(enc, body, blen);
      else if (std::strcmp(id, "TRCK") == 0)
        t.track = parse_track_number(decode_id3_text(enc, body, blen));
      else if (std::strcmp(id, "TPOS") == 0)
        t.disc = parse_track_number(decode_id3_text(enc, body, blen));
      else if (std::strcmp(id, "TCON") == 0 && t.genre.empty())
        // Genre (RELEASE_GOALS 0.3.0 §1 "Genre field"): the first TCON frame
        // wins; numeric ID3v1 references resolve to table names (parse_genre),
        // free text passes through.
        t.genre = parse_genre(decode_id3_text(enc, body, blen));
      else if (std::strcmp(id, "TDRC") == 0) {
        // v2.4 date frame. Written unconditionally: some taggers emit the
        // legacy v2.3 TYER alongside it, and TDRC is the authoritative one
        // whichever order the frames appear in.
        t.date = decode_id3_text(enc, body, blen);
      } else if ((std::strcmp(id, "TYER") == 0 || std::strcmp(id, "TDATE") == 0) &&
                 t.date.empty()) {
        // v2.3 / v2.2 date frames: only when no v2.4 date was seen.
        t.date = decode_id3_text(enc, body, blen);
      }
    }
    off += 10 + static_cast<size_t>(fsz);
  }
}

// The FLAC picture structure, shared by the Vorbis METADATA_BLOCK_PICTURE
// comment (base64-encoded) and the native FLAC PICTURE metadata block
// (stored verbatim). All integers are big-endian (FLAC convention, also for
// the base64-decoded Vorbis payload):
//   type(4) | mime-len(4) mime | desc-len(4) desc |
//   width(4) height(4) depth(4) colors(4) | picture-len(4) picture
bool parse_flac_picture(const uint8_t* p, size_t n, Cover& c) {
  if (n < 32 || !c.empty()) return false;
  long long mlen = 0, dlen = 0, plen = 0;
  // memcpy the 32-bit BE length fields: n bounds were checked by callers.
  auto be32 = [&](size_t off) -> long long {
    long long v = 0;
    for (int i = 0; i < 4; ++i) v = (v << 8) | p[off + i];
    return v;
  };
  mlen = be32(4);
  if (mlen < 0 || 8 + mlen + 4 > static_cast<long long>(n)) return false;
  std::string mime(reinterpret_cast<const char*>(p) + 8, static_cast<size_t>(mlen));
  size_t off = 8 + static_cast<size_t>(mlen);
  dlen = be32(off);
  if (dlen < 0 || off + 4 + static_cast<size_t>(dlen) + 16 + 4 > n) return false;
  off += 4 + static_cast<size_t>(dlen); // description
  off += 16;                            // width, height, depth, colors
  plen = be32(off);
  if (plen <= 0 || off + 4 + static_cast<size_t>(plen) > n) return false;
  c.mime = mime;
  c.data.assign(p + off + 4, p + off + 4 + static_cast<size_t>(plen));
  return true;
}

void parse_vorbis_comment_body(const uint8_t* p, size_t size, Tags& t, RgSources& s);

// Parse an Ogg Vorbis comment header packet: 0x03 "vorbis" marker, then the
// shared comment body (see parse_vorbis_comment_body).
void parse_vorbis_comment(const std::vector<uint8_t>& p, Tags& t, RgSources& s) {
  if (p.size() >= 11 && p[0] == 0x03 &&
      std::memcmp(p.data() + 1, "vorbis", 6) == 0) {
    parse_vorbis_comment_body(p.data() + 7, p.size() - 7, t, s);
    return;
  }
  if (p.size() >= 12 && std::memcmp(p.data(), "OpusTags", 8) == 0)
    // Opus comment packet (RFC 7845 §3.3): the same KEY=VALUE structure
    // after the 8-byte "OpusTags" magic. RELEASE_GOALS 0.3.0 §1: Opus rides
    // the same packet path as Vorbis, so one parse routine serves both.
    parse_vorbis_comment_body(p.data() + 8, p.size() - 8, t, s);
}

// Parse the body of a Vorbis comment structure (all integers little-endian):
//   [0..3]  vendor string length
//   [4..]   vendor string, then number of user comments (4, LE), each
//           "KEY=VALUE" with a 4-byte LE length prefix, and finally a single
//           0x01 terminator (Ogg packets) / nothing more (FLAC blocks).
// `p` points at the vendor-length field; `size` is the remaining byte count.
void parse_vorbis_comment_body(const uint8_t* p, size_t size, Tags& t, RgSources& s) {
  size_t pos = 0;
  long long vlen = le_int_span(p, size, pos, 4); // vendor string length
  if (vlen < 0 || pos + 4 + static_cast<size_t>(vlen) > size) return;
  pos += 4 + static_cast<size_t>(vlen);
  long long cnt = le_int_span(p, size, pos, 4); // number of user comments
  if (cnt < 0) return;
  pos += 4;
  for (long long i = 0; i < cnt && pos + 4 <= size; ++i) {
    long long len = le_int_span(p, size, pos, 4);
    if (len < 0 || pos + 4 + static_cast<size_t>(len) > size) break;
    std::string c(reinterpret_cast<const char*>(p + pos + 4), static_cast<size_t>(len));
    auto eq = c.find('=');
    if (eq != std::string::npos) {
      std::string k = c.substr(0, eq), v = c.substr(eq + 1);
      for (auto& ch : k) ch = static_cast<char>(::tolower(ch));
      if (k == "title" && t.title.empty())
        t.title = v;
      else if (k == "artist" && t.artist.empty())
        t.artist = v;
      // Album fields (RELEASE_GOALS §2). Vorbis comment keys are case
      // insensitive, hence the lowercased match above.
      else if (k == "album" && t.album.empty())
        t.album = v;
      else if (k == "albumartist" && t.album_artist.empty())
        t.album_artist = v;
      else if (k == "date" && t.date.empty())
        t.date = v;
      else if ((k == "tracknumber" || k == "track") && t.track == 0)
        t.track = parse_track_number(v);
      else if ((k == "discnumber" || k == "disc") && t.disc == 0)
        t.disc = parse_track_number(v);
      else if (k == "genre" && t.genre.empty())
        // Genre (RELEASE_GOALS 0.3.0 §1): Vorbis GENRE is text by convention
        // (numeric references are an ID3v1 thing), so it is taken verbatim;
        // first key wins, like every other field here.
        t.genre = v;
      else if (k == "comment" && t.comment.empty())
        // Comment (RELEASE_GOALS 0.3.0 §2 "Edit Tags dialog"): verbatim,
        // first key wins, like every other text field here.
        t.comment = v;
      // ReplayGain keys (RELEASE_GOALS 0.2.0 §2): same four names the
      // foobar2000 TXXX convention uses, values "<gain> dB" / "<peak>".
      else if (k == "replaygain_track_gain" && !s.legacy_track.has_gain) {
        double g2 = 0;
        if (rg_parse_double(v, &g2)) {
          s.legacy_track.has_gain = true;
          s.legacy_track.gain_db = g2;
        }
      } else if (k == "replaygain_track_peak" && !s.legacy_track.has_peak) {
        double p2 = 0;
        if (rg_parse_double(v, &p2)) {
          s.legacy_track.has_peak = true;
          s.legacy_track.peak = p2;
        }
      } else if (k == "replaygain_album_gain" && !s.legacy_album.has_gain) {
        double g2 = 0;
        if (rg_parse_double(v, &g2)) {
          s.legacy_album.has_gain = true;
          s.legacy_album.gain_db = g2;
        }
      } else if (k == "replaygain_album_peak" && !s.legacy_album.has_peak) {
        double p2 = 0;
        if (rg_parse_double(v, &p2)) {
          s.legacy_album.has_peak = true;
          s.legacy_album.peak = p2;
        }
      }
      else if (k == "metadata_block_picture" && t.cover.empty()) {
        // Base64-encoded FLAC picture structure (see parse_flac_picture).
        // Some writers split the base64 over lines; keep only alphabet chars.
        std::string b64;
        b64.reserve(v.size());
        for (char ch : v)
          if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '+' || ch == '/' || ch == '=')
            b64 += ch;
        gsize n = 0;
        guchar* raw = g_base64_decode(b64.c_str(), &n);
        if (raw) {
          parse_flac_picture(raw, n, t.cover);
          g_free(raw);
        }
      }
    }
    pos += 4 + static_cast<size_t>(len);
  }
}

// Walk FLAC metadata blocks ("fLaC" + header/size/type blocks), decoding
// VORBIS_COMMENT (type 4) tags and the first PICTURE (type 6) block. Blocks
// are walked to the end: writers may order PICTURE before VORBIS_COMMENT.
void read_flac(const std::vector<uint8_t>& d, Tags& t, RgSources& s) {
  if (d.size() < 8 || std::memcmp(d.data(), "fLaC", 4) != 0) return;
  size_t off = 4;
  bool comment_parsed = false;
  for (int i = 0; i < 64 && off + 4 <= d.size(); ++i) {
    bool last = (d[off] & 0x80) != 0;
    uint8_t btype = d[off] & 0x7F;
    long long len = be_int(d, off + 1, 3);
    if (len < 0 || off + 4 + static_cast<size_t>(len) > d.size()) return;
    // One VORBIS_COMMENT block, parsed once: gating on "title already known"
    // would skip the block entirely and lose the album fields with it.
    if (btype == 4 && !comment_parsed) {
      comment_parsed = true;
      parse_vorbis_comment_body(d.data() + off + 4, static_cast<size_t>(len), t, s);
    } else if (btype == 6 && t.cover.empty())
      parse_flac_picture(d.data() + off + 4, static_cast<size_t>(len), t.cover);
    off += 4 + static_cast<size_t>(len);
    if (last) return;
  }
}

// Walk the Ogg pages, reconstruct packets via the lacing table, and feed any
// Vorbis comment header (packet starting with 0x03) to parse_vorbis_comment.
// `max_pages` bounds the walk: the comment header packet is always among the
// first pages, but a large METADATA_BLOCK_PICTURE comment spans many pages
// (each Ogg page carries at most ~64 KiB), so the cover-reading path allows
// more pages than the cheap per-add tag read.
void read_vorbis_comments(const std::vector<uint8_t>& d, Tags& t, int max_pages, RgSources& s) {
  size_t off = 0;
  std::vector<uint8_t> pending; // packet carried across page boundaries
  for (int page = 0; page < max_pages && off + 27 <= d.size(); ++page) {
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
      if (new_packet) { // first segment of a fresh packet: start over
        pending.clear();
        new_packet = false;
      }
      pending.insert(pending.end(), d.data() + data_off, d.data() + data_off + L);
      data_off += L;
      if (L < 255) { // end of packet
        parse_vorbis_comment(pending, t, s);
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

// How much of a file each read path may load. The tag read runs for every
// track added and only needs the header/comment packets; the cover read runs
// once per track change and must reach full-size embedded artwork (APIC and
// FLAC PICTURE bodies sit inside the metadata region, at the head of the
// file, but can be megabytes for high-res scans).
constexpr size_t TAGS_LIMIT = 1024 * 1024;         // 1 MiB
constexpr size_t COVER_LIMIT = 8 * 1024 * 1024;    // 8 MiB
constexpr int VORBIS_PAGES_TAGS = 64; // cover-art comments span many pages
constexpr int VORBIS_PAGES_COVER = 160; // ~10 MiB of pages worst case

} // namespace

static Tags fill_tags(const std::vector<uint8_t>& d, int vorbis_pages) {
  Tags t;
  if (d.size() < 4) return t;
  RgSources s;
  if (d[0] == 'I' && d[1] == 'D' && d[2] == '3')
    read_id3v2(d, t, s);
  else if (std::memcmp(d.data(), "OggS", 4) == 0)
    read_vorbis_comments(d, t, vorbis_pages, s);
  else if (std::memcmp(d.data(), "fLaC", 4) == 0)
    read_flac(d, t, s);
  resolve_replaygain(s, t);
  return t;
}

Tags read_tags(const std::string& path) {
  return fill_tags(read_file(path, TAGS_LIMIT), VORBIS_PAGES_TAGS);
}

Cover read_cover(const std::string& path) {
  return fill_tags(read_file(path, COVER_LIMIT), VORBIS_PAGES_COVER).cover;
}

// ---------------------------------------------------------------------------
// C ABI used by the GTK4 UI (main.c)
// ---------------------------------------------------------------------------
double duration_seconds(const std::string& path); // fwd decl

static char* dup_or_null(const std::string& s) {
  return s.empty() ? NULL : g_strdup(s.c_str());
}

extern "C" void meta_read_tags(const char* path, MetaTags* out) {
  if (!out) return;
  *out = MetaTags{NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 0, 0, 0.0};
  Tags t = read_tags(path ? path : "");
  out->title = dup_or_null(t.title);
  out->artist = dup_or_null(t.artist);
  out->album = dup_or_null(t.album);
  out->album_artist = dup_or_null(t.album_artist);
  out->date = dup_or_null(t.date);
  out->genre = dup_or_null(t.genre);
  out->comment = dup_or_null(t.comment);
  out->track = t.track;
  out->disc = t.disc;
  out->rg_has_gain = t.rg_has_gain;
  out->rg_gain_db = t.rg_gain_db;
}

extern "C" void meta_tags_free(MetaTags* t) {
  if (!t) return;
  g_free(t->title);
  g_free(t->artist);
  g_free(t->album);
  g_free(t->album_artist);
  g_free(t->date);
  g_free(t->genre);
  g_free(t->comment);
  *t = MetaTags{NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 0, 0, 0.0};
}

// Embedded cover art of `path`, or nothing (both out-params NULL) when the
// file has no artwork. `data_b64` is base64 of the raw image bytes (GBase64
// alphabet, no line breaks); `mime` is the declared image type, possibly an
// empty string. Caller frees both with g_free().
extern "C" void meta_read_cover(const char* path, char** mime, char** data_b64) {
  if (mime) *mime = NULL;
  if (data_b64) *data_b64 = NULL;
  Cover c = read_cover(path ? path : "");
  if (c.empty()) return;
  char* b64 = g_base64_encode(c.data.data(), c.data.size());
  if (data_b64) *data_b64 = b64;
  else g_free(b64);
  if (mime) *mime = g_strdup(c.mime.c_str());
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
  // d.size() >= 12: the "WAVE" check reads bytes 8..11 — a truncated
  // "RIFF...." stub is 8 bytes (fuzz finding 2026-12-09, ASan
  // heap-buffer-overflow on a RIFF header mutant of alpha60.wav).
  if (d.size() >= 12 && std::memcmp(d.data(), "RIFF", 4) == 0 &&
      std::memcmp(d.data() + 8, "WAVE", 4) == 0) {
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
