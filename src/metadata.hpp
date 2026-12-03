#pragma once
#include <string>

namespace meta {

struct Tags {
  std::string title;
  std::string artist;
};

// Read basic tags (title/artist) from MP3 (ID3v2), OGG Vorbis and FLAC.
// Returns an empty struct if the format is unknown or has no tags.
Tags read_tags(const std::string& path);

// Duration in seconds, or -1 if it could not be determined cheaply.
double duration_seconds(const std::string& path);
} // namespace meta
