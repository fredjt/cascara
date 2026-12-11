// Cascara — crossfade decision rules. See crossfade.h for the contract.
#include "crossfade.h"

gboolean xfade_should_run(int n_tracks, int current, int repeat_mode,
                          int shuffle, double xf_seconds) {
  if (xf_seconds <= 0.0) return FALSE;             /* setting off */
  if (n_tracks <= 1) return FALSE;                 /* nothing to overlap with */
  if (repeat_mode == XF_REPEAT_ONE) return FALSE;  /* a track cannot crossfade into itself */
  if (!shuffle && repeat_mode == XF_REPEAT_OFF &&
      current >= 0 && current + 1 >= n_tracks)
    return FALSE;                                  /* last track, repeat off */
  return TRUE;
}

double xfade_progress(double pos, double start_pos, double span) {
  if (span <= 0.0) return 1.0;
  double t = (pos - start_pos) / span;
  if (t < 0.0) t = 0.0;
  if (t > 1.0) t = 1.0;
  return t;
}
