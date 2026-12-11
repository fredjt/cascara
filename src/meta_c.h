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
  char *genre;        /* TCON / GENRE; ID3v1 numeric references ("17", "(17)")
                       * resolve to table names, free text is verbatim;
                       * NULL when the file carries no genre */
  char *comment;      /* COMM / COMMENT verbatim (a COMM frame's description
                       * and language fields are skipped); NULL when the file
                       * carries none. Read by the tag editor, which prefills
                       * its Comment field (RELEASE_GOALS 0.3.0 §2). */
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

/* --- Tag writing (RELEASE_GOALS 0.3.0 §1) ---------------------------------
 *
 * meta_write_tags() rewrites the editable fields of an MP3 (ID3v2.3/.4),
 * OGG (Vorbis or Opus) or FLAC file. Every field of `changes` that is NULL
 * is left untouched; "" removes the field's tags; any other value is
 * written as UTF-8. `track`/`disc` accept "n" or "n/m". Unknown frames,
 * keys and metadata blocks (ReplayGain, cover art, chapters, ...) are
 * preserved byte-for-byte, and the write is atomic: the file is only ever
 * replaced via a fsynced temp file + rename, so every failure path leaves
 * the original untouched. The function never blocks (whole-file rewrite of
 * a music-sized file).
 */
typedef struct {
  const char *title;        /* ID3 TIT2 / Vorbis TITLE */
  const char *artist;
  const char *album;
  const char *album_artist; /* ID3 TPE2 / Vorbis ALBUMARTIST */
  const char *track;        /* "n" or "n/m" */
  const char *disc;         /* "n" or "n/m" */
  const char *date;
  const char *genre;        /* ID3 TCON / Vorbis GENRE, written verbatim */
  const char *comment;      /* ID3 COMM / Vorbis COMMENT */
} MetaTagChanges;

typedef enum {
  CASCARA_TAGWRITE_OK = 0,
  CASCARA_TAGWRITE_ERR_UNSUPPORTED = 1, /* not MP3/OGG/FLAC */
  CASCARA_TAGWRITE_ERR_READ = 2,        /* file could not be opened/read */
  CASCARA_TAGWRITE_ERR_CORRUPT = 3,     /* tag structure could not be parsed */
  CASCARA_TAGWRITE_ERR_REFUSED = 4,     /* parsed, but not safe to rewrite */
  CASCARA_TAGWRITE_ERR_IO = 5,          /* temp/rename/permission failure */
  CASCARA_TAGWRITE_ERR_IMAGE = 6        /* cover art: not an intact JPEG/PNG */
} MetaTagWriteResult;

/* Returns CASCARA_TAGWRITE_OK on success (including the no-op case of no
 * non-NULL fields). On any error the file is byte-identical to before the
 * call; meta_write_errstr() gives a log-ready English description. */
MetaTagWriteResult meta_write_tags(const char *path,
                                   const MetaTagChanges *changes);

/* Cover-art management (RELEASE_GOALS 0.3.0 §2 "Cover-art management").
 *
 * `data_b64` is base64 of the raw, unmodified image bytes — the format is
 * sniffed from the data itself and must be PNG or JPEG, with parseable
 * dimensions (the FLAC picture structure carries width/height/depth); the
 * bytes are embedded as-is, never re-encoded or downscaled. `remove` = 1
 * deletes the embedded artwork instead (ID3v2 APIC frames, the Vorbis
 * METADATA_BLOCK_PICTURE keys, FLAC PICTURE blocks) and ignores
 * `data_b64`, which may be NULL. Text tags are never touched by either
 * operation — everything else in the file survives byte-for-byte, exactly
 * like meta_write_tags() — and the write is atomic through the same
 * fsynced-temp + rename path, so every failure leaves the original
 * untouched. Removing artwork from a file that carries none is a no-op
 * success that does not touch the file. */
MetaTagWriteResult meta_write_cover(const char *path,
                                    const char *data_b64, int remove);

const char *meta_write_errstr(MetaTagWriteResult result);

#ifdef __cplusplus
} /* extern "C" */
#endif