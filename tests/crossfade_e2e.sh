#!/usr/bin/env bash
# Crossfade E2E (RELEASE_GOALS 0.3.0 §4): run the player headless over the
# three short fixtures with crossfade-seconds=3 seeded, and verify the fade
# machinery actually runs end to end:
#   - "[xfade] fade began" + "[xfade] hand-over complete" for BOTH track
#     transitions (the fixtures are ~1.5-2 s, shorter than the 3 s setting,
#     so the position-driven ramp compresses to the outgoing track's
#     remaining time — the began -> ramp -> hand-over path is the same one
#     a real 3 s fade takes);
#   - the hand-over advances the current track (track 2 becomes current);
#   - no playback errors, no GLib criticals;
#   - the setting round-trips through a real settings_save.
# The last track must NOT fade (repeat off: suppression) — covered by the
# rules unit suite; here we only require the run to end cleanly.
#
# Needs: build/cascara, Xvfb (auto-started when DISPLAY is unset), a
# session bus (dbus-run-session), and flowing audio so EOS fires — a real
# sink, or CASCARA_E2E_PULSE=1 for the pulseaudio null sink (CI pattern).
# volume=0 is seeded so the smoke is silent on a real sink.
set -u
cd "$(dirname "$0")/.." || exit 1

if [ ! -x build/cascara ]; then
  echo "build/cascara missing — run cmake --build build first"
  exit 1
fi

if [ -z "${DISPLAY:-}" ]; then
  Xvfb :98 -screen 0 1024x768x24 >/dev/null 2>&1 &
  XVFB=$!
  export DISPLAY=:98
  sleep 1
fi
export GDK_BACKEND=x11

FIXTURES="testaudio/grp_n01.mp3 testaudio/grp_n02.mp3 testaudio/cov_mp3.mp3"

CFG=$(mktemp -d); mkdir -p "$CFG/cascara"
printf '[playback]\ncrossfade-seconds=3\ntrack-notifications=false\nvolume=0.0\n' \
  > "$CFG/cascara/settings.ini"

LOG=/tmp/crossfade-e2e.log
echo "=== crossfade E2E: 3 fixtures, crossfade-seconds=3 ==="
XDG_CONFIG_HOME="$CFG" dbus-run-session -- bash -s "$CFG" "$FIXTURES" "$LOG" <<'RUN1'
CFG="$1"; FIXTURES="$2"; LOG="$3"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    > /dev/null 2>&1 || true
  sleep 1
fi
CASCARA_GAP_DEBUG=1 ./build/cascara $FIXTURES > "$LOG" 2>&1 &
APP=$!
for i in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null | grep -q "org.mpris.MediaPlayer2.cascara" && break
  sleep 0.5
done
if ! gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
     --method org.freedesktop.DBus.ListNames 2>/dev/null | grep -q "org.mpris.MediaPlayer2.cascara"; then
  echo "FAIL: MPRIS name never appeared"; cat "$LOG"
  kill $APP 2>/dev/null; exit 1
fi
# Both transitions must fade and hand over; the last hand-over puts track 2
# (the third fixture) in charge. 30 s ceiling: the fixtures are ~5 s total.
for i in $(seq 1 100); do
  grep -q 'hand-over complete: track 2' "$LOG" && break
  sleep 0.3
done
sleep 1
kill $APP 2>/dev/null
wait $APP 2>/dev/null

FAIL=0
BEGUN=$(grep -c 'fade began' "$LOG")
HAND=$(grep -c 'hand-over complete' "$LOG")
[ "$BEGUN" -ge 2 ] || { echo "FAIL: expected 2 fades, saw $BEGUN"; FAIL=1; }
[ "$HAND" -eq "$BEGUN" ] || { echo "FAIL: $BEGUN fades but only $HAND hand-overs"; FAIL=1; }
grep -q 'hand-over complete: track 2' "$LOG" || { echo "FAIL: track 2 never became current"; FAIL=1; }
grep -q 'Playback error' "$LOG" && { echo "FAIL: playback error in log"; FAIL=1; }
grep -q 'GLib-CRITICAL' "$LOG" && { echo "FAIL: GLib critical in log"; FAIL=1; }
grep -q 'crossfade-seconds=3' "$CFG/cascara/settings.ini" \
  || { echo "FAIL: setting did not round-trip"; FAIL=1; }
if [ "$FAIL" = 0 ]; then
  echo "PASS: $BEGUN fades, $HAND hand-overs, track 2 current, setting persisted"
fi
exit $FAIL
RUN1
RC=$?
[ -n "${XVFB:-}" ] && kill $XVFB 2>/dev/null
rm -rf "$CFG"
exit $RC
