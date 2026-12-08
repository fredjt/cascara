/* M3U import/export tests (RELEASE_GOALS 0.2.0 §1). Plain C, no framework:
 * same style as the metadata suites; run via CTest from the source
 * directory (see CMakeLists.txt). */
#include "src/m3u.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void test_fixture_parse(void) {
  guint missing = 12345;
  GList *entries = m3u_parse("testaudio/m3u_fixture.m3u", &missing, NULL);
  assert(entries);
  assert(g_list_length(entries) == 3);
  M3uEntry *e1 = entries->data;
  assert(g_str_has_suffix(e1->path, "alpha.wav"));
  assert(e1->title && !strcmp(e1->title, "First fixture tone"));
  assert(e1->duration == 4.0);
  M3uEntry *e2 = g_list_nth_data(entries, 1);
  assert(e2->title == NULL);
  assert(e2->duration == 6.0);
  M3uEntry *e3 = g_list_nth_data(entries, 2);
  assert(e3->title && !strcmp(e3->title, "Title, with, commas"));
  assert(e3->duration == 123.0);
  assert(missing == 1); /* missing_file.wav */
  m3u_entries_free(entries);
  printf("fixture parse ok\n");
}

static void test_roundtrip(void) {
  char *tmp = g_strdup_printf("/tmp/cascara-m3u-roundtrip-%d.m3u8", (int)getpid());
  char *cwd = g_get_current_dir();
  char *alpha = g_build_filename(cwd, "testaudio/alpha.wav", NULL);
  char *beta = g_build_filename(cwd, "testaudio/beta.wav", NULL);
  char *flac = g_build_filename(cwd, "testaudio/alb_flac.flac", NULL);

  GList *out = NULL;
  M3uEntry *e1 = g_new0(M3uEntry, 1);
  e1->path = g_strdup(alpha);
  e1->duration = -1.0; /* unknown: g_new0 alone would give 0.0 */
  out = g_list_append(out, e1);
  M3uEntry *e2 = g_new0(M3uEntry, 1);
  e2->path = g_strdup(beta);
  e2->title = g_strdup("Has, comma");
  e2->duration = 6.5;
  out = g_list_append(out, e2);
  M3uEntry *e3 = g_new0(M3uEntry, 1);
  e3->path = g_strdup(flac);
  e3->title = g_strdup(""); /* empty title: written without the comma part */
  e3->duration = 123.0;
  out = g_list_append(out, e3);

  GError *err = NULL;
  /* Never put a side-effecting call inside assert(): under NDEBUG the
   * whole expression (and the write) would vanish and the parse below
   * would see a file that was never created. */
  gboolean wok = m3u_write(tmp, out, &err);
  assert(wok);
  if (err) {
    fprintf(stderr, "m3u_write: %s\n", err->message);
    g_error_free(err);
  }
  m3u_entries_free(out);

  GList *back = m3u_parse(tmp, NULL, NULL);
  assert(back);
  assert(g_list_length(back) == 3);
  M3uEntry *b1 = back->data;
  assert(!g_strcmp0(b1->path, alpha));
  assert(b1->title == NULL);
  assert(b1->duration == -1.0);
  M3uEntry *b2 = g_list_nth_data(back, 1);
  assert(!g_strcmp0(b2->path, beta));
  assert(b2->title && !strcmp(b2->title, "Has, comma"));
  assert(b2->duration == 7.0); /* written rounded: (gint)(6.5 + 0.5) */
  M3uEntry *b3 = g_list_nth_data(back, 2);
  assert(!g_strcmp0(b3->path, flac));
  assert(b3->title == NULL);
  assert(b3->duration == 123.0);
  m3u_entries_free(back);

  unlink(tmp);
  g_free(tmp); g_free(cwd); g_free(alpha); g_free(beta); g_free(flac);
  printf("roundtrip ok\n");
}

static void test_bom_crlf(void) {
  char *tmp = g_strdup_printf("/tmp/cascara-m3u-bom-%d.m3u", (int)getpid());
  char *cwd = g_get_current_dir();
  char *alpha = g_build_filename(cwd, "testaudio/alpha.wav", NULL);
  char *uri = g_strdup_printf("#EXTM3U\r\n#EXTINF:2,Odd line endings\r\n%s\r\n", alpha);
  char *content = g_strconcat("\xEF\xBB\xBF", uri, NULL);
  gboolean wok = g_file_set_contents(tmp, content, (gssize)strlen(content),
                                      NULL);
  assert(wok);

  GList *one = m3u_parse(tmp, NULL, NULL);
  assert(one);
  assert(g_list_length(one) == 1);
  M3uEntry *e = one->data;
  assert(!g_strcmp0(e->path, alpha));
  assert(e->title && !strcmp(e->title, "Odd line endings"));
  assert(e->duration == 2.0);
  m3u_entries_free(one);

  unlink(tmp);
  g_free(tmp); g_free(cwd); g_free(alpha); g_free(uri); g_free(content);
  printf("bom+crlf ok\n");
}

static void test_file_uri(void) {
  char *tmp = g_strdup_printf("/tmp/cascara-m3u-uri-%d.m3u", (int)getpid());
  char *cwd = g_get_current_dir();
  char *alpha = g_build_filename(cwd, "testaudio/alpha.wav", NULL);
  GFile *gf = g_file_new_for_path(alpha);
  char *uri = g_file_get_uri(gf); /* percent-encoded, round-trips spaces */
  char *content = g_strdup_printf("#EXTM3U\n%s\n", uri);
  gboolean wok = g_file_set_contents(tmp, content, (gssize)strlen(content),
                                      NULL);
  assert(wok);

  GList *one = m3u_parse(tmp, NULL, NULL);
  assert(one);
  assert(g_list_length(one) == 1);
  M3uEntry *e = one->data;
  assert(!g_strcmp0(e->path, alpha));
  assert(e->title == NULL);
  assert(e->duration == -1.0);
  m3u_entries_free(one);

  g_object_unref(gf);
  unlink(tmp);
  g_free(tmp); g_free(cwd); g_free(alpha); g_free(uri); g_free(content);
  printf("file-uri ok\n");
}

static void test_errors(void) {
  GError *err = NULL;
  assert(m3u_parse("/nonexistent/cascara-m3u-x.m3u", NULL, &err) == NULL);
  assert(err);
  g_error_free(err);
  printf("errors ok\n");
}

int main(void) {
  test_fixture_parse();
  test_roundtrip();
  test_bom_crlf();
  test_file_uri();
  test_errors();
  printf("m3u: all tests passed\n");
  return 0;
}
