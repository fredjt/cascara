/* tests/fuzz_driver.c — in-process mutation fuzzer for the parsers and
 * the tag writers.
 *
 * Metadata & parser fuzz pass (RELEASE_GOALS 0.2.0 §4): the untrusted-input
 * surfaces reachable without GTK — the tag readers (metadata.cpp through
 * its meta_c.h C ABI), the M3U parser (m3u.c) and the favorites store
 * (favorites.c) — are fed mutants of the committed testaudio corpus. The
 * config/session loaders behind playlist.c get the same treatment through
 * the real binary in tests/fuzz_config.sh; this driver covers the pure
 * parsers at mutation-fuzzer throughput.
 *
 * Writer fuzz pass (RELEASE_GOALS 0.3.0 §3): the §1/§2 writers parse
 * unknown container data in order to preserve it, so the same mutants
 * also go through meta_write_tags() and meta_write_cover() — into a
 * scratch copy (fuzz_wslot.bin), because a writer may rename over its
 * target while the slot must stay the pristine mutant for reproduction.
 * The cover targets additionally mutate the image bytes themselves
 * (header-region bit flips / truncations), fuzzing the JPEG/PNG sniffer
 * the FLAC picture structure depends on — including its JPEG segment
 * walk, where a corrupted length must not run off the buffer.
 *
 * Built into the sanitizer configuration (the Fuzz workflow, plus the
 * sanitizers job's ctest smoke), so any memory error or UBSan diagnostic
 * aborts the process. Before every parser call the driver rewrites
 * $FUZZ_TMP/fuzz_last.txt with the exact mutant, target, seed and
 * iteration, and keeps the mutant bytes in $FUZZ_TMP/fuzz_slot.bin — a
 * crashing run therefore leaves a reproducible input behind for a bug
 * report, the same way the MPRIS malformed-input probe does.
 *
 * Deterministic: the base seed fully determines the mutant sequence (one
 * g_random stream per pass), so a failing run replays exactly. The same
 * binary with a small iteration count is the CTest `fuzz` smoke suite;
 * the Fuzz workflow runs it with a minutes budget for the long pass.
 *
 * Usage: test_fuzz [iters_per_corpus_file] [base_seed]
 *   iters defaults to 60; the seed defaults to a fixed constant so
 *   regression runs reproduce each other.
 * Env: FUZZ_SECONDS  loop passes until this many seconds have elapsed
 *                    (0 = one pass of `iters`; the CI budget uses 600).
 *      FUZZ_CORPUS   corpus directory (default "testaudio", repo-root
 *                    relative like the other CTest suites).
 *      FUZZ_TMP      scratch dir for slot/pointer (default: a fresh dir
 *                    under /tmp — see the mkdtemp note in main()).
 */

#include <glib.h>
#include <gio/gio.h>
#include <string.h>
#include <stdlib.h>
#include <limits.h> /* P_tmpdir for the scratch dir */

#ifndef P_tmpdir /* not exposed under strict -std=c..; the fuzz job is
                  * Linux/CI-only anyway */
#define P_tmpdir "/tmp"
#endif
#include <unistd.h> /* unlink/rmdir for the clean-exit tmpdir sweep */

#include "meta_c.h"
#include "m3u.h"
#include "favorites.h"

/* Keeps IO and m3u_parse's 16 MiB guard sane; a mutant this size is still
 * a legal input for every target (m3u turns it into its hard-error path). */
#define FUZZ_MAX_SIZE ((gsize)20 * 1024 * 1024)

typedef struct {
  char *name;   /* corpus file name (sorted, for seed determinism) */
  guint8 *data; /* owned pristine copy */
  gsize len;
} CorpusFile;

static const char *EXTS[] = {".mp3", ".ogg", ".oga", ".flac", ".wav",
                             ".m3u", ".m3u8", NULL};

static gboolean has_ext(const char *name) {
  gsize nl = strlen(name);
  for (int i = 0; EXTS[i]; i++) {
    gsize el = strlen(EXTS[i]);
    if (nl >= el && g_ascii_strcasecmp(name + nl - el, EXTS[i]) == 0)
      return TRUE;
  }
  return FALSE;
}

