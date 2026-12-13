#!/bin/bash
# Play counts & last played E2E (RELEASE_GOALS 0.4.0 §3).
#
# Drives the real app on a private session bus against an isolated XDG
# home, with build/library_tool seeding and inspecting the store, and
# asserts the §3 "Play counts & last played" definition of done through
# the CASCARA_PLAYCOUNT_PROBE hook (a stage machine that waits for real
# audio — see ui.c):
#   run 1 (seed): the launch rescan indexes the registered fixture folder;
#     the probe binds the Library view and reports its rows.
#   run 2 (play): the probe plays row 0 and waits for its audible start —
#     the store must show exactly one play, not two (once per audible
#     start); a prewarm build of row 1 must count NOTHING; the auto-advance
#     that claims the prewarmed pipeline (the EOS handler's own path) must
#     count row 1 exactly once; a seek rebuffer must not recount.
#   between runs: library_tool dump shows the counts and last-played
#     stamps persisted in the store across the restart.
#   run 3 (verify): a fresh launch's Library view carries the persisted
#     counts into the live rows; replaying row 0 takes it to 2, and the
#     row's live Track field and tooltip say "Played 2×" (refreshed in
#     place); a smart playlist "Hot" seeded with play_count > 1 builds
#     over the live counts — the replayed row joins, the never-replayed
#     one stays out.
# Audio must ACTUALLY flow: the counting rule keys on the first buffer
# through the volume element, so a card-less runner needs pulseaudio with
# a null sink (CASCARA_E2E_PULSE=1), exactly like the notify/crossfade
# E2Es. Needs Xvfb + dbus-run-session.
#
# Usage: tests/playcount_e2e.sh   (from the repo root; builds nothing)
set -u
cd "$(dirname "$0")/.." || exit 1

TOOL=build/library_tool
if [ ! -x build/cascara ] || [ ! -x "$TOOL" ]; then
  echo "build/cascara or build/library_tool missing — run cmake --build build first"
  exit 1
fi
if ! command -v gdbus >/dev/null 2>&1; then
  echo "gdbus missing (libglib2.0-bin?)"
  exit 1
fi

# A display to put the window on; reuse an existing DISPLAY, else :97.
if [ -z "${DISPLAY:-}" ]; then
  Xvfb :97 -screen 0 1024x768x24 >/dev/null 2>&1 &
  XVFB=$!
  export DISPLAY=:97
  sleep 1
fi
export GDK_BACKEND=x11

T=$(mktemp -d)
cleanup() {
  [ -n "${XVFB:-}" ] && kill "$XVFB" 2>/dev/null
  rm -rf "$T"
}
trap cleanup EXIT

# Two 8-second silent MP3s (the crossfade fixtures): long enough that the
# probe's stages all fit inside one track's playback, silent so the run is
# inaudible and deterministic. The store sorts by path: pa is row 0, pb is
# row 1 — the probe plays by row index.
MUS="$T/music"
mkdir -p "$MUS" "$T/data/cascara" "$T/cfg" "$T/cache" "$T/state" || exit 1
cp testaudio/xfade_a.mp3 "$MUS/pa.mp3" || exit 1
cp testaudio/xfade_b.mp3 "$MUS/pb.mp3" || exit 1
DB="$T/data/cascara/library.db"
export XDG_DATA_HOME="$T/data" XDG_CONFIG_HOME="$T/cfg"
export XDG_CACHE_HOME="$T/cache" XDG_STATE_HOME="$T/state"

fail=0

echo "=== seed: register the fixture folder (store-level) ==="
"$TOOL" "$DB" register "$(realpath "$MUS")" || exit 1

launch() { # logfile probe-mode [VAR=value...]
  local log="$1" mode="$2"; shift 2
  dbus-run-session -- bash -s "$DB" "$T" "$log" "$mode" "$@" <<'RUN'
DB="$1"; T="$2"; LOG="$3"; MODE="$4"; shift 4
export XDG_DATA_HOME="$T/data" XDG_CONFIG_HOME="$T/cfg" \
       XDG_CACHE_HOME="$T/cache" XDG_STATE_HOME="$T/state"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
export CASCARA_PLAYCOUNT_PROBE="$MODE"
env "$@" timeout 240 ./build/cascara > "$LOG" 2>&1
echo "app exit: $?"
RUN
}

