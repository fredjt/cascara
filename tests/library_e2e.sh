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
#   run 4 (incremental scan): re-register the folder; a seed run puts
#     two of its files in the store, then one file is deleted, one is
#     overwritten with different tags and 1000 new files appear. The
#     next launch's background scan flags the vanished file missing
#     (the row stays), refreshes the changed one's metadata, indexes
#     the new ones — and a D-Bus Peer.Ping answered while the scan
#     runs shows the main loop stayed responsive (§1 "Incremental
#     scan": scans run in the background, UI stays responsive).
#   run 5 (library view, §2): an isolated home with three fixture
#     tracks. 5A indexes them; then one file is deleted and a probe
#     launch (CASCARA_LIBVIEW_PROBE) waits for the scan to flag it,
#     binds the Library view and asserts it lists all three rows with
#     one missing — and that attempting the flagged row toasts and
#     skips to a present file instead of failing hard. 5C restores the
#     file: the flag clears and the view lists three undimmed rows.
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

echo "=== run 4: incremental scan — flag vanished, refresh changed, index new ==="
"$TOOL" "$DB" register "$FIXN" || exit 1

# Seed: CLI-open two of the folder's files so the store knows them
# before the mutations (same normalized key the folder scan uses).
rm -f "$CFG/cascara/session.ini"
dbus-run-session -- bash -s "$DB" "$T" <<'RUN4A'
DB="$1"; T="$2"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
./build/cascara "$T/music/album/grp_n02.mp3" "$T/music/album/album2.mp3" \
  > "$T/app4seed.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run4-seed: MPRIS name never appeared"; cat "$T/app4seed.log"; kill $APP 2>/dev/null; exit 1; }
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 4 ] && break
  sleep 0.5
done
echo "run4-seed store count: $n (loose + grp_n01 + grp_n02 + album2 = 4)"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN4A
n=$("$TOOL" "$DB" count)
[ "$n" -eq 4 ] || { echo "FAIL run4-seed: expected 4 tracks, got $n"; fail=1; }

# Mutations: one file vanishes, one is overwritten with other tags
# (grp_n01's: title "First Stop" vs album2's seeded "Blue Sk"), and 1000
# new files appear.
rm -f "$FIX/grp_n02.mp3"
cp testaudio/grp_n01.mp3 "$FIX/album2.mp3" || exit 1
for i in $(seq -w 1 1000); do
  cp testaudio/grp_n02.mp3 "$FIX/big$i.mp3" || exit 1
done

# The scan launch: no CLI files; the launch rescan does all the work.
rm -f "$CFG/cascara/session.ini"
dbus-run-session -- bash -s "$DB" "$T" <<'RUN4'
DB="$1"; T="$2"
./build/cascara > "$T/app4.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run4: MPRIS name never appeared"; cat "$T/app4.log"; kill $APP 2>/dev/null; exit 1; }
# Main-loop liveness while the scan runs: the scan is a background
# worker, and a Peer.Ping answered in time proves the loop is not
# blocked by it.
ping=$(timeout 5 gdbus call --session \
  --dest org.mpris.MediaPlayer2.cascara \
  --object-path /org/mpris/MediaPlayer2 \
  --method org.freedesktop.DBus.Peer.Ping 2>/dev/null)
[ -n "$ping" ] || { echo "FAIL run4: D-Bus Ping unanswered — main loop blocked?"; kill $APP 2>/dev/null; exit 1; }
# Wait for the scan to land: vanished flagged, changed refreshed,
# new files indexed.
hit=0
for _ in $(seq 1 90); do
  d=$("$PWD/build/library_tool" "$DB" dump 2>/dev/null)
  n_flag=$(echo "$d" | awk -F'\t' '$1 ~ /grp_n02/ && $3=="1"' | wc -l)
  t_a2=$(echo "$d" | awk -F'\t' '$1 ~ /album2/ {print $2}')
  n_big=$(echo "$d" | grep -c "album/big")
  [ "$n_flag" = 1 ] && [ "$t_a2" = "First Stop" ] && [ "$n_big" = 1000 ] && { hit=1; break; }
  sleep 0.5
done
echo "run4 scan landed: $hit (flag=$n_flag album2='$t_a2' big=$n_big)"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN4
[ "$?" = 0 ] || fail=1
n4=$("$TOOL" "$DB" count)
[ "$n4" -eq 1004 ] || { echo "FAIL run4: expected 1004 tracks, got $n4"; fail=1; }
"$TOOL" "$DB" dump | awk -F'\t' '$1 ~ /grp_n02/ && $3=="1"' | grep -q . \
  || { echo "FAIL run4: vanished file not flagged missing"; fail=1; }
"$TOOL" "$DB" dump | awk -F'\t' '$1 ~ /album2/ && $2=="First Stop"' | grep -q . \
  || { echo "FAIL run4: overwritten file's metadata not refreshed"; fail=1; }
