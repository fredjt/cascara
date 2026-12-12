#!/bin/bash
# Library folder-registration E2E (RELEASE_GOALS 0.4.0 §1).
#
# Drives the real app on a private session bus against an isolated XDG
# home, with build/library_tool seeding and inspecting the store, and
# asserts the §1 "Folder registration" definition of done:
#   run 1 (folder registered in the store, no session files yet): a
#     CLI-opened file lands in the store even though its folder is not
#     registered, and the launch rescan indexes the registered folder's
#     files — three fixtures in the store.
#   run 2 (restart; session.ini/playlists.ini removed first; one new
#     file added under the registered folder): the launch rescan picks
#     the new file up with no session involvement — four tracks, and the
#     registration list round-tripped through both restarts.
#   run 3 (unregister): the folder's tracks leave the store while the
#     loose track stays, the config files stay byte-identical and the
#     audio stays on disk (playlists are path lists by design — they
#     keep their rows and stay playable); the app then still comes up
#     and re-indexes a CLI-opened file from the unregistered folder.
# Needs Xvfb + dbus-run-session, like tests/notify_e2e.sh. Audio does
# not need to flow (nothing waits for EOS), but runs 1 and 3b start
# playback with the opened files: on a card-less runner set
# CASCARA_E2E_PULSE=1 and install pulseaudio (the notify/crossfade E2Es
# do the same).
#
# Usage: tests/library_e2e.sh   (from the repo root; builds nothing)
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

# Fixtures: two audio files under the registered folder, one loose file
# outside it, one more copied in between the runs. FIXN is the canonical
# spelling the store keys by (realpath).
FIX="$T/music/album"
mkdir -p "$FIX" || exit 1
cp testaudio/grp_n01.mp3 testaudio/grp_n02.mp3 "$FIX/" || exit 1
LOOSE="$T/loose.mp3"
cp testaudio/cov_mp3.mp3 "$LOOSE" || exit 1
FIXN=$(realpath "$FIX") || exit 1

DATA="$T/data"
CFG="$T/config"
mkdir -p "$DATA/cascara" "$CFG" || exit 1
DB="$DATA/cascara/library.db"
export XDG_DATA_HOME="$DATA" XDG_CONFIG_HOME="$CFG"
export XDG_CACHE_HOME="$T/cache" XDG_STATE_HOME="$T/state"

# Checksums of the cascara config files (the "playlists stay untouched"
# proof); empty string when none exist yet.
sum_cfg() { md5sum "$CFG"/cascara/* 2>/dev/null | sort; }

fail=0

echo "=== seed: register the fixture folder (store-level) ==="
"$TOOL" "$DB" register "$FIX" || exit 1
"$TOOL" "$DB" list

echo "=== run 1: CLI-open the loose file; launch rescan covers the folder ==="
dbus-run-session -- bash -s "$DB" "$T" <<'RUN1'
DB="$1"; T="$2"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
./build/cascara "$T/loose.mp3" > "$T/app1.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run1: MPRIS name never appeared"; cat "$T/app1.log"; kill $APP 2>/dev/null; exit 1; }
# CLI add (loose) + launch rescan (registered folder): three fixtures.
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 3 ] && break
  sleep 0.5
done
echo "run1 store count: $n"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN1
n1=$("$TOOL" "$DB" count)
[ "$n1" -eq 3 ] || { echo "FAIL run1: expected 3 tracks, got $n1"; fail=1; }
dump=$("$TOOL" "$DB" dump)
echo "$dump" | grep -q "loose.mp3"               || { echo "FAIL: CLI-opened file not in the store"; fail=1; }
echo "$dump" | grep -q "music/album/grp_n01.mp3" || { echo "FAIL: registered folder not indexed at launch"; fail=1; }
echo "$dump" | grep -q "music/album/grp_n02.mp3" || { echo "FAIL: folder track missing"; fail=1; }

echo "=== run 2: restart with no session files; new file under the folder ==="
rm -f "$CFG/cascara/session.ini" "$CFG/cascara/playlists.ini"
echo "config dir now holds: $(ls "$CFG/cascara" 2>/dev/null | tr '\n' ' ')"
cp testaudio/cov_mp3.mp3 "$FIX/album2.mp3" || exit 1
dbus-run-session -- bash -s "$DB" "$T" <<'RUN2'
DB="$1"; T="$2"
./build/cascara > "$T/app2.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run2: MPRIS name never appeared"; cat "$T/app2.log"; kill $APP 2>/dev/null; exit 1; }
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 4 ] && break
  sleep 0.5
done
echo "run2 store count: $n"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN2
n2=$("$TOOL" "$DB" count)
[ "$n2" -eq 4 ] || { echo "FAIL run2: expected 4 tracks after the restart rescan, got $n2"; fail=1; }
"$TOOL" "$DB" dump | grep -q "music/album/album2.mp3" \
  || { echo "FAIL: file added between restarts not indexed"; fail=1; }
"$TOOL" "$DB" list | grep -qx "$FIXN" \
  || { echo "FAIL: registration list did not round-trip through the restarts"; fail=1; }

echo "=== run 3: unregister — library loses the folder, playlists keep theirs ==="
before=$(sum_cfg)
"$TOOL" "$DB" unregister "$FIXN" || exit 1
"$TOOL" "$DB" dump | grep -q "music/album" \
  && { echo "FAIL: unregistered folder's tracks still in the store"; fail=1; }
"$TOOL" "$DB" dump | grep -q "loose.mp3" \
  || { echo "FAIL: unregister ate the unrelated loose track"; fail=1; }
after=$(sum_cfg)
[ "$before" = "$after" ] || { echo "FAIL: unregister touched the config files"; fail=1; }
[ -f "$FIX/grp_n01.mp3" ] && [ -f "$FIX/album2.mp3" ] \
  || { echo "FAIL: unregister deleted audio files"; fail=1; }
[ -z "$("$TOOL" "$DB" list)" ] || { echo "FAIL: registration list not empty after unregister"; fail=1; }

echo "--- run 3b: the app still comes up and re-indexes a CLI-opened file"
dbus-run-session -- bash -s "$DB" "$T" "$FIX/grp_n01.mp3" <<'RUN3'
DB="$1"; T="$2"; TRACK="$3"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
./build/cascara "$TRACK" > "$T/app3.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run3: app did not come up after unregister"; cat "$T/app3.log"; kill $APP 2>/dev/null; exit 1; }
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 2 ] && break
  sleep 0.5
done
echo "run3b store count: $n (loose + re-indexed CLI file = 2)"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN3
"$TOOL" "$DB" dump | grep -q "music/album/grp_n01.mp3" \
  || { echo "FAIL: CLI-opened file from the unregistered folder not re-indexed"; fail=1; }
if grep -q "GLib-CRITICAL" "$T/app3.log" 2>/dev/null; then
  echo "FAIL: GLib-CRITICAL in the run 3b log"; fail=1
fi

if [ "$fail" = 0 ]; then
  echo "library E2E ok"
else
  echo "library E2E FAILED"
  exit 1
fi
