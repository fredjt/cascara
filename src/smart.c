#include "smart.h"

#include <string.h>

static const char *FIELD_NAMES[SMART_FIELD_N] = {
    "title", "artist", "album", "year", "length", "path", "genre",
    "play_count"};
static const char *OP_NAMES[SMART_OP_N] = {
    "contains", "equals", "starts-with", "greater"};

static SmartField field_from_name(const char *name) {
  for (int i = 0; i < SMART_FIELD_N; i++)
    if (g_strcmp0(FIELD_NAMES[i], name) == 0)
      return (SmartField)i;
  return SMART_FIELD_N;
}

static SmartOp op_from_name(const char *name) {
  for (int i = 0; i < SMART_OP_N; i++)
    if (g_strcmp0(OP_NAMES[i], name) == 0)
      return (SmartOp)i;
  return SMART_OP_N;
}

SmartRule *smart_rule_new(SmartField field, SmartOp op, const char *value) {
  SmartRule *r = g_new0(SmartRule, 1);
  r->field = field;
  r->op = op;
  r->value = g_strdup(value ? value : "");
  return r;
}

void smart_rule_free(SmartRule *rule) {
  if (!rule)
    return;
  g_free(rule->value);
  g_free(rule);
}

SmartPlaylist *smart_playlist_new(const char *name) {
  SmartPlaylist *p = g_new0(SmartPlaylist, 1);
  p->name = g_strdup(name);
  return p;
}

void smart_playlist_free(SmartPlaylist *p) {
  if (!p)
    return;
  g_list_free_full(p->rules, (GDestroyNotify)smart_rule_free);
  g_free(p->name);
  g_free(p);
}

char *smart_rule_serialize(const SmartRule *rule) {
  if (!rule || rule->field >= SMART_FIELD_N || rule->op >= SMART_OP_N)
    return NULL;
  return g_strdup_printf("%s|%s|%s", FIELD_NAMES[rule->field],
                         OP_NAMES[rule->op], rule->value);
}

SmartRule *smart_rule_parse(const char *serialized) {
  if (!serialized)
    return NULL;
  /* max_tokens 3: the third piece keeps whatever '|' the value carries. */
  char **parts = g_strsplit(serialized, "|", 3);
  SmartRule *r = NULL;
  if (parts[0] && parts[1] && parts[2]) {
    SmartField f = field_from_name(parts[0]);
    SmartOp o = op_from_name(parts[1]);
    if (f < SMART_FIELD_N && o < SMART_OP_N)
      r = smart_rule_new(f, o, parts[2]);
  }
  g_strfreev(parts);
  return r;
}

/* The track's text for a field. Year reduces to its leading digits so
 * "equals 2003" means the year, not the whole date string; length renders
 * its seconds. Missing values come back as empty strings. */
static const char *field_text(const Track *t, SmartField f, char *buf,
                              gsize bufsz) {
  switch (f) {
  case SMART_FIELD_TITLE:
    return t->title ? t->title : "";
  case SMART_FIELD_ARTIST:
    return t->artist ? t->artist : "";
  case SMART_FIELD_ALBUM:
    return t->album ? t->album : "";
  case SMART_FIELD_PATH:
    return t->path ? t->path : "";
  case SMART_FIELD_GENRE:
    /* The reader resolves numeric ID3v1 TCON references to names before
     * the value gets here (0.3.0 §1), so "Reggae", never "17" — pinned by
     * the genre_rule suite reading the fixtures through metadata.cpp. */
    return t->genre ? t->genre : "";
  case SMART_FIELD_PLAY_COUNT:
    /* Always present (0 when never played), so the "missing value loses
     * greater" rule below never trips on it. */
    g_snprintf(buf, bufsz, "%" G_GINT64_FORMAT, t->play_count);
    return buf;
  case SMART_FIELD_YEAR: {
    if (!t->date)
      return "";
    const char *end = t->date;
    while (*end >= '0' && *end <= '9' && end < t->date + 4)
      end++;
    if (end == t->date)
      return ""; /* no leading year */
    g_snprintf(buf, bufsz, "%.*s", (gint)(end - t->date), t->date);
    return buf;
  }
  case SMART_FIELD_LENGTH:
    if (t->duration < 0)
      return "";
    g_snprintf(buf, bufsz, "%g", t->duration);
    return buf;
  default:
    return "";
  }
}

static gboolean casefold_contains(const char *hay, const char *needle) {
  char *a = g_utf8_casefold(hay, -1), *b = g_utf8_casefold(needle, -1);
  gboolean hit = strstr(a, b) != NULL;
  g_free(a);
  g_free(b);
  return hit;
}

