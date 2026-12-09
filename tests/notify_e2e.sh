#!/bin/bash
# Track-change notification E2E (RELEASE_GOALS 0.2.0 §3).
#
# Runs cascara headless on a private session bus against a fake
# notification daemon (tests/notify_probe.c) and asserts what the app
# announces:
#   run 1 (toggle at its default, on): startup play -> "First Stop",
#     MPRIS Next -> "Second Stop", end-of-stream auto-advance ->
#     "Blue Sky", with the artist — album body, and the settings file
#     gaining track-notifications=true (written by a real settings_save,
#     triggered here through the MPRIS Shuffle setter).
#   run 2 (toggle seeded off): the same three tracks play out and the
#     daemon records nothing; the seeded false survives the save.
#
# Needs Xvfb, dbus-run-session and gdbus (all present on the CI runner;
# locally: Xvfb + dbus). Audio must actually flow for EOS to fire: on a
# machine with a sound card autoaudiosink's ALSA fallback does it. On a
# card-less CI runner set CASCARA_E2E_PULSE=1 (and install pulseaudio):
# each cycle then starts PulseAudio with a null sink on the private bus,
# which is what autoaudiosink's pulsesink fallback picks up.
#
# Usage: tests/notify_e2e.sh   (from the repo root; builds nothing)
set -u
cd "$(dirname "$0")/.." || exit 1

PROBE_SRC=tests/notify_probe.c
PROBE=/tmp/notify_probe

if [ ! -x build/cascara ]; then
  echo "build/cascara missing — run cmake --build build first"
  exit 1
fi
gcc "$PROBE_SRC" -o "$PROBE" $(pkg-config --cflags --libs gio-unix-2.0 glib-2.0) || exit 1

# A display to put the window on; reuse :99 if the CI smoke run already
# started one, else spin up :98 and tear it down at the end.
if [ -z "${DISPLAY:-}" ]; then
  Xvfb :98 -screen 0 1024x768x24 >/dev/null 2>&1 &
  XVFB=$!
  export DISPLAY=:98
  sleep 1
fi
export GDK_BACKEND=x11

FIXTURES="testaudio/grp_n01.mp3 testaudio/grp_n02.mp3 testaudio/cov_mp3.mp3"

CFG1=$(mktemp -d); mkdir -p "$CFG1/cascara"
CFG2=$(mktemp -d); mkdir -p "$CFG2/cascara"
printf '[playback]\ntrack-notifications=false\n' > "$CFG2/cascara/settings.ini"

echo "=== run 1: default (toggle on) ==="
XDG_CONFIG_HOME="$CFG1" dbus-run-session -- bash -s "$CFG1" "$FIXTURES" <<'RUN1'
CFG="$1"; FIXTURES="$2"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    > /dev/null 2>&1 || true
  sleep 1
fi
/tmp/notify_probe > /tmp/notify-run1.log 2>&1 &
PROBE=$!
for i in $(seq 1 30); do
  gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null | grep -q "org.freedesktop.Notifications" && break
  sleep 0.2
done
./build/cascara $FIXTURES > /tmp/notify-app1.log 2>&1 &
APP=$!
for i in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null | grep -q "org.mpris.MediaPlayer2.cascara" && break
  sleep 0.5
done
if ! gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
     --method org.freedesktop.DBus.ListNames 2>/dev/null | grep -q "org.mpris.MediaPlayer2.cascara"; then
  echo "FAIL: MPRIS name never appeared"; cat /tmp/notify-app1.log
  kill $APP $PROBE 2>/dev/null; exit 1
fi
# Wait for the startup announcement, then take manual control before the
# ~1 s fixture ends, so Next is what produces the second notification.
for i in $(seq 1 150); do
  [ "$(grep -c ^NOTIFY /tmp/notify-run1.log)" -ge 1 ] && break
  sleep 0.2
done
gdbus call --session --dest org.mpris.MediaPlayer2.cascara --object-path /org/mpris/MediaPlayer2 \
  --method org.mpris.MediaPlayer2.Player.Next
