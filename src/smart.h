#pragma once
/* Smart playlists (RELEASE_GOALS 0.2.0 §1): saved rule sets evaluated live
 * into a virtual playlist. This header is the whole data side — rule model,
 * evaluation, keyfile persistence. The edit dialog, the picker entry and the
 * live-refresh wiring live in playlist.c / ui.c on top of it. */
#include <glib.h>

#include "cascara.h"

typedef enum {
  SMART_FIELD_TITLE,
  SMART_FIELD_ARTIST,
  SMART_FIELD_ALBUM,
  SMART_FIELD_YEAR,
  SMART_FIELD_LENGTH,
  SMART_FIELD_PATH,
  /* 0.4.0 §3 "Play counts & last played": the genre field 0.3.0 §1
   * explicitly deferred, plus play_count as a numeric greater-than rule.
   * Appended after the 0.2.0 fields on purpose: serialized rules name
   * fields, so keyfiles written by older builds keep parsing, and the
   * edit dialog's dropdowns map enum<->index only at build time. */
  SMART_FIELD_GENRE,
  SMART_FIELD_PLAY_COUNT,
  SMART_FIELD_N
} SmartField;

typedef enum {
  SMART_OP_CONTAINS,
  SMART_OP_EQUALS,
  SMART_OP_STARTS_WITH,
  SMART_OP_GREATER,
  SMART_OP_N
} SmartOp;

typedef struct {
  SmartField field;
  SmartOp op;
  char *value; /* owned; may be empty */
} SmartRule;

typedef struct {
  char *name;  /* owned; normalized before it gets here */
  GList *rules; /* SmartRule* */
} SmartPlaylist;

SmartRule *smart_rule_new(SmartField field, SmartOp op, const char *value);
void smart_rule_free(SmartRule *rule);
SmartPlaylist *smart_playlist_new(const char *name);
void smart_playlist_free(SmartPlaylist *p);

/* One rule per serialized string: "field|op|value". The first two '|' are
 * separators; the value may contain further ones. Parsing returns NULL on an
 * unknown field or op, so a hand-edited keyfile degrades to "no rule"
 * instead of dragging the whole playlist down. */
char *smart_rule_serialize(const SmartRule *rule);
SmartRule *smart_rule_parse(const char *serialized);

/* Every rule must match (AND-combined; OR is a stretch per the goals). A
 * track missing a field's value can never satisfy "greater" on it — "Year >
 * 2000" must not sweep in undated tracks. An empty rule set matches nothing:
 * a playlist that means "everything" is what the picker's plain entries are
 * for. */
gboolean smart_eval(const SmartPlaylist *p, const Track *track);

/* Keyfile persistence: one group per smart playlist, group name = playlist
 * name, "rules" = the serialized string array. Named playlists never carry a
 * "rules" key, so both kinds coexist in the same keyfile and smart_load()
 * ignores everything else. */
void smart_store(GKeyFile *kf, const GList *playlists);
GList *smart_load(GKeyFile *kf);

/* Insert or replace by name: a playlist whose (normalized) name is already
 * in the store takes its place, keeping the list order; otherwise it is
 * appended. Takes ownership of p either way — the edit dialog uses this so
 * saving over an existing smart playlist replaces its rules in place. */
void smart_upsert(GList **store, SmartPlaylist *p);