static gboolean casefold_equals(const char *a0, const char *b0) {
  char *a = g_utf8_casefold(a0, -1), *b = g_utf8_casefold(b0, -1);
  gboolean hit = g_strcmp0(a, b) == 0;
  g_free(a);
  g_free(b);
  return hit;
}

static gboolean casefold_prefix(const char *hay, const char *prefix) {
  char *a = g_utf8_casefold(hay, -1), *b = g_utf8_casefold(prefix, -1);
  gboolean hit = g_str_has_prefix(a, b);
  g_free(a);
  g_free(b);
  return hit;
}

static gboolean rule_matches(const SmartRule *r, const Track *t) {
  char buf[64];
  const char *tv = field_text(t, r->field, buf, sizeof buf);
  switch (r->op) {
  case SMART_OP_CONTAINS:
    return casefold_contains(tv, r->value);
  case SMART_OP_EQUALS:
    return casefold_equals(tv, r->value);
  case SMART_OP_STARTS_WITH:
    return casefold_prefix(tv, r->value);
  case SMART_OP_GREATER:
    if (r->field == SMART_FIELD_YEAR || r->field == SMART_FIELD_LENGTH ||
        r->field == SMART_FIELD_PLAY_COUNT) {
      /* A track without the value loses outright: "Year > 2000" must not
       * sweep in undated tracks. (Play count is always present — 0 — so
       * "Play count > 1" simply excludes the never-played.) */
      if (!tv[0])
        return FALSE;
      return g_ascii_strtod(tv, NULL) > g_ascii_strtod(r->value, NULL);
    }
    return g_strcmp0(tv, r->value) > 0;
  default:
    return FALSE;
  }
}

gboolean smart_eval(const SmartPlaylist *p, const Track *t) {
  if (!p || !t)
    return FALSE;
  /* An empty rule set matches nothing: a view bound to zero criteria shows
   * no tracks rather than the whole library (the vacuous-AND reading). */
  if (!p->rules)
    return FALSE;
  for (GList *l = p->rules; l; l = l->next)
    if (!rule_matches(l->data, t))
      return FALSE;
  return TRUE;
}

static char **rules_to_array(const GList *rules, gsize *n) {
  /* g_list_length predates const correctness; the list is only read here. */
  gsize count = g_list_length((GList *)rules);
  char **arr = g_new0(char *, count + 1);
  gsize i = 0;
  for (const GList *l = rules; l; l = l->next)
    arr[i++] = smart_rule_serialize(l->data);
  *n = count;
  return arr;
}

static GList *array_to_rules(char **arr, gsize n) {
  GList *rules = NULL;
  for (gsize i = 0; i < n; i++) {
    SmartRule *r = smart_rule_parse(arr[i]);
    if (r)
      rules = g_list_append(rules, r);
  }
  return rules;
}

void smart_store(GKeyFile *kf, const GList *playlists) {
  for (const GList *l = playlists; l; l = l->next) {
    const SmartPlaylist *p = l->data;
    gsize n = 0;
    char **ser = rules_to_array(p->rules, &n);
    g_key_file_set_string_list(kf, p->name, "rules",
                               (const char *const *)ser, n);
    for (gsize i = 0; i < n; i++)
      g_free(ser[i]);
    g_free(ser);
  }
}

GList *smart_load(GKeyFile *kf) {
  GList *out = NULL;
  if (!kf)
    return out;
  gsize ng = 0;
  gchar **groups = g_key_file_get_groups(kf, &ng);
  for (gsize i = 0; i < ng; i++) {
    /* The "rules" key is what tells a smart playlist apart from a named
     * one in the same keyfile. */
    if (!g_key_file_has_key(kf, groups[i], "rules", NULL))
      continue;
    gsize n = 0;
    gchar **ser = g_key_file_get_string_list(kf, groups[i], "rules", &n, NULL);
    SmartPlaylist *p = smart_playlist_new(groups[i]);
    p->rules = array_to_rules(ser, n);
    g_strfreev(ser);
    out = g_list_append(out, p);
  }
  g_strfreev(groups);
  return out;
}

void smart_upsert(GList **store, SmartPlaylist *p) {
  g_return_if_fail(store != NULL && p != NULL);
  for (GList *l = *store; l; l = l->next) {
    SmartPlaylist *old = l->data;
    if (!g_strcmp0(old->name, p->name)) {
      /* Replace in place: the order the picker shows survives an edit, and
       * no duplicate name can appear even if a caller forgot to check. */
      smart_playlist_free(old);
      l->data = p;
      return;
    }
  }
  *store = g_list_append(*store, p);
}