echo "=== run 1: launch rescan indexes the folder; the probe reports the view ==="
launch "$T/app1.log" seed
grep -q "\[playcount\] seed rows=2 row0=pa.mp3 row1=pb.mp3" "$T/app1.log" \
  || { echo "FAIL run 1: the seed view does not list the two fixtures"; cat "$T/app1.log"; fail=1; }

echo "=== run 2: audible start counts once; prewarm build and seek do not ==="
launch "$T/app2.log" play
grep -q "\[playcount\] audible pa.mp3 plays=1" "$T/app2.log" \
  || { echo "FAIL run 2: row 0 did not count exactly once on its audible start"; cat "$T/app2.log"; fail=1; }
grep -q "\[playcount\] prewarm pb.mp3 plays=0" "$T/app2.log" \
  || { echo "FAIL run 2: the prewarm build counted the next track"; fail=1; }
grep -q "\[playcount\] advanced pb.mp3 plays=1" "$T/app2.log" \
  || { echo "FAIL run 2: the prewarm-claimed advance did not count row 1"; fail=1; }
grep -q "\[playcount\] seek pb.mp3 plays=1" "$T/app2.log" \
  || { echo "FAIL run 2: the seek rebuffer recounted"; fail=1; }

echo "=== between runs: the store holds the counts and the stamps ==="
pa_line=$("$TOOL" "$DB" dump | grep "/pa.mp3")
pb_line=$("$TOOL" "$DB" dump | grep "/pb.mp3")
pa_plays=$(printf '%s\n' "$pa_line" | cut -f4)
pa_last=$(printf '%s\n' "$pa_line" | cut -f5)
pb_plays=$(printf '%s\n' "$pb_line" | cut -f4)
pb_last=$(printf '%s\n' "$pb_line" | cut -f5)
{ [ "$pa_plays" = 1 ] && [ "$pa_last" -gt 0 ] 2>/dev/null \
  && [ "$pb_plays" = 1 ] && [ "$pb_last" -gt 0 ] 2>/dev/null; } \
  || { echo "FAIL: the store did not persist the counts (pa=$pa_plays/$pa_last pb=$pb_plays/$pb_last)"; fail=1; }

echo "=== run 3: restart carries the counts; live rows, tooltip and smart view ==="
# The smart playlist the §3 DoD names, in the editor's own wire format:
# "Hot" = play_count > 1, as a GKeyFile string list under [Hot]/rules.
mkdir -p "$T/cfg/cascara" || exit 1
printf '[Hot]\nrules=play_count|greater|1;\n' > "$T/cfg/cascara/playlists.ini" || exit 1
launch "$T/app3.log" verify CASCARA_PLAYCOUNT_SMART=Hot
grep -q "\[playcount\] rows pa.mp3 plays=1 last=[1-9]" "$T/app3.log" \
  || { echo "FAIL run 3: the restart did not carry the persisted counts into the live rows"; cat "$T/app3.log"; fail=1; }
grep -q "pb.mp3 plays=1 last=[1-9]" "$T/app3.log" \
  || { echo "FAIL run 3: row 1 lost its persisted count"; fail=1; }
grep -q "\[playcount\] replayed pa.mp3 plays=2 live=2" "$T/app3.log" \
  || { echo "FAIL run 3: the replay did not update store and live row together"; fail=1; }
grep -q "tooltip=Played 2×" "$T/app3.log" \
  || { echo "FAIL run 3: the row tooltip did not refresh in place"; fail=1; }
grep -q "\[playcount\] smart Hot rows=1 \[pa.mp3\]" "$T/app3.log" \
  || { echo "FAIL run 3: the smart view did not build over the live counts"; fail=1; }

if [ "$fail" = 0 ]; then
  echo "playcount E2E: all runs passed"
else
  exit 1
fi
