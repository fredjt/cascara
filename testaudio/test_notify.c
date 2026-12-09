/* Track-change notification tests (RELEASE_GOALS 0.2.0 §3). Plain C, no
 * framework: same style as the metadata, m3u and favorites suites; run via
 * CTest from the source directory (see CMakeLists.txt). The live send path
 * (GNotification over the session bus) is covered by the CI notification
 * E2E step with tests/notify_probe.c instead — this suite pins the pure
 * body assembly and the no-application safety of the send. */
#include "src/notify.h"

#include <assert.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>

static void test_body_both(void) {
  char *b = notify_body("The Testtones", "Night Bus");
  assert(b && !strcmp(b, "The Testtones \342\200\224 Night Bus"));
  g_free(b);
  printf("artist + album -> 'artist — album' ok\n");
}

static void test_body_artist_only(void) {
  char *b = notify_body("The Testtones", "");
  assert(b && !strcmp(b, "The Testtones"));
  g_free(b);
  printf("artist only -> artist ok\n");
}

static void test_body_album_only(void) {
  char *b = notify_body("", "Night Bus");
  assert(b && !strcmp(b, "Night Bus"));
  g_free(b);
  printf("album only -> album ok\n");
}

static void test_body_neither(void) {
  assert(notify_body("", "") == NULL);
  assert(notify_body(NULL, NULL) == NULL);
  printf("neither -> NULL ok\n");
}

static void test_send_without_app(void) {
  /* No GApplication is registered in this harness: the send must be a
   * quiet no-op, not a crash (and the NULL title must not even build a
   * notification — g_notification_new(NULL) would warn/abort). */
  notify_send("First Stop", "The Testtones \342\200\224 Night Bus");
  notify_send("No Body", NULL);
  notify_send("No Body", "");
  notify_send(NULL, NULL);
  printf("send without default app -> no-op ok\n");
}

int main(void) {
  test_body_both();
  test_body_artist_only();
  test_body_album_only();
  test_body_neither();
  test_send_without_app();
  printf("notify: all tests passed\n");
  return 0;
}