static gint cmp_corpus(gconstpointer a, gconstpointer b) {
  return strcmp(((const CorpusFile *)a)->name,
                ((const CorpusFile *)b)->name);
}

static void corpus_file_free(gpointer p) {
  CorpusFile *cf = p;
  g_free(cf->name);
  g_free(cf->data);
  g_free(cf);
}

/* ------------------------------------------------------------------ */
/* Mutators                                                            */
/* ------------------------------------------------------------------ */

static void cap_size(GByteArray *b) {
  if (b->len > FUZZ_MAX_SIZE)
    g_byte_array_set_size(b, FUZZ_MAX_SIZE);
}

/* Insert n bytes of src at pos (src must not alias b->data). */
static void buf_insert(GByteArray *b, gsize pos, const guint8 *src, gsize n) {
  if (!src || n == 0 || pos > b->len)
    return;
  gsize old = b->len;
  if (old + n > FUZZ_MAX_SIZE)
    n = (FUZZ_MAX_SIZE > pos) ? FUZZ_MAX_SIZE - pos : 0;
  if (n == 0)
    return;
  g_byte_array_set_size(b, old + n);
  if (old - pos > 0)
    memmove(b->data + pos + n, b->data + pos, old - pos);
  memcpy(b->data + pos, src, n);
}

static void op_bitflip(GByteArray *b) {
  if (b->len == 0)
    return;
  guint k = 1 + g_random_int_range(0, 24);
  for (guint i = 0; i < k; i++) {
    gsize p = g_random_int_range(0, b->len);
    b->data[p] ^= (guint8)(1u << g_random_int_range(0, 8));
  }
}

static void op_edge_bytes(GByteArray *b) {
  static const guint8 vals[] = {0x00, 0xFF, 0x7F, 0x80, 0x0A, 0x0D, 0x20, 0x3D};
  if (b->len == 0)
    return;
  guint k = 1 + g_random_int_range(0, 8);
  for (guint i = 0; i < k; i++) {
    gsize p = g_random_int_range(0, b->len);
    b->data[p] = vals[g_random_int_range(0, G_N_ELEMENTS(vals))];
  }
}

static void op_truncate(GByteArray *b) {
  if (b->len == 0)
    return;
  /* Biased towards the head: the readers stop early anyway, and short
   * inputs exercise their "not enough bytes" guards hardest. */
  static const gsize heads[] = {0,    1,    2,    3,    4,    7,    8,
                                15,   16,   31,   32,   63,   64,   127,
                                128,  255,  256,  1023, 1024, 4095, 4096};
  gsize nl;
  if (g_random_int_range(0, 100) < 40)
    nl = heads[g_random_int_range(0, G_N_ELEMENTS(heads))];
  else
    nl = g_random_int_range(0, b->len);
  if (nl > b->len)
    nl = b->len;
  g_byte_array_set_size(b, nl);
}

static void op_append(GByteArray *b) {
  gsize add = 1 + g_random_int_range(0, 4096);
  gsize old = b->len;
  g_byte_array_set_size(b, old + add);
  guint mode = g_random_int_range(0, 3);
  if (mode == 0) {
    for (gsize i = 0; i < add; i++)
      b->data[old + i] = (guint8)g_random_int_range(0, 256);
  } else if (mode == 1) {
    memset(b->data + old, 0xFF, add);
  } else if (old > 0) {
    /* Repeat a prefix fragment: loop-shaped data the readers may follow. */
    gsize frag = old < add ? old : add;
    for (gsize i = 0; i < add; i++)
      b->data[old + i] = b->data[i % frag];
  }
  cap_size(b);
}

static void op_splice(GByteArray *b, GPtrArray *corpus) {
  CorpusFile *c = g_ptr_array_index(corpus,
                                    g_random_int_range(0, corpus->len));
  if (c->len == 0)
    return;
  gsize start = g_random_int_range(0, c->len);
  gsize n = 1 + g_random_int_range(0, 4096);
  if (start + n > c->len)
    n = c->len - start;
  gsize pos = b->len ? g_random_int_range(0, b->len + 1) : 0;
  buf_insert(b, pos, c->data + start, n);
}

