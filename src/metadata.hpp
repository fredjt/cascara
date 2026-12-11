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
  // Album fields (RELEASE_GOALS §2 "Album column / grouping"). Tag names
  // follow the MusicBrainz Picard mapping table, i.e. what taggers write:
  // album TALB/ALBUM, album artist TPE2/ALBUMARTIST, disc TPOS/DISCNUMBER,
  // track TRCK/TRACKNUMBER ("3/12" -> 3), date TDRC (v2.4) / TYER (v2.3) / DATE.
  // `disc` and `track` are 0 when the file carries none, so callers can treat
  // 0 as "unknown" and sort numerically instead of lexicographically.
  std::string album;
  std::string album_artist;
  std::string date; // kept verbatim ("2019", "2019-04-05", ...)
  // Genre (RELEASE_GOALS 0.3.0 §1 "Genre field"): the display name. ID3v2
  // TCON numeric references ("17", "(17)", stacked refs, RX/CR) resolve
  // through the extended ID3v1 table — the list mutagen and taglib ship;
  // free text passes through. Vorbis GENRE is taken verbatim (numeric
  // references are an ID3v1 thing). Empty when the file carries no genre.
  std::string genre;
  // Comment (RELEASE_GOALS 0.3.0 §2 "Edit Tags dialog"): the ID3v2 COMM
  // frame text or the Vorbis COMMENT key, verbatim (a COMM frame's
  // description and language fields are skipped). Empty when the file
  // carries none. Not displayed in the UI: the tag editor reads it to
  // prefill its Comment field.
  std::string comment;
  int disc = 0;
  int track = 0;
  // ReplayGain (RELEASE_GOALS 0.2.0 §2): the effective gain in dB from the
  // file's ReplayGain tags (RVA2 frame, TXXX:ReplayGain, TXXX:replaygain_* or
  // Vorbis REPLAYGAIN_* keys; track gain preferred over album), already capped
  // by the peak-clipping guard, plus the peak it was capped with (0 = unknown).
  // rg_has_gain is false when the file carries no usable gain tag.
  bool rg_has_gain = false;
  double rg_gain_db = 0;
  double rg_peak = 0;
  Cover cover;
};

// Read the basic tags (title/artist/album/album-artist/date/track/disc, plus
// cover when it fits) from MP3 (ID3v2), OGG Vorbis and FLAC. Returns an empty
// struct if the format is unknown or has no tags. Cheap enough to call per
// added track: only the head of the file is read and oversized artwork is
// skipped rather than truncated.
Tags read_tags(const std::string& path);

// Cover art only (same three containers), read with a larger cap than
// read_tags() so full-size embedded artwork is retrieved. Empty Cover when
// the file has none or it could not be read.
Cover read_cover(const std::string& path);

// Duration in seconds, or -1 if it could not be determined cheaply.
double duration_seconds(const std::string& path);
} // namespace meta