# Third: the end-of-stream auto-advance of the second fixture.
for i in $(seq 1 150); do
  [ "$(grep -c ^NOTIFY /tmp/notify-run1.log)" -ge 3 ] && break
  sleep 0.2
done
# Trigger a real settings_save (the MPRIS Shuffle setter goes through
# toggle_shuffle, which persists), then exit.
gdbus call --session --dest org.mpris.MediaPlayer2.cascara --object-path /org/mpris/MediaPlayer2 \
  --method org.freedesktop.DBus.Properties.Set org.mpris.MediaPlayer2.Player Shuffle "<true>" || true
sleep 1
kill $APP $PROBE 2>/dev/null
wait 2>/dev/null
RUN1
echo "--- run 1 notifications:"
cat /tmp/notify-run1.log

fail=0
n1=$(grep -c "^NOTIFY|" /tmp/notify-run1.log)
titles1=$(grep "^NOTIFY|" /tmp/notify-run1.log | head -3 | cut -d'|' -f2 | tr '\n' ',')
echo "count=$n1 titles=$titles1"
if [ "$n1" -lt 3 ]; then
  echo "FAIL run1: expected >=3 notifications, got $n1"; tail -5 /tmp/notify-app1.log; fail=1
fi
if [ "$titles1" != "First Stop,Second Stop,Blue Sky," ]; then
  echo "FAIL run1: wrong titles/order"; fail=1
fi
if ! grep -q "The Testtones — Night Bus" /tmp/notify-run1.log; then
  echo "FAIL run1: artist — album body missing"; fail=1
fi
if ! grep -q "track-notifications=true" "$CFG1/cascara/settings.ini"; then
  echo "FAIL run1: toggle not persisted"; cat "$CFG1/cascara/settings.ini"; fail=1
fi
if grep -q "GLib-CRITICAL" /tmp/notify-app1.log; then
  echo "FAIL run1: GLib-CRITICAL in app log"; fail=1
fi

 echo "=== run 2: toggle off (silent) ==="
XDG_CONFIG_HOME="$CFG2" dbus-run-session -- bash -s "$CFG2" "$FIXTURES" <<'RUN2'
CFG="$1"; FIXTURES="$2"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    > /dev/null 2>&1 || true
  sleep 1
fi
/tmp/notify_probe > /tmp/notify-run2.log 2>&1 &
PROBE=$!
for i in $(seq 1 30); do
  gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null | grep -q "org.freedesktop.Notifications" && break
  sleep 0.2
done
./build/cascara $FIXTURES > /tmp/notify-app2.log 2>&1 &
APP=$!
for i in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null | grep -q "org.mpris.MediaPlayer2.cascara" && break
  sleep 0.5
done
# Let all three fixtures play out (EOS included) with the toggle off.
sleep 12
gdbus call --session --dest org.mpris.MediaPlayer2.cascara --object-path /org/mpris/MediaPlayer2 \
  --method org.freedesktop.DBus.Properties.Set org.mpris.MediaPlayer2.Player Shuffle "<true>" || true
sleep 1
kill $APP $PROBE 2>/dev/null
wait 2>/dev/null
RUN2
n2=$(grep -c "^NOTIFY|" /tmp/notify-run2.log)
if [ "$n2" -ne 0 ]; then
  echo "FAIL run2: $n2 notifications leaked with the toggle off"; cat /tmp/notify-run2.log; fail=1
fi
if ! grep -q "track-notifications=false" "$CFG2/cascara/settings.ini"; then
  echo "FAIL run2: seeded false did not survive"; cat "$CFG2/cascara/settings.ini"; fail=1
fi
if grep -q "GLib-CRITICAL" /tmp/notify-app2.log; then
  echo "FAIL run2: GLib-CRITICAL in app log"; fail=1
fi

[ -n "${XVFB:-}" ] && kill $XVFB 2>/dev/null
rm -rf "$CFG1" "$CFG2"
if [ "$fail" -ne 0 ]; then
  echo "=== notification E2E FAILED ==="
  exit 1
fi
echo "=== notification E2E passed ==="