static void op_overwrite(GByteArray *b) {
  if (b->len < 2)
    return;
  gsize start = g_random_int_range(0, b->len);
  gsize n = 1 + g_random_int_range(0, 1024);
  if (start + n > b->len)
    n = b->len - start;
  guint mode = g_random_int_range(0, 3);
  if (mode == 0) {
    for (gsize i = 0; i < n; i++)
      b->data[start + i] = (guint8)g_random_int_range(0, 256);
  } else if (mode == 1) {
    /* Self-copy from elsewhere in the buffer (through a temp: the ranges
     * may overlap). */
    gsize src = g_random_int_range(0, b->len);
    gsize cn = n;
    if (src + cn > b->len)
      cn = b->len - src;
    guint8 *tmp = g_memdup2(b->data + src, cn);
    memcpy(b->data + start, tmp, cn);
    g_free(tmp);
  } else {
    guint8 v = (g_random_int_range(0, 2)) ? 0x00 : 0xFF;
    memset(b->data + start, v, n);
  }
}

static void op_dup_region(GByteArray *b) {
  if (b->len < 4)
    return;
  gsize s = g_random_int_range(0, b->len - 1);
  gsize n = 1 + g_random_int_range(0, 512);
  if (s + n > b->len)
    n = b->len - s;
  guint8 *tmp = g_memdup2(b->data + s, n);
  buf_insert(b, s + n, tmp, n);
  g_free(tmp);
}

/* Line-level surgery: the targets that speak text (m3u, the keyfile-shaped
 * mutants) break differently than byte streams, so mix in line ops for
 * every corpus entry. */
static void op_lines(GByteArray *b) {
  if (b->len == 0)
    return;
  GArray *starts = g_array_new(FALSE, FALSE, sizeof(gsize));
  gsize zero = 0;
  g_array_append_val(starts, zero);
  for (gsize i = 0; i < b->len; i++)
    if (b->data[i] == '\n' && i + 1 < b->len) {
      gsize s = i + 1;
      g_array_append_val(starts, s);
    }
  gsize ls = g_array_index(starts, gsize,
                           g_random_int_range(0, starts->len));
  gsize le = ls;
  while (le < b->len && b->data[le] != '\n')
    le++;
  switch (g_random_int_range(0, 5)) {
  case 0: { /* duplicate the line right after itself */
    gsize n = le - ls;
    guint8 *tmp = g_memdup2(b->data + ls, n ? n : 1);
    buf_insert(b, le < b->len ? le : b->len, tmp, n);
    g_free(tmp);
    break;
  }
  case 1: { /* delete the line and its newline */
    gsize end = le;
    if (end < b->len && b->data[end] == '\n')
      end++;
    gsize tail = b->len - end;
    memmove(b->data + ls, b->data + end, tail);
    g_byte_array_set_size(b, b->len - (end - ls));
    break;
  }
  case 2: { /* junk line: random bytes incl. control chars and NULs */
    gsize n = 1 + g_random_int_range(0, 64);
    guint8 *tmp = g_malloc(n + 1);
    for (gsize i = 0; i < n; i++)
      tmp[i] = (guint8)g_random_int_range(0, 256);
    tmp[n] = '\n';
    buf_insert(b, ls, tmp, n + 1);
    g_free(tmp);
    break;
  }
  case 3: { /* join with the next line (drop the newline) */
    if (le < b->len && b->data[le] == '\n') {
      g_byte_array_remove_index(b, le);
    }
    break;
  }
  default: { /* a lone NUL somewhere: readers must not trust NUL-termination */
    gsize p = g_random_int_range(0, b->len);
    guint8 nul = 0;
    buf_insert(b, p, &nul, 1);
    break;
  }
  }
  g_array_free(starts, TRUE);
}

/* Container-header corruption, aimed where the readers take sizes from:
 * ID3v2 synchsafe size, OGG page segment count + granule, RIFF chunk
 * sizes, FLAC metadata block length. Wrong magic falls through. */
