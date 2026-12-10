/* Smart playlist core tests (RELEASE_GOALS 0.2.0 §1): rule evaluation,
 * serialization round-trips and keyfile persistence. Plain C, no framework:
 * same style as the metadata, m3u and favorites suites; run via CTest from
 * the source directory (see CMakeLists.txt). */
#include "src/smart.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static Track mk_track(const char *path, const char *title, const char *artist,
                      const char *album, const char *date, double duration) {
  Track t;
  memset(&t, 0, sizeof t);
  t.path = (char *)path;
  t.title = (char *)title;
  t.artist = (char *)artist;
  t.album = (char *)album;
  t.date = (char *)date;
  t.duration = duration;
  return t;
}

static void test_eval_and(void) {
  /* The goals' own definition of done, verbatim: "Artist starts with A"
   * AND "Year > 2000". */
  SmartPlaylist *p = smart_playlist_new("starts A, after 2000");
  p->rules = g_list_append(p->rules,
                           smart_rule_new(SMART_FIELD_ARTIST, SMART_OP_STARTS_WITH, "a"));
  p->rules = g_list_append(p->rules,
                           smart_rule_new(SMART_FIELD_YEAR, SMART_OP_GREATER, "2000"));
  Track hit = mk_track("/m/a.mp3", "One", "Alpha Band", "Al", "2003-05-01", 100);
  Track wrong_artist = mk_track("/m/b.mp3", "Two", "Beta Band", "Al", "2003", 100);
  Track wrong_year = mk_track("/m/c.mp3", "Three", "Alpha Band", "Al", "1999", 100);
  Track undated = mk_track("/m/d.mp3", "Four", "Alpha Band", "Al", NULL, 100);
  assert(smart_eval(p, &hit) == TRUE);
  assert(smart_eval(p, &wrong_artist) == FALSE);
  assert(smart_eval(p, &wrong_year) == FALSE);
  assert(smart_eval(p, &undated) == FALSE); /* undated loses "greater" */
  smart_playlist_free(p);
  printf("AND of starts-with + year-greater ok\n");
}

static void test_ops(void) {
  Track t = mk_track("/music/alpha/song.mp3", "Shine On", "Pink Floyd",
                     "Dark Side of the Moon", "1973", 258);
  SmartRule *ops[] = {
      /* case-insensitive contains */
      smart_rule_new(SMART_FIELD_ALBUM, SMART_OP_CONTAINS, "dark side"),
      /* case-insensitive equals on the reduced year, not the date string */
      smart_rule_new(SMART_FIELD_YEAR, SMART_OP_EQUALS, "1973"),
      /* case-insensitive starts-with on the path */
      smart_rule_new(SMART_FIELD_PATH, SMART_OP_STARTS_WITH, "/MUSIC/ALPHA"),
      /* lexicographic greater on a text field */
      smart_rule_new(SMART_FIELD_TITLE, SMART_OP_GREATER, "Shine"),
  };
  for (gsize i = 0; i < sizeof ops / sizeof ops[0]; i++) {
    SmartPlaylist *p = smart_playlist_new("ops");
    p->rules = g_list_append(p->rules, ops[i]);
    assert(smart_eval(p, &t) == TRUE);
    smart_playlist_free(p);
  }
  /* the lexicographic greater really is directional */
  SmartPlaylist *p = smart_playlist_new("ops");
  p->rules = g_list_append(p->rules,
                           smart_rule_new(SMART_FIELD_TITLE, SMART_OP_GREATER, "zzz"));
  assert(smart_eval(p, &t) == FALSE);
  smart_playlist_free(p);
  /* numeric greater on length, and unknown length loses */
  p = smart_playlist_new("len");
  p->rules = g_list_append(p->rules,
                           smart_rule_new(SMART_FIELD_LENGTH, SMART_OP_GREATER, "200"));
  assert(smart_eval(p, &t) == TRUE);
  Track short_unknown = t;
  short_unknown.duration = -1;
  assert(smart_eval(p, &short_unknown) == FALSE);
  smart_playlist_free(p);
  printf("contains / equals / starts-with / greater ok\n");
}

static void test_empty_rules_match_nothing(void) {
  SmartPlaylist *p = smart_playlist_new("empty");
  Track t = mk_track("/m/a.mp3", "One", "Alpha", "Al", "2003", 100);
  assert(smart_eval(p, &t) == FALSE);
  smart_playlist_free(p);
  printf("empty rule set matches nothing ok\n");
}

