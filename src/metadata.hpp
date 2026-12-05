#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace meta {

// Embedded album art: ID3v2 APIC frame (MP3), METADATA_BLOCK_PICTURE Vorbis
// comment (OGG) or PICTURE metadata block (FLAC). `mime` is the container's
// declared image type ("image/jpeg", "image/png", ...); `data` is the raw,
// still-encoded image bytes.
struct Cover {
  std::string mime;
  std::vector<uint8_t> data;
  bool empty() const { return data.empty(); }
};

struct Tags {
  std::string title;
  std::string artist;
  Cover cover;
};

// Read basic tags (title/artist, plus cover when it fits) from MP3 (ID3v2),
// OGG Vorbis and FLAC. Returns an empty struct if the format is unknown or
// has no tags. Cheap enough to call per added track: only the head of the
// file is read and oversized artwork is skipped rather than truncated.
Tags read_tags(const std::string& path);

// Cover art only (same three containers), read with a larger cap than
// read_tags() so full-size embedded artwork is retrieved. Empty Cover when
// the file has none or it could not be read.
Cover read_cover(const std::string& path);

// Duration in seconds, or -1 if it could not be determined cheaply.
double duration_seconds(const std::string& path);
} // namespace meta