static void op_header(GByteArray *b) {
  if (b->len < 16)
    return;
  const guint8 *d = b->data;
  if (!memcmp(d, "ID3", 3) && b->len >= 10) {
    for (int i = 0; i < 4; i++)
      ((guint8 *)d)[6 + i] = (guint8)g_random_int_range(0, 256);
  } else if (!memcmp(d, "OggS", 4) && b->len >= 28) {
    guint8 *w = (guint8 *)d;
    w[26] = (guint8)g_random_int_range(0, 256); /* segment count */
    for (int i = 6; i < 10; i++)
      w[i] = (guint8)g_random_int_range(0, 256); /* granule */
  } else if (!memcmp(d, "RIFF", 4) && b->len >= 24) {
    guint8 *w = (guint8 *)d;
    for (int i = 4; i < 8; i++)
      w[i] = (guint8)g_random_int_range(0, 256); /* RIFF size */
    for (int i = 16; i < 20; i++)
      w[i] = (guint8)g_random_int_range(0, 256); /* first subchunk size */
  } else if (!memcmp(d, "fLaC", 4) && b->len >= 18) {
    guint8 *w = (guint8 *)d;
    for (int i = 13; i < 16; i++)
      w[i] = (guint8)g_random_int_range(0, 256); /* block length */
  }
}

static void mutate(GByteArray *b, GPtrArray *corpus) {
  gint nops = 1 + g_random_int_range(0, 3);
  for (gint op = 0; op < nops; op++) {
    switch (g_random_int_range(0, 9)) {
    case 0: op_bitflip(b); break;
    case 1: op_edge_bytes(b); break;
    case 2: op_truncate(b); break;
    case 3: op_append(b); break;
    case 4: op_splice(b, corpus); break;
    case 5: op_overwrite(b); break;
    case 6: op_lines(b); break;
    case 7: op_header(b); break;
    default: op_dup_region(b); break;
    }
    cap_size(b);
  }
}

/* ------------------------------------------------------------------ */
/* Writer fuzz (RELEASE_GOALS 0.3.0 §3)                                */
/* ------------------------------------------------------------------ */

/* Cover-image sources for w_cover: the committed fixtures (JPEG first —
 * it exercises the SOF scan; PNG exercises the IHDR parse), falling back
 * to a built-in 67-byte 1x1 PNG so the target stays meaningful against a
 * corpus dir without them. Loaded once in main(); one is drawn per call
 * from the pass's seeded stream. */
static const guint8 kTinyPNG[] = {
  0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
  0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
  0x08, 0x00, 0x00, 0x00, 0x00, 0x3A, 0x7E, 0x9B, 0x55, 0x00, 0x00, 0x00,
  0x0A, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x60, 0x00, 0x00, 0x00,
  0x02, 0x00, 0x01, 0x48, 0xAF, 0xA4, 0x71, 0x00, 0x00, 0x00, 0x00, 0x49,
  0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82
};
static GPtrArray *g_imgs = NULL; /* GByteArray* entries */

static void load_cover_fixtures(const char *corpus_dir) {
  static const char *const names[] = {"cover_jpg.jpg", "cover_png.png",
                                      NULL};
  for (int i = 0; names[i]; i++) {
    char *p = g_build_filename(corpus_dir, names[i], NULL);
    gchar *d = NULL;
    gsize n = 0;
    if (g_file_get_contents(p, &d, &n, NULL) && n > 0) {
      GByteArray *img = g_byte_array_new();
      g_byte_array_append(img, (const guint8 *)d, n);
      g_ptr_array_add(g_imgs, img);
    }
    g_free(d);
    g_free(p);
  }
  if (g_imgs->len == 0) {
    GByteArray *img = g_byte_array_new();
    g_byte_array_append(img, kTinyPNG, sizeof(kTinyPNG));
    g_ptr_array_add(g_imgs, img);
  }
}

/* Copy the mutant slot into the writers' scratch target: a writer may
 * rename over its target, while the slot must stay the pristine mutant
 * fuzz_last.txt points at. */
static gboolean slot_to_wslot(const char *slot, const char *wslot) {
  gchar *data = NULL;
  gsize n = 0;
  if (!g_file_get_contents(slot, &data, &n, NULL))
    return FALSE;
  gboolean ok = g_file_set_contents(wslot, data, (gssize)n, NULL);
  g_free(data);
  return ok;
}

static void img_free(gpointer p) { g_byte_array_unref((GByteArray *)p); }

/* Lightly mutate an image copy in place: header-region bit flips, or a
 * truncation near the magic. Most mutants stay valid images (the writer
 * embeds them); the broken ones exercise the sniffer's refusal paths. */
