// Crossfade rules tests (RELEASE_GOALS 0.3.0 §4). Plain C, no framework:
// same style as the favorites and smart suites; run via CTest from the
// source directory (see CMakeLists.txt).
#include "src/crossfade.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static void test_setting_off(void) {
  assert(xfade_should_run(5, 0, XF_REPEAT_OFF, FALSE, 0.0) == FALSE);
  assert(xfade_should_run(5, 0, XF_REPEAT_ALL, FALSE, -1.0) == FALSE);
  /* just above zero: on (the spec's range is 0-10 s, default off) */
  assert(xfade_should_run(5, 0, XF_REPEAT_ALL, FALSE, 0.5) == TRUE);
  printf("setting off -> no fade, >0 -> fade ok\n");
}

static void test_single_track(void) {
  assert(xfade_should_run(0, 0, XF_REPEAT_ALL, FALSE, 3.0) == FALSE);
  assert(xfade_should_run(1, 0, XF_REPEAT_ALL, FALSE, 3.0) == FALSE);
  assert(xfade_should_run(1, 0, XF_REPEAT_OFF, TRUE, 3.0) == FALSE);
  printf("zero/one track -> no fade ok\n");
}

static void test_repeat_one_disabled(void) {
  /* a track cannot crossfade into itself: repeat-one kills the fade even
   * with a long list (spec interaction rule) */
  assert(xfade_should_run(5, 2, XF_REPEAT_ONE, FALSE, 3.0) == FALSE);
  assert(xfade_should_run(5, 2, XF_REPEAT_ONE, TRUE, 3.0) == FALSE);
  printf("repeat-one -> fade disabled ok\n");
}

static void test_last_track_suppressed(void) {
  /* repeat off, no shuffle: the last track has nothing to overlap with */
  assert(xfade_should_run(4, 3, XF_REPEAT_OFF, FALSE, 3.0) == FALSE);
  assert(xfade_should_run(4, 2, XF_REPEAT_OFF, FALSE, 3.0) == TRUE);
  /* repeat-all wraps: the last track DOES crossfade into track 0 */
  assert(xfade_should_run(4, 3, XF_REPEAT_ALL, FALSE, 3.0) == TRUE);
  /* shuffle queues are refillable: a last track still has a next */
  assert(xfade_should_run(4, 3, XF_REPEAT_OFF, TRUE, 3.0) == TRUE);
  printf("last-track suppression ok\n");
}

static void test_unknown_current(void) {
  /* current < 0 means "nothing selected yet": no last-track suppression */
  assert(xfade_should_run(4, -1, XF_REPEAT_OFF, FALSE, 3.0) == TRUE);
  printf("unknown current -> no suppression ok\n");
}

static void test_progress_linear(void) {
  assert(xfade_progress(5.0, 5.0, 3.0) == 0.0);   /* at the start */
  assert(xfade_progress(8.0, 5.0, 3.0) == 1.0);   /* at the end (EOS) */
  assert(fabs(xfade_progress(6.5, 5.0, 3.0) - 0.5) < 1e-9); /* midpoint */
  assert(fabs(xfade_progress(5.75, 5.0, 3.0) - 0.25) < 1e-9); /* linear */
  printf("progress linear over the window ok\n");
}

static void test_progress_clamped(void) {
  /* seek backwards before the window: ramp holds at 0 (no negative gain) */
  assert(xfade_progress(1.0, 5.0, 3.0) == 0.0);
  /* seek past the end / EOS overshoot: ramp saturates at 1 */
  assert(xfade_progress(99.0, 5.0, 3.0) == 1.0);
  /* degenerate span: the fade is over by definition */
  assert(xfade_progress(5.0, 5.0, 0.0) == 1.0);
  assert(xfade_progress(5.0, 5.0, -2.0) == 1.0);
  printf("progress clamps + degenerate span ok\n");
}

int main(void) {
  test_setting_off();
  test_single_track();
  test_repeat_one_disabled();
  test_last_track_suppressed();
  test_unknown_current();
  test_progress_linear();
  test_progress_clamped();
  printf("crossfade: all rule tests passed\n");
  return 0;
}
