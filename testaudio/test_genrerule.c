/* Genre rules over the 0.3.0 reader's mapping (RELEASE_GOALS 0.4.0 §3
 * "Play counts & last played" DoD): "genre rule matches the 0.3.0 reader's
 * mapping (numeric ID3v1 TCON resolved to names)". This suite is the seam
 * between the two modules: it reads the genre fixtures through the REAL
 * reader (meta_read_tags, exactly as add_tracks_ext does), builds Tracks
 * the same way the ingest path builds them, and evaluates smart genre
 * rules over the result — so "genre equals Reggae" matching gen_v23_num.mp3
 * (whose raw TCON is the numeric reference 17) is pinned, not assumed.
 * Plain C, no framework; run via CTest from the source directory. */
#include "src/smart.h"
#include "src/meta_c.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* One fixture read the way the ingest path reads it: a Track whose genre
 * (and friends) come from the reader, "" when the file carries none. */
static Track track_for(const char *file) {
  Track t;
  memset(&t, 0, sizeof t);
  t.path = (char *)file;
  MetaTags tags;
  meta_read_tags(file, &tags);
  t.title = g_strdup(tags.title ? tags.title : "");
  t.artist = g_strdup(tags.artist ? tags.artist : "");
  t.album = g_strdup(tags.album ? tags.album : "");
  t.date = g_strdup(tags.date ? tags.date : "");
  t.genre = g_strdup(tags.genre ? tags.genre : "");
  meta_tags_free(&tags);
  return t;
}

/* Does rule (field, op, value) match track t? */
static gboolean matches(SmartField field, SmartOp op, const char *value,
                        const Track *t) {
  SmartPlaylist *p = smart_playlist_new("rule");
  p->rules = g_list_append(p->rules, smart_rule_new(field, op, value));
  gboolean hit = smart_eval(p, t);
  smart_playlist_free(p);
  return hit;
}

int main(void) {
  /* The DoD's own case: ID3v2.3 with the numeric TCON reference "17".
   * The reader resolves it to the table name; the rule sees the name. */
  Track num = track_for("testaudio/gen_v23_num.mp3");
  assert(g_strcmp0(num.genre, "Reggae") == 0); /* reader's mapping */
  assert(matches(SMART_FIELD_GENRE, SMART_OP_EQUALS, "Reggae", &num));
  assert(matches(SMART_FIELD_GENRE, SMART_OP_CONTAINS, "reggae", &num));
  assert(!matches(SMART_FIELD_GENRE, SMART_OP_EQUALS, "17", &num));
  assert(!matches(SMART_FIELD_GENRE, SMART_OP_CONTAINS, "17", &num));

  /* Free-text genres pass through the same rules unchanged. */
  Track ogg = track_for("testaudio/gen_ogg_genre.ogg");
  assert(g_strcmp0(ogg.genre, "Dubstep") == 0);
  assert(matches(SMART_FIELD_GENRE, SMART_OP_EQUALS, "Dubstep", &ogg));
  assert(!matches(SMART_FIELD_GENRE, SMART_OP_EQUALS, "Reggae", &ogg));

  /* Vorbis GENRE stays as-is (0.3.0 §1's documented split): the numeric
   * string the file carries is the value rules match against. */
  Track flac = track_for("testaudio/gen_flac_genre.flac");
  assert(g_strcmp0(flac.genre, "16") == 0);
  assert(matches(SMART_FIELD_GENRE, SMART_OP_EQUALS, "16", &flac));

  /* Multi-value TCON ("Rock; Other") and the empty case: contains finds
   * each part; an untagged file matches no genre rule. */
  Track refs = track_for("testaudio/gen_v24_refs.mp3");
  assert(matches(SMART_FIELD_GENRE, SMART_OP_CONTAINS, "rock", &refs));
  assert(matches(SMART_FIELD_GENRE, SMART_OP_CONTAINS, "other", &refs));
  assert(!matches(SMART_FIELD_GENRE, SMART_OP_EQUALS, "Rock", &refs));

  Track plain = track_for("testaudio/t1.wav");
  assert(plain.genre[0] == '\0');
  assert(!matches(SMART_FIELD_GENRE, SMART_OP_CONTAINS, "a", &plain));

  /* A genre rule combined with the play_count rule of the same bullet:
   * both fields live on the same Track, AND-ed as always. */
  SmartPlaylist *hot = smart_playlist_new("hot reggae");
  hot->rules = g_list_append(hot->rules,
      smart_rule_new(SMART_FIELD_GENRE, SMART_OP_EQUALS, "Reggae"));
  hot->rules = g_list_append(hot->rules,
      smart_rule_new(SMART_FIELD_PLAY_COUNT, SMART_OP_GREATER, "1"));
  Track t = track_for("testaudio/gen_v23_num.mp3");
  t.play_count = 1;
  assert(smart_eval(hot, &t) == FALSE);
  t.play_count = 2;
  assert(smart_eval(hot, &t) == TRUE);
  smart_playlist_free(hot);

  g_free(num.genre); g_free(ogg.genre); g_free(flac.genre);
  g_free(refs.genre); g_free(plain.genre);
  /* The other fields came from the reader too — free them all (the suite
   * runs under the sanitizers build like every other ctest). */
  g_free(num.title); g_free(num.artist); g_free(num.album); g_free(num.date);
  g_free(ogg.title); g_free(ogg.artist); g_free(ogg.album); g_free(ogg.date);
  g_free(flac.title); g_free(flac.artist); g_free(flac.album);
  g_free(flac.date);
  g_free(refs.title); g_free(refs.artist); g_free(refs.album);
  g_free(refs.date);
  g_free(plain.title); g_free(plain.artist); g_free(plain.album);
  g_free(plain.date);
  g_free(t.title); g_free(t.artist); g_free(t.album);
  g_free(t.date); g_free(t.genre);
  printf("genre_rule: reader mapping and smart rules agree ok\n");
  return 0;
}