static void mutate_image(GByteArray *b) {
  gsize lim = MIN(b->len, (gsize)64);
  if (lim == 0)
    return;
  if (g_random_int_range(0, 100) < 60) {
    guint flips = 1 + g_random_int_range(0, 3);
    for (guint i = 0; i < flips; i++) {
      gsize p = g_random_int_range(0, lim);
      b->data[p] ^= (guint8)(1u << g_random_int_range(0, 8));
    }
  } else if (b->len > 1) {
    gsize nl = g_random_int_range(1, lim + 1);
    if (nl < b->len)
      g_byte_array_set_size(b, nl);
  }
}

/* Long-value blobs for w_tags: mixed printable/control/UTF-8-lead bytes,
 * NUL-terminated, built once in main() from the seeded stream. */
static char *g_blob_1k = NULL, *g_blob_64k = NULL;

static void build_blob(char **out, gsize n) {
  char *s = g_malloc(n + 1);
  for (gsize i = 0; i < n; i++) {
    switch (g_random_int_range(0, 6)) {
    case 0: s[i] = 'A'; break;
    case 1: s[i] = (char)g_random_int_range(0x20, 0x7F); break;
    case 2: s[i] = (char)g_random_int_range(1, 32); break; /* control, not NUL */
    case 3: s[i] = (char)g_random_int_range(0xC2, 0xF5); break; /* UTF-8 leads */
    case 4: s[i] = (char)g_random_int_range(0x80, 0xC0); break; /* continuations */
    default: s[i] = 'x'; break;
    }
  }
  s[n] = '\0';
  *out = s;
}

/* One field's change for w_tags: ~45% untouched (NULL), ~15% an explicit
 * delete (""), the rest from the pool — benign to adversarial-but-legal
 * bytes (the writers take raw strings; frame serialization must not choke
 * on long runs, control chars, multibyte or invalid UTF-8). Draws from
 * the pass's seeded stream, so the sequence stays replayable. */
static const char *const kPool[] = {
  "", "X", "3/99999", "0", "12", "\t\t", "%s%s%s",
  "<?xml version=\"1.0\"?>", "héllo→世界", "\xC0\x80\xFF",
  "a,b=c", " ", "-", "\x01\x02", NULL
};

static const char *pick_change(void) {
  gint r = g_random_int_range(0, 100);
  if (r < 45)
    return NULL; /* leave this field untouched */
  if (r < 60)
    return ""; /* explicit delete */
  if (r < 88)
    return kPool[g_random_int_range(0, G_N_ELEMENTS(kPool) - 1)];
  return (g_random_int_range(0, 2)) ? g_blob_1k : g_blob_64k;
}

/* ------------------------------------------------------------------ */
/* Targets                                                             */
/* ------------------------------------------------------------------ */

static void run_target(const char *slot, const char *wslot,
                       const char *target) {
  if (!strcmp(target, "tags")) {
    MetaTags t;
    meta_read_tags(slot, &t);
    meta_tags_free(&t);
  } else if (!strcmp(target, "cover")) {
    char *mime = NULL, *b64 = NULL;
    meta_read_cover(slot, &mime, &b64);
    g_free(mime);
    g_free(b64);
  } else if (!strcmp(target, "duration")) {
    (void)meta_duration_seconds(slot);
  } else if (!strcmp(target, "m3u")) {
    GError *err = NULL;
    guint missing = 0;
    GList *entries = m3u_parse(slot, &missing, &err);
    m3u_entries_free(entries);
    g_clear_error(&err);
  } else if (!strcmp(target, "favorites")) {
    GHashTable *h = favorites_load(slot);
    g_hash_table_destroy(h);
  } else if (!strcmp(target, "w_tags")) {
    /* The writers rename over their target: they consume a scratch copy,
     * leaving the slot the pristine mutant fuzz_last.txt points at. */
    if (!slot_to_wslot(slot, wslot))
      return;
    MetaTagChanges ch;
    memset(&ch, 0, sizeof(ch));
    ch.title = pick_change();
    ch.artist = pick_change();
    ch.album = pick_change();
    ch.album_artist = pick_change();
    ch.track = pick_change();
    ch.disc = pick_change();
    ch.date = pick_change();
    ch.genre = pick_change();
    ch.comment = pick_change();
    meta_write_tags(wslot, &ch);
  } else if (!strcmp(target, "w_cover")) {
    if (!slot_to_wslot(slot, wslot))
      return;
    const GByteArray *src =
        g_ptr_array_index(g_imgs, g_random_int_range(0, g_imgs->len));
    GByteArray *img = g_byte_array_new();
    g_byte_array_append(img, src->data, src->len);
    if (g_random_int_range(0, 100) < 50)
      mutate_image(img); /* half the draws fuzz the sniffer itself */
    char *b64 = g_base64_encode((const char *)img->data, img->len);
    meta_write_cover(wslot, b64, 0);
    g_free(b64);
    g_byte_array_unref(img);
  } else if (!strcmp(target, "w_remove")) {
    if (!slot_to_wslot(slot, wslot))
      return;
    meta_write_cover(wslot, NULL, 1);
  }
}

