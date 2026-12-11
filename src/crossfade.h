// Cascara — crossfade decision rules (RELEASE_GOALS 0.3.0 §4, carried over
// from 0.2.0 §2). Pure logic, no GTK/GStreamer: the overlap rules and the
// linear ramp curve live here so the unit suite can test them without the
// heavy headers cascara.h drags in. The pipeline mechanics (claiming the
// prewarmed incoming track, ramping both volume elements, the EOS hand-over)
// live in ui.c / player.c.
#ifndef CASCARA_CROSSFADE_H
#define CASCARA_CROSSFADE_H

#include <glib.h>

/* Repeat modes mirror cascara.h's RepeatMode; duplicated so this header
 * stays includable from the plain-C test suite. */
#define XF_REPEAT_OFF 0
#define XF_REPEAT_ALL 1
#define XF_REPEAT_ONE 2

/* Whether a crossfade should run for the current track at all:
 * - xf_seconds <= 0: the setting is off (default) — never;
 * - n_tracks <= 1: nothing to overlap with;
 * - repeat-one: a track cannot crossfade into itself — disabled entirely;
 * - repeat off + no shuffle + last track: suppressed (nothing follows);
 * - everything else (mid-list, repeat-all wrap, shuffle queue): yes.
 * `current` is the 0-based track index; a negative value is treated as
 * "unknown" and does not trigger the last-track suppression. */
gboolean xfade_should_run(int n_tracks, int current, int repeat_mode,
                          int shuffle, double xf_seconds);

/* Linear ramp position in [0,1]: how far through the fade window `pos`
 * (the outgoing track's current position) is, given the position the fade
 * started at and the span in seconds (the outgoing track's remaining time
 * when the fade began, so the ramp ends exactly at its EOS). Clamped;
 * a non-positive span collapses to 1 (fade already over). */
double xfade_progress(double pos, double start_pos, double span);

#endif /* CASCARA_CROSSFADE_H */