"$TOOL" "$DB" dump | grep -q "album/big1000.mp3" \
  || { echo "FAIL run4: new file not indexed"; fail=1; }
[ -f "$FIX/album2.mp3" ] || { echo "FAIL run4: scan deleted audio files"; fail=1; }
if grep -q "GLib-CRITICAL" "$T/app4.log" 2>/dev/null; then
  echo "FAIL run4: GLib-CRITICAL in the scan log"; fail=1
fi

echo "=== run 5: library view — lists the store, skips a missing row (§2) ==="
# An isolated home of its own (the script's XDG exports above point at the
# run 1-4 home): three fixture tracks, registered and indexed by a normal
# launch, so the probe launches below assert against a known store.
T5="$T/lv"
mkdir -p "$T5/data/cascara" "$T5/cfg" "$T5/cache" "$T5/state" "$T5/music" || exit 1
cp testaudio/grp_n01.mp3 "$T5/music/t1.mp3" || exit 1
cp testaudio/grp_n02.mp3 "$T5/music/t2.mp3" || exit 1
cp testaudio/cov_mp3.mp3 "$T5/music/t3.mp3" || exit 1
DB2="$T5/data/cascara/library.db"
XDG_DATA_HOME="$T5/data" XDG_CONFIG_HOME="$T5/cfg" \
  "$TOOL" "$DB2" register "$(realpath "$T5/music")" || exit 1

# 5A: normal launch — the launch rescan indexes the three fixture files.
dbus-run-session -- bash -s "$DB2" "$T5" <<'RUN5A'
DB="$1"; T5="$2"
export XDG_DATA_HOME="$T5/data" XDG_CONFIG_HOME="$T5/cfg" \
       XDG_CACHE_HOME="$T5/cache" XDG_STATE_HOME="$T5/state"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
./build/cascara > "$T5/app5a.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run5A: MPRIS name never appeared"; cat "$T5/app5a.log"; kill $APP 2>/dev/null; exit 1; }
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 3 ] && break
  sleep 0.5
done
echo "run5A store count: $n"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN5A
n=$("$TOOL" "$DB2" count)
[ "$n" -eq 3 ] || { echo "FAIL run5A: expected 3 tracks, got $n"; fail=1; }

# 5B: t2 vanishes. The probe launch waits for the rescan (which flags it),
# binds the Library view and reports what it holds: the view must list all
# three indexed rows with exactly one missing, and attempting the flagged
# row must toast "File missing" and land on a present file — the §2 DoD's
# delete-file-then-play fixture. The probe quits the app by itself.
rm -f "$T5/music/t2.mp3" || exit 1
dbus-run-session -- bash -s "$DB2" "$T5" <<'RUN5B'
DB="$1"; T5="$2"
export XDG_DATA_HOME="$T5/data" XDG_CONFIG_HOME="$T5/cfg" \
       XDG_CACHE_HOME="$T5/cache" XDG_STATE_HOME="$T5/state"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
export CASCARA_LIBVIEW_PROBE=1
timeout 120 ./build/cascara > "$T5/app5b.log" 2>&1
echo "run5B app exit: $?"
RUN5B
grep -q "\[libview\] rows=3 missing=1" "$T5/app5b.log" \
  || { echo "FAIL run5B: view did not list the store with the missing row"; cat "$T5/app5b.log"; fail=1; }
line=$(grep "\[libview\]" "$T5/app5b.log" | head -1)
echo "$line" | grep -q "File missing" \
  || { echo "FAIL run5B: playing the flagged row did not toast"; fail=1; }
echo "$line" | grep -q "current=.*t3\.mp3" \
  || { echo "FAIL run5B: playback did not skip to a present file"; fail=1; }

# 5C: the file comes back — the scan (or the session-restore upsert) clears
# the flag, and the view lists three undimmed rows with no play attempt.
cp testaudio/grp_n02.mp3 "$T5/music/t2.mp3" || exit 1
dbus-run-session -- bash -s "$DB2" "$T5" <<'RUN5C'
DB="$1"; T5="$2"
export XDG_DATA_HOME="$T5/data" XDG_CONFIG_HOME="$T5/cfg" \
       XDG_CACHE_HOME="$T5/cache" XDG_STATE_HOME="$T5/state"
export CASCARA_LIBVIEW_PROBE=1
timeout 120 ./build/cascara > "$T5/app5c.log" 2>&1
echo "run5C app exit: $?"
RUN5C
grep -q "\[libview\] rows=3 missing=0 played=none" "$T5/app5c.log" \
  || { echo "FAIL run5C: flag did not clear when the file came back"; cat "$T5/app5c.log"; fail=1; }

if [ "$fail" = 0 ]; then
  echo "library E2E ok"
else
  echo "library E2E FAILED"
  exit 1
fi
