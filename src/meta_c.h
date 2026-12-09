#pragma once

/* C ABI between the GTK4 UI (src/main.c) and the C++ tag readers
 * (src/metadata.cpp). It lives in its own header so both sides agree on the
 * struct layout; metadata.hpp itself is C++-only (std::string/vector). */

#ifdef __cplusplus
extern "C" {
#endif

/* Plain-C view of meta::Tags. Every string is UTF-8 and NUL-terminated, or
 * NULL when the file carries no such tag; `track`/`disc` are 0 when absent or
 * unparseable ("3/12" -> 3). Release the strings with meta_tags_free(). */
typedef struct {
  char *title;
  char *artist;
  char *album;        /* TALB / ALBUM */
  char *album_artist; /* TPE2 / ALBUMARTIST */
  char *date;         /* TDRC / TYER / DATE, kept verbatim */
  int track;          /* 0 when unknown */
  int disc;           /* 0 when unknown */
  int rg_has_gain;    /* 1 when the file carries a usable ReplayGain tag */
  double rg_gain_db;  /* gain to apply in dB (track over album, peak-guarded);
                       * 0.0 when rg_has_gain is 0 or the guard capped it */
} MetaTags;

/* Read the tags of `path` (MP3/ID3v2, OGG Vorbis, FLAC) into `out`, which is
 * zeroed apart from the strings this sets. Only the head of the file is read,
 * so this is cheap enough to run per added track. */
void meta_read_tags(const char *path, MetaTags *out);
void meta_tags_free(MetaTags *tags);

/* Embedded cover art of `path`: base64 of the raw image bytes plus its
 * declared MIME type; both NULL when the file has no artwork. Caller frees
 * both with g_free(). */
void meta_read_cover(const char *path, char **mime, char **data_b64);

/* Duration in seconds, or -1 when it could not be determined cheaply. */
double meta_duration_seconds(const char *path);

#ifdef __cplusplus
} /* extern "C" */
#endif