/* Read targets first (they must see the pristine slot even if the write
 * targets' scratch-copy discipline ever changes), writers last. */
static const char *TARGETS[] = {"tags",     "cover",     "duration", "m3u",
                                "favorites", "w_tags",  "w_cover",
                                "w_remove", NULL};

/* ------------------------------------------------------------------ */
/* Driver                                                              */
/* ------------------------------------------------------------------ */

static void mark(const char *last_path, guint seed, guint pass, guint iter,
                 const char *corpus_name, const char *target,
                 const char *slot) {
  char *s = g_strdup_printf(
      "seed=%u pass=%u iter=%u corpus=%s target=%s\nslot=%s\n",
      seed, pass, iter, corpus_name, target, slot);
  g_file_set_contents(last_path, s, -1, NULL);
  g_free(s);
}

int main(int argc, char **argv) {
  guint iters = (argc > 1) ? (guint)g_ascii_strtoull(argv[1], NULL, 10) : 60;
  if (iters == 0)
    iters = 60;
  guint base_seed =
      (argc > 2) ? (guint)g_ascii_strtoull(argv[2], NULL, 10) : 0x43415343;

  const char *es = g_getenv("FUZZ_SECONDS");
  guint seconds = es ? (guint)g_ascii_strtoull(es, NULL, 10) : 0;
  const char *corpus_dir = g_getenv("FUZZ_CORPUS");
  if (!corpus_dir || !corpus_dir[0])
    corpus_dir = "testaudio";

  char *tmp = NULL;
  const char *et = g_getenv("FUZZ_TMP");
  if (et && et[0]) {
    tmp = g_strdup(et);
    if (g_mkdir_with_parents(tmp, 0755) != 0) {
      g_printerr("[fuzz] cannot create FUZZ_TMP '%s'\n", tmp);
      return 2;
    }
  } else {
    /* P_tmpdir, not g_get_tmp_dir(): a TMPDIR pointing at a slow mount
     * (seen locally: ~700x slower small-file writes than /tmp) would
     * throttle the per-mutant slot and pointer writes. /tmp is the fast,
     * predictable choice for a fuzz scratch dir; fall back to the auto
     * tmpdir when /tmp is not writable. */
    char *tmpl = g_build_filename(P_tmpdir, "cascara-fuzz-XXXXXX", NULL);
    if (mkdtemp(tmpl)) {
      tmp = tmpl; /* mkdtemp returns tmpl on success */
    } else {
      g_free(tmpl);
      tmp = g_dir_make_tmp("cascara-fuzz-XXXXXX", NULL);
    }
    if (!tmp) {
      g_printerr("[fuzz] cannot create a tmpdir\n");
      return 2;
    }
  }
  char *slot = g_build_filename(tmp, "fuzz_slot.bin", NULL);
  char *last = g_build_filename(tmp, "fuzz_last.txt", NULL);
  char *wslot = g_build_filename(tmp, "fuzz_wslot.bin", NULL);

  /* Corpus: every media/playlist fixture in the dir, name-sorted so the
   * seed fully determines the run. */
  GPtrArray *corpus = g_ptr_array_new_with_free_func(corpus_file_free);
  GDir *dir = g_dir_open(corpus_dir, 0, NULL);
  if (!dir) {
    g_printerr("[fuzz] cannot open corpus dir '%s'\n", corpus_dir);
    return 2;
  }
  const char *name;
  while ((name = g_dir_read_name(dir)) != NULL) {
    if (!has_ext(name))
      continue;
    char *path = g_build_filename(corpus_dir, name, NULL);
    gchar *data = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &data, &len, NULL)) {
      g_free(path);
      continue;
    }
    CorpusFile *cf = g_new0(CorpusFile, 1);
    cf->name = g_strdup(name);
    cf->data = (guint8 *)data;
    cf->len = len;
    g_ptr_array_add(corpus, cf);
    g_free(path);
  }
  g_dir_close(dir);
  if (corpus->len == 0) {
    g_printerr("[fuzz] no corpus files in '%s'\n", corpus_dir);
    return 2;
  }
  g_ptr_array_sort(corpus, cmp_corpus);

  /* Writer-fuzz inputs: cover-image fixtures + the long-value blobs. */
  g_imgs = g_ptr_array_new_with_free_func(img_free);
  load_cover_fixtures(corpus_dir);
  build_blob(&g_blob_1k, 1024);
  build_blob(&g_blob_64k, 65536);

  g_printerr("[fuzz] start: %u corpus files, %u iters/file/pass, base seed %u, "
             "budget %us, tmp %s\n",
             corpus->len, iters, base_seed, seconds, tmp);
  mark(last, base_seed, 0, 0, "(driver start)", "-", slot);

  GTimer *timer = g_timer_new();
  guint pass = 0, total = 0;
  gdouble elapsed;
  do {
    guint pseed = base_seed + pass * 7919u;
    g_random_set_seed(pseed);
    for (guint ci = 0; ci < corpus->len; ci++) {
      CorpusFile *cf = g_ptr_array_index(corpus, ci);
      for (guint it = 0; it < iters; it++) {
        GByteArray *b = g_byte_array_new();
        if (cf->len > 0) {
          g_byte_array_set_size(b, cf->len);
          memcpy(b->data, cf->data, cf->len);
        }
        mutate(b, corpus);
        g_file_set_contents(slot, b->len ? (const char *)b->data : "",
                            b->len, NULL);
        for (int t = 0; TARGETS[t]; t++) {
          mark(last, pseed, pass, it, cf->name, TARGETS[t], slot);
          run_target(slot, wslot, TARGETS[t]);
        }
        total++;
        g_byte_array_unref(b);
        if ((total % 256) == 0) {
          elapsed = g_timer_elapsed(timer, NULL);
          g_printerr("[fuzz] pass=%u mutants=%u elapsed=%.0fs pseed=%u\n",
                     pass, total, elapsed, pseed);
        }
        if (seconds && g_timer_elapsed(timer, NULL) >= (gdouble)seconds)
          goto done;
      }
      if (seconds && g_timer_elapsed(timer, NULL) >= (gdouble)seconds)
        goto done;
    }
    pass++;
  } while (seconds && g_timer_elapsed(timer, NULL) <= (gdouble)seconds);
done:
  elapsed = g_timer_elapsed(timer, NULL);
  g_printerr("[fuzz] PASS: %u mutants x %d targets, %u pass(es) over %u corpus "
             "files, %.1fs (base seed %u)\n",
             total, (int)(sizeof(TARGETS) / sizeof(TARGETS[0])) - 1, pass,
             corpus->len, elapsed, base_seed);

  g_timer_destroy(timer);
  if (!et || !et[0]) {
    /* Auto tmpdir: remove it on a clean exit only — a crashing run never
     * gets here, so the slot + pointer survive for the bug report. The
     * Fuzz workflow points FUZZ_TMP at the repo and keeps everything. */
    unlink(slot);
    unlink(wslot);
    unlink(last);
    rmdir(tmp);
  }
  g_free(slot);
  g_free(wslot);
  g_free(last);
  g_free(tmp);
  g_ptr_array_free(corpus, TRUE); /* corpus_file_free per entry */
  g_ptr_array_free(g_imgs, TRUE); /* g_byte_array_unref per entry */
  g_free(g_blob_1k);
  g_free(g_blob_64k);
  return 0;
}