static void test_serialize_roundtrip(void) {
  /* A value carrying '|' must survive: only the first two separators count. */
  SmartRule *r = smart_rule_new(SMART_FIELD_PATH, SMART_OP_CONTAINS, "a|b|c");
  char *s = smart_rule_serialize(r);
  assert(g_strcmp0(s, "path|contains|a|b|c") == 0);
  SmartRule *back = smart_rule_parse(s);
  assert(back);
  assert(back->field == SMART_FIELD_PATH);
  assert(back->op == SMART_OP_CONTAINS);
  assert(g_strcmp0(back->value, "a|b|c") == 0);
  smart_rule_free(back);
  g_free(s);
  /* Unknown tokens degrade to no rule, not to a crash. */
  assert(smart_rule_parse("genre|contains|x") == NULL);
  assert(smart_rule_parse("title|regex|x") == NULL);
  assert(smart_rule_parse("title") == NULL);
  smart_rule_free(r);
  printf("serialization round-trip + bad-token degradation ok\n");
}

static void test_keyfile_persistence(void) {
  GKeyFile *kf = g_key_file_new();
  /* A named-playlist-shaped group must be ignored: named playlists share
   * this keyfile and never carry "rules". */
  g_key_file_set_string_list(kf, "Road Trip", "tracks", (const char *const []){
    "/m/a.mp3", NULL}, 1);
  SmartPlaylist *one = smart_playlist_new("starts A, after 2000");
  one->rules = g_list_append(one->rules,
                             smart_rule_new(SMART_FIELD_ARTIST, SMART_OP_STARTS_WITH, "a"));
  one->rules = g_list_append(one->rules,
                             smart_rule_new(SMART_FIELD_YEAR, SMART_OP_GREATER, "2000"));
  SmartPlaylist *two = smart_playlist_new("long ones");
  two->rules = g_list_append(two->rules,
                             smart_rule_new(SMART_FIELD_LENGTH, SMART_OP_GREATER, "300"));
  GList *store = g_list_append(g_list_append(NULL, one), two);
  smart_store(kf, store);
  /* smart_store copies what it serializes; the test still owns one/two. */
  g_list_free_full(store, (GDestroyNotify)smart_playlist_free);

  GList *loaded = smart_load(kf);
  assert(g_list_length(loaded) == 2); /* the "Road Trip" group stays out */
  SmartPlaylist *l0 = loaded->data;
  assert(g_strcmp0(l0->name, "starts A, after 2000") == 0);
  assert(g_list_length(l0->rules) == 2);
  SmartPlaylist *l1 = loaded->next->data;
  assert(g_strcmp0(l1->name, "long ones") == 0);
  assert(g_list_length(l1->rules) == 1);
  /* The reloaded playlist still evaluates: persistence is not just storage. */
  Track hit = mk_track("/m/a.mp3", "One", "Alpha Band", "Al", "2003", 100);
  assert(smart_eval(l0, &hit) == TRUE);
  g_list_free_full(loaded, (GDestroyNotify)smart_playlist_free);
  g_key_file_free(kf);
  printf("keyfile store/load round-trip, named groups ignored ok\n");
}

static void test_upsert(void) {
  GList *store = NULL;
  SmartPlaylist *a = smart_playlist_new("first");
  a->rules = g_list_append(
      a->rules, smart_rule_new(SMART_FIELD_TITLE, SMART_OP_CONTAINS, "x"));
  smart_upsert(&store, a); /* takes ownership */
  SmartPlaylist *b = smart_playlist_new("second");
  b->rules = g_list_append(
      b->rules, smart_rule_new(SMART_FIELD_YEAR, SMART_OP_GREATER, "2000"));
  smart_upsert(&store, b);
  assert(g_list_length(store) == 2);

  /* Same name replaces in place: order kept, no duplicate entry, and the
   * replacement evaluates under its new rule (the dialog's save path). */
  SmartPlaylist *a2 = smart_playlist_new("first");
  a2->rules = g_list_append(
      a2->rules, smart_rule_new(SMART_FIELD_PATH, SMART_OP_CONTAINS, "y"));
  smart_upsert(&store, a2);
  assert(g_list_length(store) == 2);
  SmartPlaylist *l0 = store->data;
  assert(g_strcmp0(l0->name, "first") == 0);
  assert(g_list_length(l0->rules) == 1);
  assert(g_strcmp0(((SmartRule *)l0->rules->data)->value, "y") == 0);
  Track t = mk_track("/m/y.mp3", "One", "Alpha", "Al", "2003", 100);
  assert(smart_eval(l0, &t) == TRUE);

  g_list_free_full(store, (GDestroyNotify)smart_playlist_free);
  printf("upsert replaces in place, appends when new ok\n");
}

int main(void) {
  test_eval_and();
  test_ops();
  test_empty_rules_match_nothing();
  test_serialize_roundtrip();
  test_keyfile_persistence();
  test_upsert();
  printf("smart: all ok\n");
  return 0;
}
